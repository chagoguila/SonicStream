/**
 * =================================================================================
 * Slave C3 - SonicStream v4.3 (ESP32-C3 Audio Slave)
 * =================================================================================
 * Optimized for C3. Receives WiFi credentials from Master.
 */

#include "AudioTools.h"
#include "AudioTools/AudioCodecs/CodecSBC.h"
#include <Preferences.h>
#include <WiFi.h>
#include <WiFiUdp.h>
#include <esp_wifi.h>

// =================================================================================
// 1. CONFIGURATION
// =================================================================================

#define I2S_BCK_PIN 2
#define I2S_WS_PIN 3
#define I2S_DATA_PIN 4
#define SAMPLE_RATE 44100

#define MAX_UDP_PAYLOAD 250
#define NETWORK_BUFFER_SIZE 60
#define MIN_PREFILL_TCP 10
#define MAX_PREFILL_TCP 40
#define PREFILL_UDP 2
#define PCM_QUEUE_SIZE 12
#define PCM_SAMPLES 256

#define DEFAULT_AP_SSID "SonicStream_v4.3"
#define DEFAULT_AP_PASSWORD "password123"

IPAddress multicast_ip(239, 0, 0, 1);
uint16_t stream_port = 1234;
uint16_t config_port = 1235;

// =================================================================================
// 2. DATA STRUCTURES & GLOBALS
// =================================================================================

enum StreamMode : uint8_t { MODE_UDP, MODE_TCP };
enum WiFiOpMode : uint8_t { WIFI_OP_AP, WIFI_OP_STA };
enum SlaveRole {
  ROLE_UNASSIGNED,
  ROLE_LEFT,
  ROLE_RIGHT,
  ROLE_SYSTEM_HEARTBEAT = 255
};
enum PacketType : uint8_t { AUDIO_PACKET, FEC_PACKET, SYNC_PULSE };
enum ConfigPacketType : uint8_t {
  CFG_ROLE_DELAY = 0,
  CFG_WIFI_CREDS = 1,
  CFG_WIFI_MODE = 2
};

struct __attribute__((packed)) NetworkPacket {
  PacketType type;
  uint32_t timestamp;
  uint32_t sequence_number;
  uint16_t len;
  uint8_t data[MAX_PACKET_SIZE];
};

struct __attribute__((packed)) MasterConfigPacket {
  uint8_t role;
  uint16_t delay_ms;
  uint8_t mode;
  uint8_t is_switching;
};

struct __attribute__((packed)) WiFiCredsPacket {
  uint8_t packet_type;
  char ap_ssid[32];
  char ap_pass[32];
  char home_ssid[32];
  char home_pass[32];
  uint8_t wifi_mode;
};

struct __attribute__((packed)) SlaveAnnouncePacket {
  uint8_t mac[6];
  uint32_t ip_addr;
  uint8_t ack_mode_change;
};

// WiFi Credentials
char ap_ssid[32] = DEFAULT_AP_SSID;
char ap_password[32] = DEFAULT_AP_PASSWORD;
char home_ssid[32] = "";
char home_password[32] = "";
WiFiOpMode wifiOpMode = WIFI_OP_AP;

IPAddress master_ip(192, 168, 4, 1); // Default AP IP, updated via config
bool master_found = false;

// State
StreamMode currentStreamMode = MODE_TCP;
SlaveRole myRole = ROLE_UNASSIGNED;
uint16_t my_delay_ms = 0;
volatile int64_t clock_offset = 0;
volatile bool is_synced = false;
bool is_prefilled = false;
bool ackSwitch = false;

Preferences preferences;
I2SStream i2s_stream;
SBCDecoder sbcDecoder;
QueueHandle_t pcm_queue;
QueueHandle_t network_packet_queue;

// =================================================================================
// 3. AUDIO OUTPUT
// =================================================================================

class BufferingQueueOutput : public AudioOutput {
private:
  int16_t buffer[PCM_SAMPLES * 2];
  size_t current_size = 0;

public:
  size_t write(const uint8_t *data, size_t len) override {
    size_t w = 0;
    while (w < len) {
      size_t s = sizeof(buffer) - current_size;
      size_t c = min(len - w, s);
      memcpy((uint8_t *)buffer + current_size, data + w, c);
      current_size += c;
      w += c;
      if (current_size == sizeof(buffer)) {
        if (pcm_queue != NULL)
          xQueueSend(pcm_queue, buffer, 0);
        current_size = 0;
      }
    }
    return len;
  }
};
BufferingQueueOutput queueOutput;

