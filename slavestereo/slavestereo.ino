/**
 * =================================================================================
 * Slave Stereo - SonicStream v5.2 (Modo Música / Modo Video + Dual-Codec)
 * =================================================================================
 * Features:
 * 1. Atomic profile switching (Modo Música: TCP+STA+aptX / Modo Video: UDP+AP+SBC-XQ 42)
 * 2. Live SBC-XQ Bitpool adaptation (32, 42, 53, 64) without rebooting
 * 3. Smooth clock sync (EMA filter) + fast AP/STA reconnect & LAN broadcast
 */

#include "AudioTools.h"
#include "AudioTools/AudioCodecs/CodecSBC.h"
#include "openaptx.h"
#include "BluetoothA2DPSink.h"
#include <Preferences.h>
#include <WiFi.h>
#include <WiFiUdp.h>
#include <esp_wifi.h>


// =================================================================================
// 1. CONFIGURATION
// =================================================================================

#define I2S_BCK_PIN 33
#define I2S_WS_PIN 25
#define I2S_DATA_PIN 32
#define SAMPLE_RATE 44100
#define BUTTON_PIN 0

#define MAX_PACKET_SIZE 1460
#define MAX_UDP_PAYLOAD 560 // v5.2: Matches Master (up to 4 SBC-XQ frames)
#define NETWORK_BUFFER_SIZE 240
#define MIN_PREFILL_TCP 25
#define MAX_PREFILL_TCP 80
#define PREFILL_UDP 4
#define PCM_QUEUE_SIZE 16
#define PCM_SAMPLES 256

#define DEFAULT_AP_SSID "SonicStream_v5.2"
#define DEFAULT_AP_PASSWORD "password123"

IPAddress multicast_ip(239, 0, 0, 1);
uint16_t stream_port = 1234;
uint16_t config_port = 1235;

// =================================================================================
// 2. DATA STRUCTURES & GLOBALS
// =================================================================================

enum OperatingMode { MODE_WIFI_SLAVE, MODE_BT_SINK };
enum StreamMode : uint8_t { MODE_UDP, MODE_TCP };
enum AudioCodecType : uint8_t { CODEC_SBC = 0, CODEC_APTX = 1 };
enum WiFiOpMode : uint8_t { WIFI_OP_AP, WIFI_OP_STA };
enum SlaveRole {
  ROLE_UNASSIGNED,
  ROLE_LEFT,
  ROLE_RIGHT,
  ROLE_STEREO,
  ROLE_SYSTEM_HEARTBEAT = 255
};
enum PacketType : uint8_t { AUDIO_PACKET, FEC_PACKET, SYNC_PULSE };
enum ConfigPacketType : uint8_t {
  CFG_ROLE_DELAY = 0,
  CFG_WIFI_CREDS = 1,
  CFG_WIFI_MODE = 2,
  CFG_SLAVE_REBOOT = 3 // v4.4: Remote reboot from Master
};

// v4.4: Remote reboot command (must match master). 12 bytes.
#define SLAVE_REBOOT_MAGIC 0x52424F54 // "RBOT"
struct __attribute__((packed)) SlaveRebootPacket {
  uint8_t packet_type; // CFG_SLAVE_REBOOT
  uint32_t magic;      // SLAVE_REBOOT_MAGIC
  uint8_t target_mac[6]; // FF:FF:FF:FF:FF:FF = all slaves
  uint8_t reserved;
};