// =================================================================================
// 4. NVS FUNCTIONS
// =================================================================================

void saveWiFiConfig() {
  preferences.begin("wifi_cfg", false);
  preferences.putString("ap_ssid", ap_ssid);
  preferences.putString("ap_pass", ap_password);
  preferences.putString("home_ssid", home_ssid);
  preferences.putString("home_pass", home_password);
  preferences.putUChar("wifi_mode", (uint8_t)wifiOpMode);
  preferences.end();
  Serial.println("WiFi config saved.");
}

void loadWiFiConfig() {
  preferences.begin("wifi_cfg", true);
  String s = preferences.getString("ap_ssid", DEFAULT_AP_SSID);
  strncpy(ap_ssid, s.c_str(), 31);
  s = preferences.getString("ap_pass", DEFAULT_AP_PASSWORD);
  strncpy(ap_password, s.c_str(), 31);
  s = preferences.getString("home_ssid", "");
  strncpy(home_ssid, s.c_str(), 31);
  s = preferences.getString("home_pass", "");
  strncpy(home_password, s.c_str(), 31);
  wifiOpMode =
      (WiFiOpMode)preferences.getUChar("wifi_mode", (uint8_t)WIFI_OP_AP);
  preferences.end();
}

void saveSlaveConfig() {
  preferences.begin("wifi_slave", false);
  preferences.putUChar("role", (uint8_t)myRole);
  preferences.putUShort("delay", my_delay_ms);
  preferences.putUChar("s_mode", (uint8_t)currentStreamMode);
  preferences.putUInt("master_ip", (uint32_t)master_ip);
  preferences.end();
}

void loadSlaveConfig() {
  preferences.begin("wifi_slave", true);
  myRole = (SlaveRole)preferences.getUChar("role", (uint8_t)ROLE_UNASSIGNED);
  my_delay_ms = preferences.getUShort("delay", 0);
  currentStreamMode =
      (StreamMode)preferences.getUChar("s_mode", (uint8_t)MODE_TCP);
  uint32_t saved_ip = preferences.getUInt("master_ip", 0);
  if (saved_ip != 0) {
    master_ip = IPAddress(saved_ip);
    Serial.printf("Loaded Master IP: %s\n", master_ip.toString().c_str());
  }
  preferences.end();
}

// =================================================================================
// 5. WIFI SETUP
// =================================================================================

bool setupWiFi() {
  const char *ssid = (wifiOpMode == WIFI_OP_STA && strlen(home_ssid) > 0)
                         ? home_ssid
                         : ap_ssid;
  const char *pass = (wifiOpMode == WIFI_OP_STA && strlen(home_ssid) > 0)
                         ? home_password
                         : ap_password;

  Serial.printf("Connecting to: %s\n", ssid);
  WiFi.begin(ssid, pass);

  int attempts = 0;
  while (WiFi.status() != WL_CONNECTED && attempts < 30) {
    delay(500);
    Serial.print(".");
    attempts++;
  }

  if (WiFi.status() == WL_CONNECTED) {
    Serial.printf("\nConnected! IP: %s\n", WiFi.localIP().toString().c_str());
    esp_wifi_set_ps(WIFI_PS_NONE);
    return true;
  }

  if (wifiOpMode == WIFI_OP_STA) {
    Serial.println("\nSTA failed, trying AP...");
    WiFi.begin(ap_ssid, ap_password);
    attempts = 0;
    while (WiFi.status() != WL_CONNECTED && attempts < 20) {
      delay(500);
      Serial.print(".");
      attempts++;
    }
    if (WiFi.status() == WL_CONNECTED) {
      Serial.printf("\nConnected to AP! IP: %s\n",
                    WiFi.localIP().toString().c_str());
      esp_wifi_set_ps(WIFI_PS_NONE);
      return true;
    }
  }
  return false;
}

// =================================================================================
// 6. TASKS
// =================================================================================

void udp_config_sender_task(void *pv) {
  WiFiUDP udp;
  SlaveAnnouncePacket pkt;
  WiFi.macAddress(pkt.mac);
  while (true) {
    if (WiFi.isConnected()) {
      pkt.ip_addr = WiFi.localIP();
      pkt.ack_mode_change = ackSwitch ? 1 : 0;
      udp.beginPacket(multicast_ip, config_port);
      udp.write((uint8_t *)&pkt, sizeof(pkt));
      udp.endPacket();
    }
    vTaskDelay(pdMS_TO_TICKS(10000));
  }
}