struct __attribute__((packed)) NetworkPacket {
  PacketType type;
  AudioCodecType codec;
  uint8_t volume;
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
  AudioCodecType codec;
  uint8_t wifi_mode;
  uint8_t sbc_bitpool;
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
WiFiOpMode wifiOpMode = WIFI_OP_STA; // v5.1: Default Modo Música (auto-uses AP if home_ssid is empty)

IPAddress master_ip(192, 168, 4, 1); // Default AP IP, updated via config
bool master_found = false;

// State (v5.1: Modo Música defaults -> TCP + aptX)
OperatingMode currentOpMode;
StreamMode currentStreamMode = MODE_TCP;
AudioCodecType currentCodec = CODEC_APTX;
uint8_t last_sbc_bitpool = 0;
SlaveRole myRole = ROLE_UNASSIGNED;
uint16_t my_delay_ms = 0;
volatile int64_t clock_offset = 0;
volatile bool is_synced = false;
bool is_prefilled = false;
bool ackSwitch = false;
uint8_t current_volume = 100;

Preferences preferences;
I2SStream i2s_stream;
BluetoothA2DPSink a2dp_sink(i2s_stream);
AudioDecoder *audioDecoder = nullptr;
EncodedAudioOutput *encodedOutput = nullptr;
QueueHandle_t pcm_queue;
QueueHandle_t network_packet_queue;

// =================================================================================
// 3. AUDIO OUTPUT HANDLER
// =================================================================================

class BufferingQueueOutput : public AudioOutput {
private:
  int16_t buffer[PCM_SAMPLES * 2];
  size_t current_size = 0;

public:
  size_t write(const uint8_t *data, size_t len) override {
    size_t written = 0;
    while (written < len) {
      size_t space = sizeof(buffer) - current_size;
      size_t to_copy = min(len - written, space);
      memcpy((uint8_t *)buffer + current_size, data + written, to_copy);
      
      // Aplicar volumen post-descompresión
      if (current_volume < 100) {
        int16_t *samples = (int16_t *)((uint8_t *)buffer + current_size);
        for (int i = 0; i < to_copy / 2; i++) {
          samples[i] = (int16_t)((int32_t)samples[i] * current_volume / 100);
        }
      }
      
      current_size += to_copy;
      written += to_copy;
      if (current_size == sizeof(buffer)) {
        if (pcm_queue != NULL)
          xQueueSend(pcm_queue, buffer, portMAX_DELAY);
        current_size = 0;
      }
    }
    return len;
  }
};
BufferingQueueOutput queueOutput;

class FastAptxDecoder : public AudioDecoder {
protected:
  struct aptx_context *ctx = nullptr;
  Print *p_print = nullptr;
  uint8_t out24[512 * 3];
  int16_t out16[512];

public:
  FastAptxDecoder() {}
  ~FastAptxDecoder() { end(); }

  bool begin() override {
    if (ctx) aptx_finish(ctx);
    ctx = aptx_init(0); // 0 = standard aptX
    return ctx != nullptr;
  }

  void end() override {
    if (ctx) {
      aptx_finish(ctx);
      ctx = nullptr;
    }
  }

  void setOutput(Print &out_stream) override { p_print = &out_stream; }
  operator bool() override { return ctx != nullptr; }

  size_t write(const uint8_t *data, size_t len) override {
    if (!ctx || !p_print || len < 4) return 0;
    size_t aligned_len = len & ~((size_t)3); // 4-byte aptX codeword alignment
    size_t offset = 0;

    while (offset < aligned_len) {
      size_t chunk = min(aligned_len - offset, (size_t)256);
      size_t pos = 0;

      while (pos < chunk) {
        size_t written = 0;
        size_t proc = aptx_decode(ctx, data + offset + pos, chunk - pos,
                                  out24, sizeof(out24), &written);
        if (written >= 3) {
          size_t samples = written / 3;
          for (size_t i = 0; i < samples; i++) {
            out16[i] = (int16_t)((uint16_t)out24[i * 3 + 1] |
                                 ((uint16_t)out24[i * 3 + 2] << 8));
          }
          p_print->write((const uint8_t *)out16, samples * 2);
        }
        pos += proc;
        if (proc < (chunk - pos)) {
          // Parity mismatch on one 4-byte codeword: advance past it without
          // resetting QMF filters or dropping 90 samples!
          pos += 4;
        }
      }
      offset += chunk;
    }
    return len;
  }
};

void setup_codec() {
  if (audioDecoder) { delete audioDecoder; audioDecoder = nullptr; }
  if (encodedOutput) { delete encodedOutput; encodedOutput = nullptr; }

  AudioInfo info(SAMPLE_RATE, 2, 16);

  if (currentCodec == CODEC_APTX) {
    FastAptxDecoder *aptx = new FastAptxDecoder();
    aptx->begin();
    aptx->setAudioInfo(info);
    encodedOutput = new EncodedAudioOutput(&queueOutput, aptx);
    encodedOutput->setAudioInfo(info);
    encodedOutput->begin();
    audioDecoder = aptx;
    Serial.println("Codec: aptX initialized.");
  } else {
    SBCDecoder *sbc = new SBCDecoder();
    sbc->begin();
    sbc->setAudioInfo(info);
    encodedOutput = new EncodedAudioOutput(&queueOutput, sbc);
    encodedOutput->setAudioInfo(info);
    encodedOutput->begin();
    audioDecoder = sbc;
    Serial.println("Codec: SBC-XQ initialized.");
  }
}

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
  ap_ssid[31] = 0;
  s = preferences.getString("ap_pass", DEFAULT_AP_PASSWORD);
  strncpy(ap_password, s.c_str(), 31);
  ap_password[31] = 0;
  s = preferences.getString("home_ssid", "");
  strncpy(home_ssid, s.c_str(), 31);
  home_ssid[31] = 0;
  s = preferences.getString("home_pass", "");
  strncpy(home_password, s.c_str(), 31);
  home_password[31] = 0;
  wifiOpMode =
      (WiFiOpMode)preferences.getUChar("wifi_mode", (uint8_t)WIFI_OP_STA);
  preferences.end();
}

void saveSlaveConfig() {
  preferences.begin("wifi_slave", false);
  preferences.putUChar("role", (uint8_t)myRole);
  preferences.putUShort("delay", my_delay_ms);
  preferences.putUChar("stream_mode", (uint8_t)currentStreamMode);
  preferences.putUInt("master_ip", (uint32_t)master_ip);
  preferences.putUChar("codec", (uint8_t)currentCodec);
  preferences.end();
}

void loadSlaveConfig() {
  preferences.begin("wifi_slave", true);
  myRole = (SlaveRole)preferences.getUChar("role", (uint8_t)ROLE_UNASSIGNED);
  my_delay_ms = preferences.getUShort("delay", 0);
  currentStreamMode =
      (StreamMode)preferences.getUChar("stream_mode", (uint8_t)MODE_TCP);
  currentCodec = (AudioCodecType)preferences.getUChar("codec", (uint8_t)CODEC_APTX);
  uint32_t saved_ip = preferences.getUInt("master_ip", 0);
  if (wifiOpMode == WIFI_OP_AP || strlen(home_ssid) == 0) {
    master_ip = IPAddress(192, 168, 4, 1);
  } else if (saved_ip != 0) {
    master_ip = IPAddress(saved_ip);
    Serial.printf("Loaded Master IP: %s\n", master_ip.toString().c_str());
  }
  preferences.end();
}

// =================================================================================
// 5. WIFI SETUP
// =================================================================================

bool setupWiFi() {
  bool useSta = (wifiOpMode == WIFI_OP_STA && strlen(home_ssid) > 0);
  const char *ssid = useSta ? home_ssid : ap_ssid;
  const char *pass = useSta ? home_password : ap_password;

  Serial.printf("Connecting to: %s (Mode: %s)\n", ssid,
                useSta ? "STA" : "AP");
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.persistent(false);
  WiFi.begin(ssid, pass);

  int attempts = 0;
  while (WiFi.status() != WL_CONNECTED && attempts < 30) {
    delay(500);
    Serial.print(".");
    attempts++;

    // v5.2: If in AP mode and not connected after 6s, auto-discover any "SonicStream*" AP
    if (!useSta && attempts == 12 && WiFi.status() != WL_CONNECTED) {
      Serial.println("\nScanning for SonicStream Master AP...");
      int n = WiFi.scanNetworks();
      for (int i = 0; i < n; i++) {
        String foundSsid = WiFi.SSID(i);
        if (foundSsid.startsWith("SonicStream")) {
          strncpy(ap_ssid, foundSsid.c_str(), 31);
          ap_ssid[31] = 0;
          saveWiFiConfig();
          Serial.printf("Found Master AP '%s'! Connecting...\n", ap_ssid);
          WiFi.begin(ap_ssid, ap_password);
          break;
        }
      }
    }
  }

  if (WiFi.status() == WL_CONNECTED) {
    Serial.printf("\nConnected! IP: %s\n", WiFi.localIP().toString().c_str());
    if (!useSta || (WiFi.localIP()[0] == 192 && WiFi.localIP()[1] == 168 && WiFi.localIP()[2] == 4)) {
      master_ip = IPAddress(192, 168, 4, 1);
    }
    esp_wifi_set_ps(WIFI_PS_NONE);
    return true;
  }

  // Option B: Stay in configured mode (do NOT fall back to AP if configured for STA).
  // Caller will retry/restart until the target network is available.
  Serial.println("\nWiFi connection failed! Will retry...");
  return false;
}

// =================================================================================
// 6. TASKS
// =================================================================================

void sendSwitchAck(WiFiUDP &udp) {
  SlaveAnnouncePacket ackPkt;
  WiFi.macAddress(ackPkt.mac);
  ackPkt.ip_addr = WiFi.localIP();
  ackPkt.ack_mode_change = 1;
  for (int i = 0; i < 3; i++) {
    // 1. Unicast directly to Master IP (reliable 802.11 MAC ACK)
    if ((uint32_t)master_ip != 0) {
      udp.beginPacket(master_ip, config_port);
      udp.write((uint8_t *)&ackPkt, sizeof(ackPkt));
      udp.endPacket();
    }
    // 2. Multicast backup
    udp.beginPacket(multicast_ip, config_port);
    udp.write((uint8_t *)&ackPkt, sizeof(ackPkt));
    udp.endPacket();
    delay(60);
  }
}