void udp_config_receiver_task(void *pv) {
  WiFiUDP udp;
  uint8_t buf[256];
  udp.beginMulticast(multicast_ip, config_port);

  while (true) {
    int ps = udp.parsePacket();
    if (ps > 0 && ps <= sizeof(buf)) {
      udp.read(buf, ps);

      // WiFi credentials packet
      if (ps == sizeof(WiFiCredsPacket) && buf[0] == CFG_WIFI_CREDS) {
        WiFiCredsPacket *wpkt = (WiFiCredsPacket *)buf;
        Serial.println("Received WiFi creds!");
        strncpy(ap_ssid, wpkt->ap_ssid, 31);
        strncpy(ap_password, wpkt->ap_pass, 31);
        strncpy(home_ssid, wpkt->home_ssid, 31);
        strncpy(home_password, wpkt->home_pass, 31);
        WiFiOpMode newMode = (WiFiOpMode)wpkt->wifi_mode;
        bool modeChanged = (newMode != wifiOpMode);
        wifiOpMode = newMode;
        saveWiFiConfig();
        if (modeChanged) {
          Serial.println("Mode changed. Restarting...");
          delay(1000);
          ESP.restart();
        }
        continue;
      }

      // Config packet
      if (ps == sizeof(MasterConfigPacket)) {
        MasterConfigPacket *cfg = (MasterConfigPacket *)buf;
        IPAddress newMasterIp = udp.remoteIP();
        if (!master_found || master_ip != newMasterIp) {
          master_ip = newMasterIp;
          saveSlaveConfig(); // Persist for next boot
          Serial.printf("Master IP updated: %s\n",
                        master_ip.toString().c_str());
        }
        master_found = true;

        if (cfg->role == ROLE_SYSTEM_HEARTBEAT) {
          if (cfg->mode != (uint8_t)currentStreamMode) {
            currentStreamMode = (StreamMode)cfg->mode;
            ackSwitch = true;
            saveSlaveConfig();
            delay(1000);
            ESP.restart();
          }
          continue;
        }

        bool changed = false;
        if (cfg->is_switching && cfg->mode != (uint8_t)currentStreamMode) {
          currentStreamMode = (StreamMode)cfg->mode;
          ackSwitch = true;
          changed = true;
          SlaveAnnouncePacket ackPkt;
          WiFi.macAddress(ackPkt.mac);
          ackPkt.ip_addr = WiFi.localIP();
          ackPkt.ack_mode_change = 1;
          udp.beginPacket(multicast_ip, config_port);
          udp.write((uint8_t *)&ackPkt, sizeof(ackPkt));
          udp.endPacket();
        }
        if (cfg->role != (uint8_t)myRole || cfg->delay_ms != my_delay_ms) {
          myRole = (SlaveRole)cfg->role;
          my_delay_ms = cfg->delay_ms;
          changed = true;
        }
        if (changed) {
          saveSlaveConfig();
          if (ackSwitch) {
            delay(1000);
            ESP.restart();
          }
        }
      }
    }
    vTaskDelay(10);
  }
}

void tcp_receiver_task(void *pv) {
  NetworkPacket pkt;
  WiFiClient cli;
  const size_t headerSize = 11;

  while (true) {
    if (WiFi.isConnected()) {
      if (cli.connect(master_ip, stream_port)) {
        Serial.printf("Connected to Master at %s\n",
                      master_ip.toString().c_str());
        cli.setNoDelay(true);
        cli.setTimeout(100);
        is_prefilled = false;
        master_found = true;
        unsigned long lastDataTime = millis(); // v4.2: Watchdog tracker

        while (cli.connected() && WiFi.isConnected()) {
          // v4.2: TCP INACTIVITY WATCHDOG
          // If no data received for 5 seconds, the connection is likely dead.
          // Force disconnect and reconnect to recover.
          if (millis() - lastDataTime > 5000) {
            Serial.println("TCP: Watchdog timeout (5s no data). Reconnecting...");
            break;
          }

          if (cli.available() >= headerSize) {
            // Read header
            cli.read((uint8_t *)&pkt, headerSize);

            // Read data based on len
            size_t dataLen = pkt.len;
            if (dataLen > MAX_PACKET_SIZE)
              dataLen = MAX_PACKET_SIZE; // Safety cap

            size_t readData = 0;
            while (readData < dataLen && cli.connected()) {
              if (cli.available()) {
                size_t r = cli.read(pkt.data + readData, dataLen - readData);
                readData += r;
              } else {
                vTaskDelay(1);
              }
            }

            lastDataTime = millis(); // Reset watchdog on successful read

            if (pkt.type == SYNC_PULSE) {
              clock_offset = pkt.timestamp - micros();
              is_synced = true;
            } else if (is_synced && network_packet_queue != NULL) {
              if (xQueueSend(network_packet_queue, &pkt, 0) != pdPASS) {
                NetworkPacket discard;
                xQueueReceive(network_packet_queue, &discard, 0);
                xQueueSend(network_packet_queue, &pkt, 0);
              }
            }
          } else {
            vTaskDelay(1);
          }
        }
        cli.stop();
        is_prefilled = false; // v4.2: Reset prefill on disconnect for clean restart
        Serial.println("TCP: Disconnected from Master");
      }
    }
    vTaskDelay(1000);
  }
}