// v5.2: Smooth clock synchronization with delayed-packet jitter rejection
void updateClockSync(uint32_t master_ts) {
  int64_t sample_offset = (int64_t)master_ts - (int64_t)micros();
  if (!is_synced) {
    clock_offset = sample_offset;
    is_synced = true;
    return;
  }
  int64_t diff = sample_offset - clock_offset;
  if (diff > 500000LL || diff < -500000LL) {
    // Large offset shift (>500ms, e.g. Master restarted): snap immediately
    clock_offset = sample_offset;
  } else if (diff < -2500LL) {
    // SYNC_PULSE arrived >2.5ms late due to WiFi collision/retransmission:
    // Reject the jitter spike (apply tiny 1/64 drift nudge) so playback never cuts!
    clock_offset += (diff / 64);
  } else {
    // Normal arrival or faster packet: smooth EMA update (12.5%)
    clock_offset += (diff / 8);
  }
}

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
      if ((uint32_t)master_ip != 0) {
        udp.beginPacket(master_ip, config_port);
        udp.write((uint8_t *)&pkt, sizeof(pkt));
        udp.endPacket();
      }
      // v5.2: If Master not yet found (e.g. after switching to STA), also broadcast on LAN
      if (!master_found || ackSwitch) {
        udp.beginPacket(IPAddress(255, 255, 255, 255), config_port);
        udp.write((uint8_t *)&pkt, sizeof(pkt));
        udp.endPacket();
      }
    }
    // v5.2: Once connected & configured, announce every 8s instead of 2s (cuts control traffic by 75%)
    unsigned long interval = (!master_found || myRole == ROLE_UNASSIGNED || ackSwitch) ? 1500 : 8000;
    vTaskDelay(pdMS_TO_TICKS(interval));
  }
}