void udp_receiver_task(void *pv) {
  NetworkPacket pkt;
  WiFiUDP udp;
  while (true) {
    if (WiFi.isConnected() && udp.beginMulticast(multicast_ip, stream_port)) {
      while (WiFi.isConnected()) {
        int packetSize = udp.parsePacket();
        if (packetSize >= 11) { // Header size
          udp.read((uint8_t *)&pkt, packetSize);
          if (pkt.type == SYNC_PULSE) {
            clock_offset = pkt.timestamp - micros();
            is_synced = true;
          } else if (is_synced && network_packet_queue != NULL) {
            // Ensure len matches what we read
            if (pkt.len > MAX_PACKET_SIZE)
              pkt.len = MAX_PACKET_SIZE;
            xQueueSend(network_packet_queue, &pkt, 0);
          }
        } else if (packetSize > 0) {
          // Flux flush
          udp.flush();
        } else {
          vTaskDelay(1);
        }
      }
      udp.stop();
    }
    vTaskDelay(1000);
  }
}

void jitter_buffer_task(void *pv) {
  NetworkPacket pkt;
  // Adaptive threshold based on delay setting
  int threshold =
      (currentStreamMode == MODE_TCP)
          ? constrain((my_delay_ms / 4), MIN_PREFILL_TCP, MAX_PREFILL_TCP)
          : PREFILL_UDP;
  unsigned long lastLog = 0;
  unsigned long lastPacketTime = millis(); // v4.2: Track last received packet time

  Serial.printf("Jitter buffer threshold: %d packets (delay=%dms)\n", threshold,
                my_delay_ms);

  while (true) {
    int queueLevel = (network_packet_queue != NULL)
                         ? uxQueueMessagesWaiting(network_packet_queue)
                         : 0;

    // v4.2: AUTO-RESET ON IDLE
    // If we were playing (is_prefilled=true) but the queue has been empty
    // for more than 500ms, audio has stopped. Reset prefill state so that
    // when audio resumes, we properly buffer before playing again.
    if (is_prefilled && queueLevel == 0) {
      if (millis() - lastPacketTime > 500) {
        is_prefilled = false;
        Serial.println("Jitter: Idle detected, resetting prefill.");
      }
    }

    // Prefill logic - wait until buffer has enough packets
    if (!is_prefilled) {
      if (queueLevel < threshold) {
        vTaskDelay(5);
        continue;
      }
      is_prefilled = true;
      Serial.printf("Prefilled: %d packets\n", queueLevel);
    }

    // Log underruns but don't stop playback (causes more glitches)
    if (queueLevel < 3 && millis() - lastLog > 2000) {
      Serial.printf("Low buffer: %d packets\n", queueLevel);
      lastLog = millis();
    }

    if (network_packet_queue != NULL &&
        xQueueReceive(network_packet_queue, &pkt, pdMS_TO_TICKS(500)) == pdPASS) {
      lastPacketTime = millis(); // v4.2: Update last packet time

      // Timestamp-based playout for multi-slave sync
      uint32_t target_time =
          pkt.timestamp - clock_offset + (my_delay_ms * 1000);
      int32_t wait = target_time - micros();

      if (wait > 1000) {
        vTaskDelay(pdMS_TO_TICKS(wait / 1000));
      } else if (wait > 0) {
        delayMicroseconds(wait);
      }
      // If wait <= 0, packet is late - decode immediately

      sbcDecoder.write(pkt.data, pkt.len);
    }
  }
}