void udp_config_receiver_task(void *pv) {
  WiFiUDP udp;
  uint8_t buf[256];
  bool mcastJoined = false;

  while (true) {
    if (!WiFi.isConnected()) {
      if (mcastJoined) {
        udp.stop();
        mcastJoined = false;
      }
      vTaskDelay(pdMS_TO_TICKS(500));
      continue;
    }
    if (!mcastJoined) {
      if (udp.beginMulticast(multicast_ip, config_port) || udp.begin(config_port)) {
        mcastJoined = true;
        Serial.println("CfgRx: Config port listening.");
      } else {
        vTaskDelay(pdMS_TO_TICKS(500));
        continue;
      }
    }

    int ps = udp.parsePacket();
    if (ps > 0 && ps <= sizeof(buf)) {
      udp.read(buf, ps);

      // v4.4: Remote reboot command from Master
      if (ps == sizeof(SlaveRebootPacket) && buf[0] == CFG_SLAVE_REBOOT) {
        SlaveRebootPacket *rpkt = (SlaveRebootPacket *)buf;
        if (rpkt->magic == SLAVE_REBOOT_MAGIC) {
          static const uint8_t allMac[6] = {0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
          uint8_t myMac[6];
          WiFi.macAddress(myMac);
          if (memcmp(rpkt->target_mac, allMac, 6) == 0 ||
              memcmp(rpkt->target_mac, myMac, 6) == 0) {
            Serial.println("Reboot command from Master. Restarting...");
            delay(300 + (myMac[5] % 8) * 100); // Stagger reconnects
            ESP.restart();
          }
        }
        continue;
      }

      // Check for WiFi credentials packet
      if (ps == sizeof(WiFiCredsPacket) && buf[0] == CFG_WIFI_CREDS) {
        WiFiCredsPacket *wpkt = (WiFiCredsPacket *)buf;
        IPAddress senderIp = udp.remoteIP();
        if ((uint32_t)senderIp != 0) master_ip = senderIp;
        Serial.println("Received WiFi credentials from Master!");
        strncpy(ap_ssid, wpkt->ap_ssid, 31);
        ap_ssid[31] = 0;
        strncpy(ap_password, wpkt->ap_pass, 31);
        ap_password[31] = 0;
        strncpy(home_ssid, wpkt->home_ssid, 31);
        home_ssid[31] = 0;
        strncpy(home_password, wpkt->home_pass, 31);
        home_password[31] = 0;
        WiFiOpMode newMode = (WiFiOpMode)wpkt->wifi_mode;
        bool modeChanged = (newMode != wifiOpMode);
        wifiOpMode = newMode;
        if (wifiOpMode == WIFI_OP_AP) {
          master_ip = IPAddress(192, 168, 4, 1);
          saveSlaveConfig();
        }
        saveWiFiConfig();
        // Wait briefly to see if a MasterConfigPacket is arriving right behind this packet
        // (e.g. during Modo Música <-> Modo Video profile switch) before restarting!
        if (modeChanged) {
          delay(120);
          if (udp.parsePacket() == 0) {
            Serial.println("WiFi mode changed. Sending ACK and restarting...");
            ackSwitch = true;
            sendSwitchAck(udp);
            delay(700);
            ESP.restart();
          }
        }
        continue;
      }

      // Check for config packet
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

        bool validWifiTarget = (cfg->wifi_mode == WIFI_OP_AP) || (strlen(home_ssid) > 0);
        bool wifiModeDiff = validWifiTarget && (cfg->wifi_mode != (uint8_t)wifiOpMode);

        if (cfg->role == ROLE_SYSTEM_HEARTBEAT) {
          if (cfg->mode != (uint8_t)currentStreamMode ||
              cfg->codec != (uint8_t)currentCodec ||
              wifiModeDiff) {
            Serial.printf("Heartbeat -> Switching to %s / %s / WiFi:%s\n",
                          cfg->mode == MODE_TCP ? "TCP" : "UDP",
                          cfg->codec == CODEC_APTX ? "aptX" : "SBC-XQ",
                          cfg->wifi_mode == WIFI_OP_AP ? "AP" : "STA");
            currentStreamMode = (StreamMode)cfg->mode;
            currentCodec = (AudioCodecType)cfg->codec;
            if (validWifiTarget) {
              wifiOpMode = (WiFiOpMode)cfg->wifi_mode;
              if (wifiOpMode == WIFI_OP_AP) {
                master_ip = IPAddress(192, 168, 4, 1);
              }
              saveWiFiConfig();
            }
            ackSwitch = true;
            saveSlaveConfig();
            sendSwitchAck(udp);
            delay(700);
            ESP.restart();
          }
          continue;
        }

        bool changed = false;
        if (cfg->is_switching &&
            (cfg->mode != (uint8_t)currentStreamMode ||
             cfg->codec != (uint8_t)currentCodec ||
             wifiModeDiff)) {
          Serial.printf("Switching -> Mode: %s | Codec: %s | WiFi: %s\n",
                        cfg->mode == MODE_TCP ? "TCP" : "UDP",
                        cfg->codec == CODEC_APTX ? "aptX" : "SBC-XQ",
                        cfg->wifi_mode == WIFI_OP_AP ? "AP" : "STA");
          currentStreamMode = (StreamMode)cfg->mode;
          currentCodec = (AudioCodecType)cfg->codec;
          if (validWifiTarget) {
            wifiOpMode = (WiFiOpMode)cfg->wifi_mode;
            if (wifiOpMode == WIFI_OP_AP) {
              master_ip = IPAddress(192, 168, 4, 1);
            }
            saveWiFiConfig();
          }
          ackSwitch = true;
          changed = true;
          sendSwitchAck(udp);
        }
        if (cfg->role != (uint8_t)myRole || cfg->delay_ms != my_delay_ms ||
            cfg->codec != (uint8_t)currentCodec || wifiModeDiff) {
          myRole = (SlaveRole)cfg->role;
          
          if (cfg->delay_ms != my_delay_ms) {
            my_delay_ms = cfg->delay_ms;
            is_prefilled = false;
            if (network_packet_queue != NULL) xQueueReset(network_packet_queue);
            if (pcm_queue != NULL) xQueueReset(pcm_queue);
            Serial.printf("Delay changed to %d ms. Resyncing...\n", my_delay_ms);
          }
          
          if (cfg->codec != (uint8_t)currentCodec || wifiModeDiff) {
            currentCodec = (AudioCodecType)cfg->codec;
            if (validWifiTarget) {
              wifiOpMode = (WiFiOpMode)cfg->wifi_mode;
              if (wifiOpMode == WIFI_OP_AP) {
                master_ip = IPAddress(192, 168, 4, 1);
              }
              saveWiFiConfig();
            }
            Serial.println("Codec/WiFi changed by Master. Restarting...");
            ackSwitch = true;
          }
          changed = true;
        }
        if (changed) {
          saveSlaveConfig();
          if (ackSwitch) {
            sendSwitchAck(udp);
            delay(700);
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
  const size_t headerSize = offsetof(NetworkPacket, data);
  uint8_t connectFails = 0;
  while (true) {
    if (WiFi.isConnected()) {
      if (wifiOpMode == WIFI_OP_AP || (WiFi.localIP()[0] == 192 && WiFi.localIP()[1] == 168 && WiFi.localIP()[2] == 4)) {
        master_ip = IPAddress(192, 168, 4, 1);
      }
      if (cli.connect(master_ip, stream_port, 1500)) {
        connectFails = 0;
        Serial.printf("Connected to Master at %s\n",
                      master_ip.toString().c_str());
        cli.setNoDelay(true);
        cli.setTimeout(100);
        is_prefilled = false;
        master_found = true;
        unsigned long lastDataTime = millis(); // v4.2: Watchdog tracker

        while (cli.connected() && WiFi.isConnected()) {
          if (millis() - lastDataTime > 5000) {
            Serial.println("TCP: Watchdog timeout (5s no data). Reconnecting...");
            break;
          }

          bool readAny = false;
          while (cli.available() >= headerSize && cli.connected()) {
            readAny = true;
            // Read header
            cli.read((uint8_t *)&pkt, headerSize);

            size_t dataLen = pkt.len;
            if (dataLen > MAX_PACKET_SIZE)
              dataLen = MAX_PACKET_SIZE;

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
              updateClockSync(pkt.timestamp);
            } else if (network_packet_queue != NULL) {
              if (!is_synced) {
                uint32_t est_delay_us = (currentStreamMode == MODE_TCP) ? 500000UL : 30000UL;
                clock_offset = (int64_t)(pkt.timestamp - est_delay_us) - (int64_t)micros();
                is_synced = true;
              }
              if (xQueueSend(network_packet_queue, &pkt, 0) != pdPASS) {
                NetworkPacket discard;
                xQueueReceive(network_packet_queue, &discard, 0);
                xQueueSend(network_packet_queue, &pkt, 0);
              }
            }
          }
          if (!readAny) {
            vTaskDelay(1);
          }
        }
        cli.stop();
        is_prefilled = false; // v4.2: Reset prefill on disconnect for clean restart
        Serial.println("TCP: Disconnected from Master");
      } else {
        connectFails++;
        if (connectFails >= 2) {
          master_found = false; // Trigger fast LAN broadcast discovery in udp_config_sender_task
        }
      }
    }
    vTaskDelay(500);
  }
}

void udp_receiver_task(void *pv) {
  NetworkPacket pkt;
  WiFiUDP udp;
  uint32_t last_seq = 0xFFFFFFFF; // Valor inicial inválido
  const size_t headerSize = offsetof(NetworkPacket, data);
  
  while (true) {
    if (WiFi.isConnected() && udp.beginMulticast(multicast_ip, stream_port)) {
      while (WiFi.isConnected()) {
        bool readAny = false;
        int packetSize;
        while ((packetSize = udp.parsePacket()) > 0) {
          readAny = true;
          if (packetSize >= (int)headerSize) {
            udp.read((uint8_t *)&pkt, packetSize);
            
            // Filtro experto: Descartar inmediatamente paquetes redundantes de audio
            if (pkt.type == AUDIO_PACKET) {
              if (pkt.sequence_number == last_seq) {
                continue; // Ignorar clon
              }
              last_seq = pkt.sequence_number;
            }
            
            if (pkt.type == SYNC_PULSE) {
              updateClockSync(pkt.timestamp);
            } else if (network_packet_queue != NULL) {
              if (!is_synced) {
                uint32_t est_delay_us = (currentStreamMode == MODE_TCP) ? 500000UL : 30000UL;
                clock_offset = (int64_t)(pkt.timestamp - est_delay_us) - (int64_t)micros();
                is_synced = true;
              }
              if (pkt.len > MAX_PACKET_SIZE)
                pkt.len = MAX_PACKET_SIZE;
              xQueueSend(network_packet_queue, &pkt, 0);
            }
          } else {
            udp.flush();
          }
        }
        if (!readAny) {
          vTaskDelay(1);
        }
      }
      udp.stop();
    }
    vTaskDelay(pdMS_TO_TICKS(100));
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

    // Log low buffer but don't stop playback
    if (queueLevel < 10 && millis() - lastLog > 2000) {
      Serial.printf("Low buffer: %d packets\n", queueLevel);
      lastLog = millis();
    }

    if (network_packet_queue != NULL &&
        xQueueReceive(network_packet_queue, &pkt, pdMS_TO_TICKS(500)) == pdPASS) {
      lastPacketTime = millis(); // v4.2: Update last packet time
        
      if (pkt.type == AUDIO_PACKET) {
        current_volume = pkt.volume;
      }

      // Timestamp-based playout for multi-slave sync
      uint32_t target_time =
          pkt.timestamp - clock_offset + (my_delay_ms * 1000);
      int32_t wait = target_time - micros();

      if (wait > 1000) {
        vTaskDelay(pdMS_TO_TICKS(wait / 1000));
      } else if (wait > 0) {
        delayMicroseconds(wait);
      }

      if (wait < -15000) {
        // Paquete más de 15ms atrasado. Lo descartamos para alcanzar el reloj maestro.
        continue;
      }

      // v5.1: Live SBC-XQ Bitpool adaptation without rebooting
      if (currentCodec == CODEC_SBC && pkt.len >= 4 && pkt.data[0] == 0x9C) {
        uint8_t frame_bp = pkt.data[2];
        if (last_sbc_bitpool != 0 && frame_bp != last_sbc_bitpool) {
          Serial.printf("SBC Bitpool changed (%d -> %d), re-syncing decoder...\n",
                        last_sbc_bitpool, frame_bp);
          setup_codec();
        }
        last_sbc_bitpool = frame_bp;
      }

      if (encodedOutput != nullptr) {
        encodedOutput->write(pkt.data, pkt.len);
      }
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
    if (wifiOpMode == WIFI_OP_AP) {
      master_ip = IPAddress(192, 168, 4, 1);
      saveSlaveConfig();
    }
    saveWiFiConfig();
    Serial.println("WiFi mode changed. Restarting...");
    delay(500);
    ESP.restart();
  } else if (s.startsWith("wifi,") || s.startsWith("set_home_wifi,")) {
    int c1 = s.indexOf(',');
    int c2 = s.indexOf(',', c1 + 1);
    if (c2 == -1) {
      Serial.println("Usage: wifi,<ssid>,<password>");
      return;
    }
    String ssid = s.substring(c1 + 1, c2);
    String pass = s.substring(c2 + 1);
    ssid.trim();
    pass.trim();
    if (ssid.length() > 0 && ssid.length() <= 31) {
      strncpy(home_ssid, ssid.c_str(), 31);
      home_ssid[31] = 0;
      strncpy(home_password, pass.c_str(), 31);
      home_password[31] = 0;
      wifiOpMode = WIFI_OP_STA;
      saveWiFiConfig();
      Serial.printf("Saved Home WiFi '%s' and switched to STA. Restarting...\n", home_ssid);
      delay(500);
      ESP.restart();
    }
  } else if (s.equalsIgnoreCase("status")) {
    Serial.printf(
        "Stream: %s | Codec: %s | WiFi: %s | MasterIP: %s | Role: %d | Delay: %dms | Synced: %d\n",
        currentStreamMode == MODE_TCP ? "TCP" : "UDP",
        currentCodec == CODEC_APTX ? "aptX" : "SBC-XQ",
        wifiOpMode == WIFI_OP_AP ? "AP" : "STA",
        master_ip.toString().c_str(), myRole, my_delay_ms,
        is_synced);
    Serial.printf("AP: %s | Home: %s\n", ap_ssid, home_ssid);
  } else if (s.equalsIgnoreCase("help")) {
    Serial.println("Commands: status, wifi,<ssid>,<pass>, set_mode,<udp|tcp>, "
                   "set_wifi_mode,<ap|sta>");
  }
}

// =================================================================================
// 8. SETUP & LOOP
// =================================================================================

void setup() {
  Serial.begin(115200);
  delay(400);
  Serial.println("\n--- Slave Stereo v5.2 ---");

  pinMode(BUTTON_PIN, INPUT_PULLUP);

  preferences.begin("dual_mode", false);
  currentOpMode =
      (OperatingMode)preferences.getUChar("op_mode", (uint8_t)MODE_WIFI_SLAVE);
  preferences.end();

  if (currentOpMode == MODE_WIFI_SLAVE) {
    loadWiFiConfig();
    loadSlaveConfig();
    Serial.printf("Boot: Stream=%s, Codec=%s, WiFi=%s\n",
                  currentStreamMode == MODE_TCP ? "TCP" : "UDP",
                  currentCodec == CODEC_APTX ? "aptX" : "SBC-XQ",
                  wifiOpMode == WIFI_OP_AP ? "AP" : "STA");

    if (!setupWiFi()) {
      Serial.println("WiFi failed! Restarting in 3s...");
      delay(3000);
      ESP.restart();
    }

    auto cfg = i2s_stream.defaultConfig(TX_MODE);
    cfg.pin_bck = I2S_BCK_PIN;
    cfg.pin_ws = I2S_WS_PIN;
    cfg.pin_data = I2S_DATA_PIN;
    cfg.sample_rate = SAMPLE_RATE;
    i2s_stream.begin(cfg);

    pcm_queue = xQueueCreate(PCM_QUEUE_SIZE, PCM_SAMPLES * 4);

    size_t itemSize =
        (currentStreamMode == MODE_TCP)
            ? sizeof(NetworkPacket)
            : (offsetof(NetworkPacket, data) + MAX_UDP_PAYLOAD);

    Serial.printf(
        "Allocating Slave Queue: %d items of size %d bytes (Mode: %s)\n",
        NETWORK_BUFFER_SIZE, itemSize,
        currentStreamMode == MODE_TCP ? "TCP" : "UDP");

    uint8_t *ucQSB = (uint8_t *)ps_malloc(NETWORK_BUFFER_SIZE * itemSize);
    StaticQueue_t *xQB = (StaticQueue_t *)ps_malloc(sizeof(StaticQueue_t));

    if (xQB && ucQSB)
      network_packet_queue =
          xQueueCreateStatic(NETWORK_BUFFER_SIZE, itemSize, ucQSB, xQB);
    else {
      Serial.println("Failed to allocate PSRAM for Queue! Fallback to heap.");
      network_packet_queue = xQueueCreate(50, itemSize);
    }

    setup_codec();

    xTaskCreatePinnedToCore(i2s_playback_task, "I2S", 4096, NULL, 10, NULL, 1);
    xTaskCreatePinnedToCore(jitter_buffer_task, "Jitter", 32768, NULL, 9, NULL,
                            1);
    if (currentStreamMode == MODE_TCP)
      xTaskCreatePinnedToCore(tcp_receiver_task, "TCPRx", 8192, NULL, 8, NULL,
                              0);
    else
      xTaskCreatePinnedToCore(udp_receiver_task, "UDPRx", 8192, NULL, 8, NULL,
                              0);
    xTaskCreatePinnedToCore(udp_config_receiver_task, "CfgRx", 4096, NULL, 8, NULL, 0);
    xTaskCreate(udp_config_sender_task, "Announce", 4096, NULL, 4, NULL);
  } else {
    auto cfg = i2s_stream.defaultConfig(TX_MODE);
    cfg.pin_bck = I2S_BCK_PIN;
    cfg.pin_ws = I2S_WS_PIN;
    cfg.pin_data = I2S_DATA_PIN;
    i2s_stream.begin(cfg);
    a2dp_sink.start("StereoSpeaker-Bose");
  }
}

void loop() {
  static unsigned long lastWifiRetry = 0;

  // v5.1: Fast 3s WiFi reconnect watchdog
  if (currentOpMode == MODE_WIFI_SLAVE && WiFi.status() != WL_CONNECTED) {
    if (millis() - lastWifiRetry > 3000) {
      lastWifiRetry = millis();
      const char *ssid = (wifiOpMode == WIFI_OP_STA && strlen(home_ssid) > 0)
                             ? home_ssid
                             : ap_ssid;
      const char *pass = (wifiOpMode == WIFI_OP_STA && strlen(home_ssid) > 0)
                             ? home_password
                             : ap_password;
      Serial.printf("WiFi disconnected. Reconnecting to '%s'...\n", ssid);
      WiFi.disconnect();
      WiFi.begin(ssid, pass);
    }
  }

  if (digitalRead(BUTTON_PIN) == LOW) {
    delay(50);
    if (digitalRead(BUTTON_PIN) == LOW) {
      unsigned long pressStart = millis();
      bool heldLong = false;
      while (digitalRead(BUTTON_PIN) == LOW) {
        if (millis() - pressStart > 3000) {
          heldLong = true;
          break;
        }
        delay(10);
      }
      if (heldLong) {
        Serial.println("\n--- Button held 3s -> Resetting WiFi Mode to AP ---");
        wifiOpMode = WIFI_OP_AP;
        saveWiFiConfig();
        master_ip = IPAddress(192, 168, 4, 1);
        saveSlaveConfig();
        while (digitalRead(BUTTON_PIN) == LOW)
          delay(10);
        delay(500);
        ESP.restart();
      } else {
        Serial.println("\n--- Button! ---");
        preferences.begin("dual_mode", false);
        OperatingMode next =
            (currentOpMode == MODE_WIFI_SLAVE) ? MODE_BT_SINK : MODE_WIFI_SLAVE;
        preferences.putUChar("op_mode", (uint8_t)next);
        preferences.end();
        Serial.printf("Switching to %s...\n",
                      (next == MODE_WIFI_SLAVE) ? "WIFI" : "BT");
        delay(1000);
        ESP.restart();
      }
    }
  }
  if (Serial.available()) {
    String s = Serial.readStringUntil('\n');
    s.trim();
    if (s.length())
      parseSerial(s);
  }
  delay(100);
}