void i2s_playback_task(void *pv) {
  int16_t pcm[PCM_SAMPLES * 2];
  while (true) {
    if (pcm_queue != NULL &&
        xQueueReceive(pcm_queue, pcm, portMAX_DELAY) == pdPASS) {
      if (myRole == ROLE_LEFT)
        for (int i = 0; i < PCM_SAMPLES * 2; i += 2)
          pcm[i + 1] = pcm[i];
      else if (myRole == ROLE_RIGHT)
        for (int i = 0; i < PCM_SAMPLES * 2; i += 2)
          pcm[i] = pcm[i + 1];
      i2s_stream.write((uint8_t *)pcm, sizeof(pcm));
    }
  }
}

// =================================================================================
// 7. SERIAL INTERFACE
// =================================================================================

void parseSerial(String s) {
  if (s.startsWith("set_mode,")) {
    currentStreamMode =
        s.substring(9).equalsIgnoreCase("udp") ? MODE_UDP : MODE_TCP;
    saveSlaveConfig();
    Serial.println("Switching...");
    delay(500);
    ESP.restart();
  } else if (s.startsWith("set_wifi_mode,")) {
    wifiOpMode =
        s.substring(14).equalsIgnoreCase("sta") ? WIFI_OP_STA : WIFI_OP_AP;
    saveWiFiConfig();
    Serial.println("Restarting...");
    delay(500);
    ESP.restart();
  } else if (s.equalsIgnoreCase("status")) {
    Serial.printf(
        "Stream: %s | WiFi: %s | Role: %d | Delay: %dms | Synced: %d\n",
        currentStreamMode == MODE_TCP ? "TCP" : "UDP",
        wifiOpMode == WIFI_OP_AP ? "AP" : "STA", myRole, my_delay_ms,
        is_synced);
    Serial.printf("AP: %s | Home: %s\n", ap_ssid, home_ssid);
  } else if (s.equalsIgnoreCase("help")) {
    Serial.println(
        "Commands: status, set_mode,<udp|tcp>, set_wifi_mode,<ap|sta>");
  }
}

// =================================================================================
// 8. SETUP & LOOP
// =================================================================================

void setup() {
  Serial.begin(115200);
  delay(1000);
  Serial.println("\n--- Slave C3 v4.2 ---");

  loadWiFiConfig();
  loadSlaveConfig();
  Serial.printf("Boot: Stream=%s, WiFi=%s\n",
                currentStreamMode == MODE_TCP ? "TCP" : "UDP",
                wifiOpMode == WIFI_OP_AP ? "AP" : "STA");

  if (!setupWiFi()) {
    Serial.println("WiFi failed!");
    delay(5000);
    ESP.restart();
  }

  auto cfg = i2s_stream.defaultConfig(TX_MODE);
  cfg.pin_bck = I2S_BCK_PIN;
  cfg.pin_ws = I2S_WS_PIN;
  cfg.pin_data = I2S_DATA_PIN;
  i2s_stream.begin(cfg);

  pcm_queue = xQueueCreate(PCM_QUEUE_SIZE, PCM_SAMPLES * 4);
  network_packet_queue =
      xQueueCreate(NETWORK_BUFFER_SIZE, sizeof(NetworkPacket));

  if (!pcm_queue || !network_packet_queue) {
    Serial.println("Queue fail!");
    delay(2000);
    ESP.restart();
  }

  sbcDecoder.begin();
  sbcDecoder.setOutput(queueOutput);

  xTaskCreate(i2s_playback_task, "I2S", 4096, NULL, 10, NULL);
  xTaskCreate(jitter_buffer_task, "Jitter", 4096, NULL, 9, NULL);
  if (currentStreamMode == MODE_TCP)
    xTaskCreate(tcp_receiver_task, "TCPRx", 8192, NULL, 10, NULL);
  else
    xTaskCreate(udp_receiver_task, "UDPRx", 8192, NULL, 10, NULL);
  xTaskCreate(udp_config_receiver_task, "CfgRx", 4096, NULL, 5, NULL);
  xTaskCreate(udp_config_sender_task, "Announce", 2048, NULL, 4, NULL);
}

void loop() {
  if (Serial.available()) {
    String s = Serial.readStringUntil('\n');
    s.trim();
    if (s.length())
      parseSerial(s);
  }
  delay(100);
}
