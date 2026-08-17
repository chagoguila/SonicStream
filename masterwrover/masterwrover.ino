/**
 * =================================================================================
 * Master WROVER - SonicStream v4.2 (Dual-Protocol + Home WiFi)
 * =================================================================================
 * New Features:
 * 1. Dual WiFi Mode: AP (Access Point) or STA (Station - Home WiFi)
 * 2. NVS persistence for both AP and Home WiFi credentials
 * 3. Serial/WebServer configuration for WiFi mode and credentials
 * 4. Broadcast WiFi changes to slaves
 */

#include "AudioTools.h"
#include "AudioTools/AudioCodecs/CodecSBC.h"
#include "driver/i2s.h"
#include <Preferences.h>
#include <WebServer.h>
#include <WiFi.h>
#include <WiFiClient.h>
#include <WiFiServer.h>
#include <WiFiUdp.h>
#include <esp_wifi.h>

// =================================================================================
// 1. HARDWARE & PERIPHERAL CONFIGURATION
// =================================================================================

#define SAMPLE_RATE 44100
#define I2S_BCK_PIN 25
#define I2S_WS_PIN 26
#define I2S_DATA_PIN 27
#define PCM_BUFFER_SIZE 512
#define I2S_NUM I2S_NUM_0
#define BUTTON_PIN 0

#define SBC_BLOCKS 16
#define SBC_SUBBANDS 8
#define SBC_BITPOOL 53
#define SBC_ALLOCATION 1

#define MAX_PACKET_SIZE 1460
#define MAX_UDP_PAYLOAD 250
#define MAX_TCP_PAYLOAD 1440
#define DEFAULT_DROP_THRESHOLD 10
uint16_t playout_delay_udp = 30;
uint16_t playout_delay_tcp = 2000;
uint8_t system_volume = 80;
#define SYNC_PERIOD_SECONDS 10
#define MAX_SLAVES 10
#define MAX_TCP_CLIENTS 10
#define SBC_QUEUE_SIZE 400

// Default AP credentials
#define DEFAULT_AP_SSID "SonicStream_v4.3"
#define DEFAULT_AP_PASSWORD "password123"
#define DEFAULT_AP_CHANNEL 0 // 0 means AUTO channel selection

IPAddress multicast_ip(239, 0, 0, 1);
uint16_t stream_port = 1234;
uint16_t config_port = 1235;

// =================================================================================
// 2. DATA STRUCTURES & GLOBALS
// =================================================================================

enum StreamMode : uint8_t { MODE_UDP, MODE_TCP };
enum AudioCodecType : uint8_t { CODEC_SBC = 0 };
enum WiFiOpMode : uint8_t { WIFI_OP_AP, WIFI_OP_STA };
enum SlaveRole : uint8_t {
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
  CFG_WIFI_MODE = 2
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

struct __attribute__((packed)) SlaveConfigPacket {
  uint8_t role;
  uint16_t delay_ms;
  uint8_t mode;
  uint8_t is_switching;
  AudioCodecType codec;
};

struct __attribute__((packed)) WiFiCredsPacket {
  uint8_t packet_type; // CFG_WIFI_CREDS
  char ap_ssid[32];
  char ap_pass[32];
  char home_ssid[32];
  char home_pass[32];
  uint8_t wifi_mode; // WIFI_MODE_AP or WIFI_MODE_STA
};

struct __attribute__((packed)) SlaveAnnouncePacket {
  uint8_t mac[6];
  uint32_t ip_addr;
  uint8_t ack_mode_change;
};

struct slave_info_t {
  uint8_t mac[6];
  char name[16];
  SlaveRole role;
  uint16_t delay_ms;
  uint32_t ip_addr;
  unsigned long last_config_sent_time;
  unsigned long last_seen; // v4.2: Timestamp of last SlaveAnnouncePacket
};

struct psram_buffer_t {
  uint8_t *buffer;
  size_t write_ptr;
  size_t read_ptr;
  size_t capacity;
  size_t filled;
};

// WiFi Credentials Storage
char ap_ssid[32] = DEFAULT_AP_SSID;
char ap_password[32] = DEFAULT_AP_PASSWORD;
char home_ssid[32] = "";
char home_password[32] = "";
int wifi_channel = DEFAULT_AP_CHANNEL;
WiFiOpMode wifiOpMode = WIFI_OP_AP;

// Instances & Locks
Preferences preferences;
WebServer server(80);
WiFiServer audioServer(1234);
WiFiClient *audioClients[MAX_TCP_CLIENTS] = {NULL};
int client_failures[MAX_TCP_CLIENTS] = {0};
int slow_client_skips[MAX_TCP_CLIENTS] = {0};
// Configurable drop threshold
uint8_t tcp_drop_threshold = DEFAULT_DROP_THRESHOLD;

AudioEncoder *audioEncoder = nullptr;
EncodedAudioOutput *encodedOutput = nullptr;
psram_buffer_t i2s_input_buffer;

SemaphoreHandle_t slaveLock;
SemaphoreHandle_t clientsLock;
SemaphoreHandle_t psram_buffer_lock;
QueueHandle_t sbc_packet_queue;

// State
StreamMode currentMode = MODE_TCP;
AudioCodecType currentCodec = CODEC_SBC;
slave_info_t configured_slaves[MAX_SLAVES];

// =================================================================================
// v4.2: 5-BAND PARAMETRIC EQUALIZER
// =================================================================================
#define EQ_BANDS 5
#define LIMITER_THRESHOLD 27852  // 85% of 32767
#define LIMITER_MAX_OUT   31129  // 95% of 32767 - headroom ceiling

struct BiquadFilter {
  float b0, b1, b2, a1, a2;
  float x1[2], x2[2], y1[2], y2[2]; // State per channel (L/R)
};

float eq_gains[EQ_BANDS] = {0, 0, 0, 0, 0};  // dB: -12.0 to +12.0
const float eq_freqs[EQ_BANDS] = {60.0f, 230.0f, 910.0f, 3600.0f, 14000.0f};
const float eq_q[EQ_BANDS] = {0.7f, 1.0f, 1.0f, 1.0f, 0.7f};
BiquadFilter eq_filters[EQ_BANDS];
bool eq_enabled = false;

void computeEQCoeffs(int band) {
  float f0 = eq_freqs[band];
  float dBgain = eq_gains[band];
  float Q = eq_q[band];
  float A = powf(10.0f, dBgain / 40.0f);
  float w0 = 2.0f * PI * f0 / (float)SAMPLE_RATE;
  float sinw = sinf(w0);
  float cosw = cosf(w0);
  float alpha = sinw / (2.0f * Q);

  // Peaking EQ biquad (Audio EQ Cookbook)
  float b0 = 1.0f + alpha * A;
  float b1n = -2.0f * cosw;
  float b2 = 1.0f - alpha * A;
  float a0 = 1.0f + alpha / A;
  float a1n = -2.0f * cosw;
  float a2 = 1.0f - alpha / A;

  eq_filters[band].b0 = b0 / a0;
  eq_filters[band].b1 = b1n / a0;
  eq_filters[band].b2 = b2 / a0;
  eq_filters[band].a1 = a1n / a0;
  eq_filters[band].a2 = a2 / a0;
}

void initEQ() {
  for (int i = 0; i < EQ_BANDS; i++) {
    memset(&eq_filters[i], 0, sizeof(BiquadFilter));
    computeEQCoeffs(i);
  }
}

void applyEQ(int16_t *samples, int numSamples) {
  if (!eq_enabled) return;
  for (int i = 0; i < numSamples; i += 2) {
    for (int b = 0; b < EQ_BANDS; b++) {
      BiquadFilter &f = eq_filters[b];
      for (int ch = 0; ch < 2; ch++) {
        float x0 = (float)samples[i + ch];
        float y0 = f.b0 * x0 + f.b1 * f.x1[ch] + f.b2 * f.x2[ch]
                 - f.a1 * f.y1[ch] - f.a2 * f.y2[ch];
        f.x2[ch] = f.x1[ch];
        f.x1[ch] = x0;
        f.y2[ch] = f.y1[ch];
        f.y1[ch] = y0;
        if (y0 > 32767.0f) y0 = 32767.0f;
        if (y0 < -32768.0f) y0 = -32768.0f;
        samples[i + ch] = (int16_t)y0;
      }
    }
  }
}

void applySoftKneeLimiter(int16_t *samples, int numSamples) {
  for (int i = 0; i < numSamples; i++) {
    int32_t s = samples[i];
    int32_t abs_s = (s < 0) ? -s : s;
    if (abs_s > LIMITER_THRESHOLD) {
      // 2:1 compression ratio above threshold
      int32_t excess = abs_s - LIMITER_THRESHOLD;
      int32_t compressed = LIMITER_THRESHOLD + (excess >> 1);
      if (compressed > LIMITER_MAX_OUT) compressed = LIMITER_MAX_OUT;
      samples[i] = (s < 0) ? (int16_t)(-compressed) : (int16_t)compressed;
    }
  }
}
int configured_slave_count = 0;
uint32_t packet_sequence_number = 0;
uint32_t ackMask = 0;
bool isSwitching = false;
unsigned long switchingStartTime = 0;
bool systemReady = false;
bool pendingWiFiCredsBroadcast = false;

// Timing Globals
unsigned long lastSync = 0, lastBcast = 0, lastHeartbeat = 0;

// =================================================================================
// 3. FORWARD DECLARATIONS
// =================================================================================

void saveConfig();
void loadConfig();
void saveWiFiConfig();
void loadWiFiConfig();
void clearConfig();
void sendConfigToSlave(int idx, bool force = false);
void broadcastWiFiCreds();
void sendWiFiCredsToIP(uint32_t ip);
void parseCommand(String command);
void printHelp();
int findSlave(String id);
String macToString(const uint8_t *mac);
const char *roleToString(SlaveRole role);
int findBestChannel();

// =================================================================================
// 4. AUDIO OUTPUT PACKER
// =================================================================================

class QueueOutput : public AudioOutput {
private:
  NetworkPacket pending_packet;
  bool pending_active = false;

  void send_pending() {
    if (!pending_active || pending_packet.len == 0)
      return;
    pending_packet.sequence_number = packet_sequence_number++;
    xQueueSend(sbc_packet_queue, &pending_packet, 0);
    pending_active = false;
    pending_packet.len = 0;
  }

public:
  size_t write(const uint8_t *data, size_t len) {
    size_t chunk_size =
        (currentMode == MODE_TCP) ? MAX_TCP_PAYLOAD : MAX_UDP_PAYLOAD;

    // Safety check - though we should never get > chunk_size from SBC if
    // configured right, but SBC encoder writes block by block.

    if (len == 0)
      return 0;

    // If we have an active packet, check if this new data fits
    if (pending_active) {
      if (pending_packet.len + len <= chunk_size) {
        memcpy(pending_packet.data + pending_packet.len, data, len);
        pending_packet.len += len;
        return len;
      } else {
        // Doesn't fit, send current
        send_pending();
      }
    }

    // Start new packet if needed
    // Note: If len > chunk_size, we might need a loop, but CodecSBC usually
    // writes small blocks. We'll assume the caller (SBCEncoder) writes small
    // chunks.

    pending_active = true;
    pending_packet.type = AUDIO_PACKET;
    pending_packet.codec = currentCodec;
    pending_packet.volume = system_volume;
    uint16_t d =
        (currentMode == MODE_TCP) ? playout_delay_tcp : playout_delay_udp;
    pending_packet.timestamp = micros() + (d * 1000);
    pending_packet.len = 0;

    // If incoming data is larger than max payload, we must split it?
    // SBC chunks are usually small (~100 bytes).
    // But to be safe, we just copy what fits.
    size_t to_copy = min(len, (size_t)chunk_size);
    memcpy(pending_packet.data, data, to_copy);
    pending_packet.len = to_copy;

    return to_copy; // We claim we consumed 'to_copy'.
  }
};
QueueOutput queueOutput;

void setup_codec() {
  if (audioEncoder) { delete audioEncoder; audioEncoder = nullptr; }
  if (encodedOutput) { delete encodedOutput; encodedOutput = nullptr; }
  
  SBCEncoder *sbc = new SBCEncoder();
  AudioInfo sbc_info(SAMPLE_RATE, 2, 16);
  sbc->begin();
  sbc->setAudioInfo(sbc_info);
  
  encodedOutput = new EncodedAudioOutput(&queueOutput, sbc);
  encodedOutput->setAudioInfo(sbc_info);
  encodedOutput->begin();
  
  audioEncoder = sbc;
  Serial.println("Codec: SBC initialized.");
}

// =================================================================================
// 5. AUDIO PROCESSING TASKS (CORE 1)
// =================================================================================

void i2s_reader_task(void *pv) {
  uint8_t temp[2048];
  while (true) {
    size_t br = 0;
    if (i2s_read(I2S_NUM, temp, sizeof(temp), &br, pdMS_TO_TICKS(100)) ==
            ESP_OK &&
        br > 0) {
      xSemaphoreTake(psram_buffer_lock, portMAX_DELAY);
      if (i2s_input_buffer.filled + br <= i2s_input_buffer.capacity) {
        size_t first =
            min(br, i2s_input_buffer.capacity - i2s_input_buffer.write_ptr);
        memcpy(i2s_input_buffer.buffer + i2s_input_buffer.write_ptr, temp,
               first);
        i2s_input_buffer.write_ptr =
            (i2s_input_buffer.write_ptr + first) % i2s_input_buffer.capacity;
        if (br > first) {
          memcpy(i2s_input_buffer.buffer + i2s_input_buffer.write_ptr,
                 temp + first, br - first);
          i2s_input_buffer.write_ptr += (br - first);
        }
        i2s_input_buffer.filled += br;
      }
      xSemaphoreGive(psram_buffer_lock);
    }
  }
}

void broadcastSystemHeartbeat() {
  SlaveConfigPacket p = {ROLE_SYSTEM_HEARTBEAT, 0, (uint8_t)currentMode, 0, currentCodec};
  WiFiUDP udp;
  udp.beginPacket(multicast_ip, config_port);
  udp.write((uint8_t *)&p, sizeof(p));
  udp.endPacket();
}

void sbc_encoder_task(void *pv) {
  setup_codec();
  uint8_t proc[PCM_BUFFER_SIZE];
  // Variables movidas a global

  while (true) {
    bool worked = false;
    xSemaphoreTake(psram_buffer_lock, portMAX_DELAY);
    if (i2s_input_buffer.filled >= PCM_BUFFER_SIZE) {
      size_t first = min((size_t)PCM_BUFFER_SIZE,
                         i2s_input_buffer.capacity - i2s_input_buffer.read_ptr);
      memcpy(proc, i2s_input_buffer.buffer + i2s_input_buffer.read_ptr, first);
      i2s_input_buffer.read_ptr =
          (i2s_input_buffer.read_ptr + first) % i2s_input_buffer.capacity;
      if (PCM_BUFFER_SIZE > first) {
        memcpy(proc + first,
               i2s_input_buffer.buffer + i2s_input_buffer.read_ptr,
               PCM_BUFFER_SIZE - first);
        i2s_input_buffer.read_ptr += (PCM_BUFFER_SIZE - first);
      }
      i2s_input_buffer.filled -= PCM_BUFFER_SIZE;
      worked = true;
    }
    xSemaphoreGive(psram_buffer_lock);

    if (worked) {
      // v4.2 DSP PIPELINE: EQ → Soft-Knee Limiter → SBC Encoder
      int16_t *samples = (int16_t *)proc;
      int numSamples = PCM_BUFFER_SIZE / 2;

      // Stage 1: 5-Band Parametric Equalizer
      // Applied first because EQ boost can create peaks
      applyEQ(samples, numSamples);

      // Stage 2: Soft-Knee Limiter (replaces old 0.9x linear attenuation)
      // Only compresses samples above 85% of max (2:1 ratio).
      // Preserves full dynamic range for quiet/medium signals.
      applySoftKneeLimiter(samples, numSamples);

      if (encodedOutput != nullptr) {
        encodedOutput->write(proc, PCM_BUFFER_SIZE);
      }
    } else {
      taskYIELD();
      vTaskDelay(1);
    }

    if (millis() - lastSync > (SYNC_PERIOD_SECONDS * 1000)) {
      NetworkPacket sp = {SYNC_PULSE, currentCodec, system_volume, (uint32_t)micros(), 0, 0, {0}};
      xQueueSend(sbc_packet_queue, &sp, 0);
      lastSync = millis();
    }
    if (millis() - lastBcast > 2000) {
      xSemaphoreTake(slaveLock, portMAX_DELAY);
      for (int i = 0; i < configured_slave_count; i++)
        sendConfigToSlave(i, isSwitching);
      xSemaphoreGive(slaveLock);
      lastBcast = millis();
    }
    if (millis() - lastHeartbeat > 5000) {
      broadcastSystemHeartbeat();
      if (pendingWiFiCredsBroadcast) {
        broadcastWiFiCreds();
        pendingWiFiCredsBroadcast = false;
      }
      lastHeartbeat = millis();
    }
    if (isSwitching) {
      uint32_t mask = (1 << configured_slave_count) - 1;
      bool timeout = (millis() - switchingStartTime > 10000);
      bool minWait = (millis() - switchingStartTime > 2000);
      if ((ackMask == mask && minWait && configured_slave_count > 0) ||
          (configured_slave_count == 0 && minWait) || timeout) {
        Serial.println(timeout ? "Protocol switch timeout."
                               : "Protocol switch sync complete.");
        delay(1000);
        saveConfig();
        ESP.restart();
      }
    }
  }
}

// =================================================================================
// 6. STREAMING TASKS (CORE 0)
// =================================================================================

void udp_sender_task(void *pv) {
  NetworkPacket pkt;
  WiFiUDP udp;
  const size_t headerSize = offsetof(NetworkPacket, data);
  while (true) {
    if (xQueueReceive(sbc_packet_queue, &pkt, portMAX_DELAY) == pdPASS) {
      // 1. Transmisión primaria
      udp.beginPacket(multicast_ip, stream_port);
      udp.write((uint8_t *)&pkt, headerSize + pkt.len);
      udp.endPacket();

      // 2. Redundancia experta para paquetes de audio
      if (pkt.type == AUDIO_PACKET) {
        // Pequeña pausa (1 tick = ~1ms) cediendo la CPU.
        // Esto separa temporalmente los paquetes físicos en el aire,
        // asegurando que una sola ráfaga de ruido WiFi no destruya ambas copias.
        vTaskDelay(pdMS_TO_TICKS(1));

        // Transmisión secundaria (respaldo)
        udp.beginPacket(multicast_ip, stream_port);
        udp.write((uint8_t *)&pkt, headerSize + pkt.len);
        udp.endPacket();
      }
    }
  }
}

void tcp_acceptor_task(void *pv) {
  audioServer.begin();
  audioServer.setNoDelay(true);
  unsigned long lastCleanup = 0;
  while (true) {
    if (millis() - lastCleanup > 2000) {
      xSemaphoreTake(clientsLock, portMAX_DELAY);
      for (int i = 0; i < MAX_TCP_CLIENTS; i++) {
        if (audioClients[i] && !audioClients[i]->connected()) {
          audioClients[i]->stop();
          delete audioClients[i];
          audioClients[i] = NULL;
        }
      }
      xSemaphoreGive(clientsLock);
      lastCleanup = millis();
    }
    WiFiClient cli = audioServer.available();
    if (cli) {
      cli.setNoDelay(true);
      cli.setTimeout(200);
      xSemaphoreTake(clientsLock, portMAX_DELAY);
      for (int i = 0; i < MAX_TCP_CLIENTS; i++) {
        if (!audioClients[i] || !audioClients[i]->connected()) {
          if (audioClients[i]) {
            audioClients[i]->stop();
            delete audioClients[i];
          }
          audioClients[i] = new WiFiClient(cli);
          Serial.printf("TCP: Client slot %d\n", i);
          break;
        }
      }
      xSemaphoreGive(clientsLock);
    }
    vTaskDelay(100);
  }
}

void tcp_broadcast_task(void *pv) {
  NetworkPacket pkt;
  const size_t headerSize = offsetof(NetworkPacket, data);
  while (true) {
    if (xQueueReceive(sbc_packet_queue, &pkt, portMAX_DELAY) == pdPASS) {
      xSemaphoreTake(clientsLock, portMAX_DELAY);
      size_t packetSize = headerSize + pkt.len;
      for (int i = 0; i < MAX_TCP_CLIENTS; i++) {
        if (audioClients[i] && audioClients[i]->connected()) {
          size_t written = audioClients[i]->write((uint8_t *)&pkt, packetSize);
          if (written < packetSize) {
            client_failures[i]++;
            if (client_failures[i] > tcp_drop_threshold) {
              Serial.printf(
                  "TCP: Disconnecting failing client %d (fails > %d)\n", i,
                  tcp_drop_threshold);
              audioClients[i]->stop();
              delete audioClients[i];
              audioClients[i] = NULL;
              client_failures[i] = 0;
            }
          } else {
            if (client_failures[i] > 0)
              client_failures[i] = 0; // Reset
            client_failures[i] = 0;
          }
        }
      }
      xSemaphoreGive(clientsLock);
    }
  }
}

// =================================================================================
// 7. CONFIG & WIFI MANAGEMENT
// =================================================================================

void saveConfig() {
  preferences.begin("slaves_v3", false);
  preferences.putBytes("config", configured_slaves, sizeof(configured_slaves));
  preferences.putInt("count", configured_slave_count);
  preferences.putUChar("mode", (uint8_t)currentMode);
  preferences.putUShort("delay_udp", playout_delay_udp);
  preferences.putUShort("delay_tcp", playout_delay_tcp);
  preferences.putUChar("volume", system_volume);
  preferences.putUChar("drop_thresh", tcp_drop_threshold);
  preferences.putUChar("codec", (uint8_t)currentCodec);
  preferences.end();
}

void loadConfig() {
  preferences.begin("slaves_v3", true);
  configured_slave_count = preferences.getInt("count", 0);
  currentMode = (StreamMode)preferences.getUChar("mode", (uint8_t)MODE_TCP);
  playout_delay_udp = preferences.getUShort("delay_udp", 30); // Updated default to 30ms for low latency
  playout_delay_tcp = preferences.getUShort("delay_tcp", 300);
  system_volume = preferences.getUChar("volume", 80);
  tcp_drop_threshold =
      preferences.getUChar("drop_thresh", DEFAULT_DROP_THRESHOLD);
  currentCodec = (AudioCodecType)preferences.getUChar("codec", (uint8_t)CODEC_SBC);
  if (configured_slave_count > 0)
    preferences.getBytes("config", configured_slaves,
                         sizeof(configured_slaves));
  preferences.end();
}

// v4.2: EQ NVS Persistence
void saveEQConfig() {
  preferences.begin("eq_cfg", false);
  preferences.putBool("enabled", eq_enabled);
  preferences.putBytes("gains", eq_gains, sizeof(eq_gains));
  preferences.end();
  Serial.println("EQ config saved.");
}

void loadEQConfig() {
  preferences.begin("eq_cfg", true);
  eq_enabled = preferences.getBool("enabled", false);
  if (preferences.getBytes("gains", eq_gains, sizeof(eq_gains)) == sizeof(eq_gains)) {
    for (int i = 0; i < EQ_BANDS; i++) computeEQCoeffs(i);
  }
  preferences.end();
  Serial.printf("EQ loaded: %s [%.0f, %.0f, %.0f, %.0f, %.0f] dB\n",
    eq_enabled ? "ON" : "OFF",
    eq_gains[0], eq_gains[1], eq_gains[2], eq_gains[3], eq_gains[4]);
}

void saveWiFiConfig() {
  preferences.begin("wifi_cfg", false);
  preferences.putString("ap_ssid", ap_ssid);
  preferences.putString("ap_pass", ap_password);
  preferences.putString("home_ssid", home_ssid);
  preferences.putString("home_pass", home_password);
  preferences.putUChar("wifi_mode", (uint8_t)wifiOpMode);
  preferences.putInt("channel", wifi_channel);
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
  wifi_channel = preferences.getInt("channel", DEFAULT_AP_CHANNEL);
  preferences.end();
}

void clearConfig() {
  preferences.begin("slaves_v3", false);
  preferences.clear();
  preferences.end();
  configured_slave_count = 0;
  memset(configured_slaves, 0, sizeof(configured_slaves));
  Serial.println("Slave data erased.");
}

void sendConfigToSlave(int idx, bool force) {
  if (idx < 0 || idx >= configured_slave_count)
    return;
  if (force ||
      (millis() - configured_slaves[idx].last_config_sent_time > 10000)) {
    SlaveConfigPacket p = {
        (uint8_t)configured_slaves[idx].role, configured_slaves[idx].delay_ms,
        (uint8_t)currentMode, force ? (uint8_t)1 : (uint8_t)0, currentCodec};
    WiFiUDP udp;
    udp.beginPacket(IPAddress(configured_slaves[idx].ip_addr), config_port);
    udp.write((uint8_t *)&p, sizeof(p));
    udp.endPacket();
    if (force || isSwitching) {
      udp.beginPacket(multicast_ip, config_port);
      udp.write((uint8_t *)&p, sizeof(p));
      udp.endPacket();
    }
    configured_slaves[idx].last_config_sent_time = millis();
  }
}

void broadcastWiFiCreds() {
  WiFiCredsPacket pkt;
  pkt.packet_type = CFG_WIFI_CREDS;
  strncpy(pkt.ap_ssid, ap_ssid, 31);
  strncpy(pkt.ap_pass, ap_password, 31);
  strncpy(pkt.home_ssid, home_ssid, 31);
  strncpy(pkt.home_pass, home_password, 31);
  pkt.wifi_mode = (uint8_t)wifiOpMode;

  WiFiUDP udp;
  udp.beginPacket(multicast_ip, config_port);
  udp.write((uint8_t *)&pkt, sizeof(pkt));
  udp.endPacket();
  Serial.println("WiFi creds broadcast sent.");
}

int findBestChannel() {
  Serial.println("Scanning for best WiFi channel...");
  WiFi.mode(WIFI_STA);
  WiFi.disconnect();
  delay(100);

  int n = WiFi.scanNetworks();
  int channelCounts[14] = {0};
  for (int i = 0; i < n; i++) {
    int ch = WiFi.channel(i);
    if (ch >= 1 && ch <= 13)
      channelCounts[ch]++;
  }

  // Priorizar canales no solapados: 1, 6, 11
  int nonOverlap[] = {1, 6, 11};
  int bestCh = 1;
  int minAPs = 1000;

  for (int ch : nonOverlap) {
    if (channelCounts[ch] < minAPs) {
      minAPs = channelCounts[ch];
      bestCh = ch;
    }
  }

  // Si los canales ideales están muy llenos, buscar el absoluto más vacío
  if (minAPs > 5) {
    for (int i = 1; i <= 13; i++) {
      if (channelCounts[i] < minAPs) {
        minAPs = channelCounts[i];
        bestCh = i;
      }
    }
  }

  Serial.printf("Best channel candidate: %d (Other APs: %d)\n", bestCh, minAPs);
  return bestCh;
}

void sendWiFiCredsToIP(uint32_t ip) {
  if (strlen(home_ssid) == 0)
    return; // No hay nada que enviar

  WiFiCredsPacket pkt;
  pkt.packet_type = CFG_WIFI_CREDS;
  strncpy(pkt.ap_ssid, ap_ssid, 31);
  strncpy(pkt.ap_pass, ap_password, 31);
  strncpy(pkt.home_ssid, home_ssid, 31);
  strncpy(pkt.home_pass, home_password, 31);
  pkt.wifi_mode = (uint8_t)wifiOpMode;

  WiFiUDP udp;
  udp.beginPacket(IPAddress(ip), config_port);
  udp.write((uint8_t *)&pkt, sizeof(pkt));
  udp.endPacket();
  Serial.printf("WiFi creds sent to new slave at %s\n",
                IPAddress(ip).toString().c_str());
}

bool setupWiFi() {
  if (wifiOpMode == WIFI_OP_STA && strlen(home_ssid) > 0) {
    Serial.printf("Connecting to Home WiFi: %s\n", home_ssid);
    WiFi.mode(WIFI_STA);
    WiFi.begin(home_ssid, home_password);
    int attempts = 0;
    while (WiFi.status() != WL_CONNECTED && attempts < 20) {
      delay(500);
      Serial.print(".");
      attempts++;
    }
    if (WiFi.status() == WL_CONNECTED) {
      Serial.printf("\nConnected! IP: %s\n", WiFi.localIP().toString().c_str());
      esp_wifi_set_ps(WIFI_PS_NONE);
      return true;
    }
    Serial.println("\nFailed! Falling back to AP mode.");
    // Forzar broadcast antes de que las tareas lo hagan
    broadcastWiFiCreds();
    lastHeartbeat = millis();
  }

  int targetChannel = wifi_channel;
  if (targetChannel == 0) {
    targetChannel = findBestChannel();
  }

  Serial.printf("Starting AP: %s on Channel: %d\n", ap_ssid, targetChannel);
  WiFi.mode(WIFI_AP);
  WiFi.softAP(ap_ssid, ap_password, targetChannel);
  esp_wifi_set_ps(WIFI_PS_NONE);
  Serial.printf("AP IP: %s\n", WiFi.softAPIP().toString().c_str());
  return true;
}

// =================================================================================
// 8. SERIAL INTERFACE
// =================================================================================

void parseCommand(String input) {
  int comma = input.indexOf(',');
  String cmd = (comma == -1) ? input : input.substring(0, comma);
  String args = (comma == -1) ? "" : input.substring(comma + 1);
  cmd.trim();
  args.trim();

  if (cmd.equalsIgnoreCase("list") || cmd.equalsIgnoreCase("status")) {
    Serial.println("\n--- System Status ---");
    Serial.printf("Protocol: %s | Codec: SBC | WiFi Mode: %s\n",
                  currentMode == MODE_TCP ? "TCP" : "UDP",
                  wifiOpMode == WIFI_OP_AP ? "AP" : "STA");
    Serial.printf("AP SSID: %s | Home SSID: %s\n", ap_ssid, home_ssid);
    if (wifiOpMode == WIFI_OP_STA)
      Serial.printf("IP: %s\n", WiFi.localIP().toString().c_str());
    else
      Serial.printf("AP IP: %s\n", WiFi.softAPIP().toString().c_str());
    Serial.printf("Playout (TCP): %dms | (UDP): %dms\n", playout_delay_tcp,
                  playout_delay_udp);
    Serial.printf("Slaves: %d\n", configured_slave_count);
    for (int i = 0; i < configured_slave_count; i++) {
      Serial.printf("  %d: %s [%s] -> %s, Delay: %dms\n", i + 1,
                    configured_slaves[i].name,
                    macToString(configured_slaves[i].mac).c_str(),
                    roleToString(configured_slaves[i].role),
                    configured_slaves[i].delay_ms);
    }
  } else if (cmd.equalsIgnoreCase("set_mode")) {
    StreamMode m = args.equalsIgnoreCase("udp") ? MODE_UDP : MODE_TCP;
    if (m == currentMode)
      Serial.println("Already in that mode.");
    else {
      isSwitching = true;
      switchingStartTime = millis();
      currentMode = m;
      ackMask = 0;
      Serial.println("Switching protocol...");
    }
  } else if (cmd.equalsIgnoreCase("set_codec")) {
    Serial.println("Only SBC codec is supported on this hardware for stability.");
  } else if (cmd.equalsIgnoreCase("set_wifi_mode")) {
    WiFiOpMode m = args.equalsIgnoreCase("sta") ? WIFI_OP_STA : WIFI_OP_AP;
    if (m == WIFI_OP_STA && strlen(home_ssid) == 0) {
      Serial.println("ERROR: No home WiFi configured!");
      return;
    }
    wifiOpMode = m;
    saveWiFiConfig();

    // IMPORTANTE: Enviar a los esclavos inmediatamente antes de reiniciar
    Serial.println("Broadcasting new WiFi mode to slaves...");
    for (int i = 0; i < 3; i++) { // Enviar 3 veces para asegurar recepción
      broadcastWiFiCreds();
      delay(200);
    }

    Serial.printf("WiFi mode set to %s. Restarting in 2s...\n",
                  m == WIFI_OP_AP ? "AP" : "STA");
    delay(2000);
    ESP.restart();
  } else if (cmd.equalsIgnoreCase("set_home_wifi")) {
    int c2 = args.indexOf(',');
    if (c2 == -1) {
      Serial.println("Usage: set_home_wifi,<ssid>,<password>");
      return;
    }
    String ssid = args.substring(0, c2);
    String pass = args.substring(c2 + 1);
    ssid.trim();
    pass.trim();
    strncpy(home_ssid, ssid.c_str(), 31);
    strncpy(home_password, pass.c_str(), 31);
    saveWiFiConfig();
    broadcastWiFiCreds(); // Enviar credenciales inmediatamente
    Serial.printf("Home WiFi set and broadcasted: %s\n", home_ssid);
  } else if (cmd.equalsIgnoreCase("set_ap_wifi")) {
    int c2 = args.indexOf(',');
    if (c2 == -1) {
      Serial.println("Usage: set_ap_wifi,<ssid>,<password>");
      return;
    }
    String ssid = args.substring(0, c2);
    String pass = args.substring(c2 + 1);
    strncpy(ap_ssid, ssid.c_str(), 31);
    strncpy(ap_password, pass.c_str(), 31);
    saveWiFiConfig();
    pendingWiFiCredsBroadcast = true;
    Serial.printf("AP WiFi set: %s\n", ap_ssid);
  } else if (cmd.equalsIgnoreCase("set_role")) {
    int c2 = args.indexOf(',');
    if (c2 == -1) {
      Serial.println("Usage: set_role,<id>,<left|right|stereo>");
      return;
    }
    String id = args.substring(0, c2);
    String r_s = args.substring(c2 + 1);
    int idx = findSlave(id);
    if (idx == -1 && id.toInt() > 0)
      idx = id.toInt() - 1;
    if (idx >= 0 && idx < configured_slave_count) {
      SlaveRole r = ROLE_UNASSIGNED;
      if (r_s.equalsIgnoreCase("left"))
        r = ROLE_LEFT;
      else if (r_s.equalsIgnoreCase("right"))
        r = ROLE_RIGHT;
      else if (r_s.equalsIgnoreCase("stereo"))
        r = ROLE_STEREO;
      if (r != ROLE_UNASSIGNED) {
        configured_slaves[idx].role = r;
        saveConfig();
        sendConfigToSlave(idx, true);
        Serial.println("Role set.");
      }
    } else
      Serial.println("Slave not found.");
  } else if (cmd.equalsIgnoreCase("set_delay")) {
    int c2 = args.indexOf(',');
    if (c2 == -1) {
      Serial.println("Usage: set_delay,<id>,<ms>");
      return;
    }
    String id = args.substring(0, c2);
    int d = args.substring(c2 + 1).toInt();
    int idx = findSlave(id);
    if (idx == -1 && id.toInt() > 0)
      idx = id.toInt() - 1;
    if (idx >= 0 && idx < configured_slave_count) {
      configured_slaves[idx].delay_ms = d;
      saveConfig();
      sendConfigToSlave(idx, true);
      Serial.println("Delay set.");
    }
  } else if (cmd.equalsIgnoreCase("broadcast_wifi")) {
    broadcastWiFiCreds();
  } else if (cmd.equalsIgnoreCase("help")) {
    printHelp();
  } else if (cmd.equalsIgnoreCase("save")) {
    saveConfig();
    saveWiFiConfig();
  } else if (cmd.equalsIgnoreCase("set_volume")) {
    int val = args.toInt();
    if (val < 0)
      val = 0;
    if (val > 100)
      val = 100;
    system_volume = val;
    saveConfig();
    Serial.printf("Volume set to %d%%\n", system_volume);
  } else if (cmd.equalsIgnoreCase("set_drop_threshold")) {
    int val = args.toInt();
    if (val < 1)
      val = 1;
    if (val > 250)
      val = 250;
    tcp_drop_threshold = val;
    saveConfig();
    Serial.printf("TCP Drop Threshold set to %d\n", tcp_drop_threshold);
  } else if (cmd.equalsIgnoreCase("set_system_delay")) {
    int c2 = args.indexOf(',');
    if (c2 == -1) {
      Serial.println("Usage: set_system_delay,<udp|tcp>,<ms>");
      return;
    }
    String mode = args.substring(0, c2);
    int val = args.substring(c2 + 1).toInt();
    if (mode.equalsIgnoreCase("udp"))
      playout_delay_udp = val;
    else if (mode.equalsIgnoreCase("tcp"))
      playout_delay_tcp = val;
    saveConfig();
    Serial.printf("System delay (%s) set to %dms\n", mode.c_str(), val);
  } else if (cmd.equalsIgnoreCase("set_eq")) {
    // Usage: set_eq,<band 1-5>,<gain dB -12 to 12>
    int c2 = args.indexOf(',');
    if (c2 == -1) {
      Serial.println("Usage: set_eq,<band 1-5>,<dB -12 to 12>");
      return;
    }
    int band = args.substring(0, c2).toInt() - 1;
    float gain = args.substring(c2 + 1).toFloat();
    if (band >= 0 && band < EQ_BANDS && gain >= -12.0f && gain <= 12.0f) {
      eq_gains[band] = gain;
      computeEQCoeffs(band);
      saveEQConfig();
      Serial.printf("EQ Band %d (%.0fHz) = %.1f dB\n", band + 1, eq_freqs[band], gain);
    } else {
      Serial.println("Invalid band (1-5) or gain (-12 to 12).");
    }
  } else if (cmd.equalsIgnoreCase("eq_on")) {
    eq_enabled = true;
    saveEQConfig();
    Serial.println("EQ enabled.");
  } else if (cmd.equalsIgnoreCase("eq_off")) {
    eq_enabled = false;
    saveEQConfig();
    Serial.println("EQ disabled.");
  } else if (cmd.equalsIgnoreCase("eq_status")) {
    Serial.printf("EQ: %s\n", eq_enabled ? "ON" : "OFF");
    Serial.printf("  60Hz: %.1fdB | 230Hz: %.1fdB | 910Hz: %.1fdB | 3.6kHz: %.1fdB | 14kHz: %.1fdB\n",
      eq_gains[0], eq_gains[1], eq_gains[2], eq_gains[3], eq_gains[4]);
  } else if (cmd.equalsIgnoreCase("clear")) {
    clearConfig();
  } else {
    Serial.println("Unknown command.");
  }
}

int findSlave(String id) {
  for (int i = 0; i < configured_slave_count; i++) {
    if (id.equalsIgnoreCase(configured_slaves[i].name))
      return i;
    if (id.equalsIgnoreCase(macToString(configured_slaves[i].mac)))
      return i;
  }
  return -1;
}

void printHelp() {
  Serial.println("\n--- SonicStream v4.3 Help ---");
  Serial.println("status              - System status");
  Serial.println("set_mode,<udp|tcp>  - Switch protocol");
  Serial.println("set_wifi_mode,<ap|sta> - Switch WiFi mode");
  Serial.println("set_home_wifi,<ssid>,<pass> - Set home WiFi");
  Serial.println("set_ap_wifi,<ssid>,<pass>   - Set AP WiFi");
  Serial.println("broadcast_wifi      - Send creds to slaves");
  Serial.println("set_role,<#>,<role> - Set slave role");
  Serial.println("set_delay,<#>,<ms>  - Set slave delay");
  Serial.println("set_volume,<0-100>   - Set global volume");
  Serial.println("set_system_delay,<udp|tcp>,<ms> - Set global playout delay");
  Serial.println("set_eq,<band>,<dB>       - Set EQ band gain (band 1-5, dB -12 to 12)");
  Serial.println("eq_on / eq_off           - Enable/disable EQ");
  Serial.println("eq_status                - Show EQ settings");
  Serial.println("save / clear        - NVS Management");
}

// =================================================================================
// 9. WEB SERVER
// =================================================================================

const char *index_html = R"rawliteral(
<!DOCTYPE HTML><html>
<head>
  <title>SonicStream v4.3</title>
  <meta name="viewport" content="width=device-width, initial-scale=1">
  <style>
    * { box-sizing: border-box; }
    body { font-family: Arial, sans-serif; background: #121212; color: #e0e0e0; margin: 0; padding: 15px; }
    .container { max-width: 800px; margin: 0 auto; }
    h1,h2 { color: #bb86fc; text-align: center; margin-top: 5px; }
    .card { background: #1e1e1e; padding: 20px; margin-bottom: 20px; border-radius: 10px; box-shadow: 0 4px 10px rgba(0,0,0,0.5); width: 100%; }
    .btn { background: #bb86fc; color: #000; padding: 10px 18px; border: none; border-radius: 5px; cursor: pointer; margin: 5px 3px; font-weight: bold; }
    .btn:hover { background: #9965f4; }
    .btn-teal { background: #03dac6; }
    input[type=text], input[type=password], input[type=number], select {
      padding: 8px; border-radius: 5px; border: 1px solid #333; background: #2c2c2c; color: #fff; margin: 5px 0; width: 100%; display: block;
    }
    .table-container { width: 100%; overflow-x: auto; margin-top: 10px; }
    table { width: 100%; border-collapse: collapse; min-width: 450px; }
    th,td { padding: 8px 6px; text-align: left; border-bottom: 1px solid #333; vertical-align: middle; }
    th { color: #03dac6; }
    td input, td select { margin: 0; display: inline-block; width: 100%; }
    .status { color: #03dac6; font-weight: bold; }
  </style>
</head>
<body>
  <div class="container">
  <h1>SonicStream v4.3</h1>
  <div class="card">
    <h2>System Status</h2>
    <p>Protocol: <span class="status" id="protocol">---</span> | Codec: <span class="status" id="codec">SBC</span> | WiFi Mode: <span class="status" id="wifiMode">---</span></p>
    <p>Volume: <span class="status" id="volVal">80</span>%</p>
    <input type="range" id="volSlider" min="0" max="100" value="80" style="width:100%" onchange="setVolume(this.value)">
    <p>IP: <span class="status" id="ipAddr">---</span></p>
    <button class="btn btn-teal" onclick="setMode('udp')">UDP Mode</button>
    <button class="btn btn-teal" onclick="setMode('tcp')">TCP Mode</button>
    <button class="btn" onclick="setWifiMode('ap')">AP Mode</button>
    <button class="btn" onclick="setWifiMode('sta')">STA Mode</button>
    <div style="margin-top:15px; border-top: 1px solid #333; padding-top:10px;">
      <p><strong>System Playout Delays:</strong></p>
      <div style="display:flex; align-items:center; gap:8px; margin-bottom:8px;">
        <span style="min-width:110px;">UDP Delay (ms):</span>
        <input type="number" id="playoutUdp" style="width:90px; margin:0;">
        <button class="btn btn-teal" onclick="setSystemDelay('udp')">Set UDP</button>
      </div>
      <div style="display:flex; align-items:center; gap:8px;">
        <span style="min-width:110px;">TCP Delay (ms):</span>
        <input type="number" id="playoutTcp" style="width:90px; margin:0;">
        <button class="btn btn-teal" onclick="setSystemDelay('tcp')">Set TCP</button>
      </div>
    </div>
  </div>
  <div class="card">
    <h2>WiFi Configuration</h2>
    <p><strong>AP Settings:</strong></p>
    <input id="apSsid" placeholder="AP SSID">
    <input id="apPass" type="password" placeholder="AP Password">
    <button class="btn" onclick="saveAP()">Save AP</button>
    <p style="margin-top:15px;"><strong>Home WiFi:</strong></p>
    <input id="homeSsid" placeholder="Home SSID">
    <input id="homePass" type="password" placeholder="Home Password">
    <button class="btn" onclick="saveHome()">Save Home WiFi</button>
    <button class="btn btn-teal" onclick="broadcastWifi()">Broadcast to Slaves</button>
  </div>
  <div class="card">
    <h2>Slaves</h2>
    <button class="btn" onclick="fetchSlaves()">Refresh</button>
    <div class="table-container">
      <table id="slaveTable"><thead><tr><th>Status</th><th>Name</th><th>MAC</th><th>Role</th><th>Delay</th></tr></thead><tbody></tbody></table>
    </div>
    <button class="btn btn-teal" style="width:100%;margin-top:15px" onclick="saveSlaves()">SAVE ALL</button>
  </div>
  <div class="card">
    <h2>Equalizer (5 Band)</h2>
    <p>EQ: <span class="status" id="eqStatus">OFF</span>
       <button class="btn btn-teal" onclick="toggleEQ(true)">ON</button>
       <button class="btn" onclick="toggleEQ(false)">OFF</button></p>
    <table style="width:100%">
      <tr><td>60Hz</td><td><input type="range" id="eq0" min="-12" max="12" value="0" step="1" oninput="eqLabel(0)" onchange="setEQ(0)"></td><td id="eq0v">0dB</td></tr>
      <tr><td>230Hz</td><td><input type="range" id="eq1" min="-12" max="12" value="0" step="1" oninput="eqLabel(1)" onchange="setEQ(1)"></td><td id="eq1v">0dB</td></tr>
      <tr><td>910Hz</td><td><input type="range" id="eq2" min="-12" max="12" value="0" step="1" oninput="eqLabel(2)" onchange="setEQ(2)"></td><td id="eq2v">0dB</td></tr>
      <tr><td>3.6kHz</td><td><input type="range" id="eq3" min="-12" max="12" value="0" step="1" oninput="eqLabel(3)" onchange="setEQ(3)"></td><td id="eq3v">0dB</td></tr>
      <tr><td>14kHz</td><td><input type="range" id="eq4" min="-12" max="12" value="0" step="1" oninput="eqLabel(4)" onchange="setEQ(4)"></td><td id="eq4v">0dB</td></tr>
    </table>
    <button class="btn" onclick="resetEQ()" style="margin-top:10px">Reset Flat</button>
  </div>
  </div>
<script>
let slaves=[];
function api(u,m,b){return fetch(u,{method:m||'GET',headers:b?{'Content-Type':'application/json'}:{},body:b?JSON.stringify(b):null});}
function fetchInfo(){
  api('/api/system/info').then(r=>r.json()).then(d=>{
    document.getElementById('protocol').innerText=d.protocol;
    document.getElementById('codec').innerText=d.codec;
    document.getElementById('wifiMode').innerText=d.wifi_mode;
    document.getElementById('ipAddr').innerText=d.ip;
    document.getElementById('apSsid').value=d.ap_ssid;
    document.getElementById('homeSsid').value=d.home_ssid;
    document.getElementById('playoutUdp').value=d.delay_udp;
    document.getElementById('playoutTcp').value=d.delay_tcp;
    document.getElementById('volVal').innerText=d.volume;
    document.getElementById('volSlider').value=d.volume;
    document.getElementById('eqStatus').innerText=d.eq_enabled?'ON':'OFF';
    if(d.eq_gains){for(let i=0;i<5;i++){document.getElementById('eq'+i).value=d.eq_gains[i];eqLabel(i);}}
  });
}
function fetchSlaves(){
  api('/api/slaves').then(r=>r.json()).then(d=>{
    slaves=d;
    let tb=document.querySelector('#slaveTable tbody');tb.innerHTML='';
    d.forEach(s=>{
      let dot=s.online?'\u{1F7E2}':'\u{1F534}';
      tb.innerHTML+=`<tr><td>${dot}</td><td><input value="${s.name}" id="n_${s.mac.replace(/:/g,'')}"></td><td>${s.mac}</td>
      <td><select id="r_${s.mac.replace(/:/g,'')}"><option value="left" ${s.role==1?'selected':''}>Left</option>
      <option value="right" ${s.role==2?'selected':''}>Right</option><option value="stereo" ${s.role==3?'selected':''}>Stereo</option>
      <option value="unassigned" ${s.role==0?'selected':''}>Unassigned</option></select></td>
      <td><input type="number" value="${s.delay}" id="d_${s.mac.replace(/:/g,'')}" style="width:60px"></td></tr>`;
    });
  });
}
function setMode(m){if(confirm('Switch protocol?'))api('/api/system/mode?val='+m,'POST').then(()=>alert('Switching...'));}
function setWifiMode(m){if(confirm('Switch WiFi mode?'))api('/api/wifi/mode?val='+m,'POST').then(()=>alert('Restarting...'));}
function setVolume(v){
  document.getElementById('volVal').innerText=v;
  api('/api/system/volume?val='+v,'POST');
}
function setSystemDelay(m){
  let val = document.getElementById(m=='udp'?'playoutUdp':'playoutTcp').value;
  api('/api/system/delay?mode='+m+'&val='+val,'POST').then(()=>alert('Delay updated!'));
}
function saveAP(){api('/api/wifi/ap','POST',{ssid:document.getElementById('apSsid').value,pass:document.getElementById('apPass').value}).then(()=>alert('Saved!'));}
function saveHome(){api('/api/wifi/home','POST',{ssid:document.getElementById('homeSsid').value,pass:document.getElementById('homePass').value}).then(()=>alert('Saved!'));}
function broadcastWifi(){api('/api/wifi/broadcast','POST').then(()=>alert('Broadcast sent!'));}
function saveSlaves(){
  let u=slaves.map(s=>({mac:s.mac,name:document.getElementById('n_'+s.mac.replace(/:/g,'')).value,
    role:document.getElementById('r_'+s.mac.replace(/:/g,'')).value,delay:document.getElementById('d_'+s.mac.replace(/:/g,'')).value}));
  api('/api/slaves/bulk_update','POST',{slaves:u}).then(()=>{alert('Saved!');fetchSlaves();});
}
function eqLabel(b){document.getElementById('eq'+b+'v').innerText=document.getElementById('eq'+b).value+'dB';}
function setEQ(b){api('/api/eq/set?band='+(b+1)+'&gain='+document.getElementById('eq'+b).value,'POST');}
function toggleEQ(on){api('/api/eq/toggle?val='+(on?'on':'off'),'POST').then(()=>fetchInfo());}
function resetEQ(){for(let i=0;i<5;i++){document.getElementById('eq'+i).value=0;eqLabel(i);setEQ(i);}}
fetchInfo();fetchSlaves();setInterval(fetchSlaves,10000);
</script>
</body></html>
)rawliteral";

void handleRoot() { server.send(200, "text/html", index_html); }

void handleSystemInfo() {
  String json = "{\"protocol\":\"" +
                String(currentMode == MODE_TCP ? "TCP" : "UDP") + "\",";
  json += "\"codec\":\"SBC\",";
  json += "\"wifi_mode\":\"" + String(wifiOpMode == WIFI_OP_AP ? "AP" : "STA") +
          "\",";
  json += "\"ip\":\"" +
          (wifiOpMode == WIFI_OP_AP ? WiFi.softAPIP().toString()
                                    : WiFi.localIP().toString()) +
          "\",";
  json += "\"ap_ssid\":\"" + String(ap_ssid) + "\",";
  json += "\"home_ssid\":\"" + String(home_ssid) + "\",";
  json += "\"delay_udp\":" + String(playout_delay_udp) + ",";
  json += "\"delay_tcp\":" + String(playout_delay_tcp) + ",";
  json += "\"volume\":" + String(system_volume) + ",";
  json += "\"drop_threshold\":" + String(tcp_drop_threshold) + ",";
  json += "\"eq_enabled\":" + String(eq_enabled ? "true" : "false") + ",";
  json += "\"eq_gains\":[" + String(eq_gains[0],1) + "," + String(eq_gains[1],1) + ","
       + String(eq_gains[2],1) + "," + String(eq_gains[3],1) + "," + String(eq_gains[4],1) + "]}";
  server.send(200, "application/json", json);
}

void handleListSlaves() {
  String json = "[";
  xSemaphoreTake(slaveLock, portMAX_DELAY);
  unsigned long now = millis();
  for (int i = 0; i < configured_slave_count; i++) {
    if (i > 0)
      json += ",";
    // v4.2: Slave is considered online if seen within last 15 seconds
    bool online = (now - configured_slaves[i].last_seen < 15000);
    json += "{\"name\":\"" + String(configured_slaves[i].name) + "\",";
    json += "\"mac\":\"" + macToString(configured_slaves[i].mac) + "\",";
    json += "\"role\":" + String(configured_slaves[i].role) + ",";
    json += "\"delay\":" + String(configured_slaves[i].delay_ms) + ",";
    json += "\"online\":" + String(online ? "true" : "false") + "}";
  }
  xSemaphoreGive(slaveLock);
  json += "]";
  server.send(200, "application/json", json);
}

void handleBulkUpdate() {
  if (!server.hasArg("plain")) {
    server.send(400, "text/plain", "No body");
    return;
  }
  String body = server.arg("plain");
  int cursor = 0;
  while ((cursor = body.indexOf("{", cursor)) != -1) {
    int end = body.indexOf("}", cursor);
    if (end == -1)
      break;
    String obj = body.substring(cursor, end + 1);
    auto get = [&](String k) {
      int s = obj.indexOf("\"" + k + "\":\"");
      if (s == -1)
        return String("");
      s += k.length() + 4;
      return obj.substring(s, obj.indexOf("\"", s));
    };
    String mac = get("mac");
    if (mac.length() > 0) {
      parseCommand("set_name," + mac + "," + get("name"));
      parseCommand("set_role," + mac + "," + get("role"));
      parseCommand("set_delay," + mac + "," + get("delay"));
    }
    cursor = end + 1;
  }
  server.send(200, "text/plain", "OK");
}

void udp_config_receiver_task(void *pv) {
  WiFiUDP udp;
  udp.beginMulticast(multicast_ip, config_port);
  uint8_t buf[256];
  while (true) {
    int ps = udp.parsePacket();
    if (ps > 0 && ps <= sizeof(buf)) {
      udp.read(buf, ps);
      if (ps == sizeof(SlaveAnnouncePacket)) {
        SlaveAnnouncePacket *pkt = (SlaveAnnouncePacket *)buf;
        xSemaphoreTake(slaveLock, portMAX_DELAY);
        int found = -1;
        for (int i = 0; i < configured_slave_count; i++) {
          if (memcmp(configured_slaves[i].mac, pkt->mac, 6) == 0) {
            found = i;
            break;
          }
        }
        if (found == -1 && configured_slave_count < MAX_SLAVES) {
          found = configured_slave_count++;
          memcpy(configured_slaves[found].mac, pkt->mac, 6);
          sprintf(configured_slaves[found].name, "Slave%d", found + 1);

          // MEJORA 1: Enviar credenciales WiFi automáticamente al nuevo esclavo
          // Solo si estamos en modo AP (para que el esclavo pueda conectarse
          // luego al Home WiFi) O si el esclavo acaba de aparecer.
          sendWiFiCredsToIP(pkt->ip_addr);
        }
        if (found != -1) {
          configured_slaves[found].ip_addr = pkt->ip_addr;
          configured_slaves[found].last_seen = millis(); // v4.2: Track liveness
          if (isSwitching && pkt->ack_mode_change)
            ackMask |= (1 << found);
        }
        xSemaphoreGive(slaveLock);
      }
    }
    vTaskDelay(10);
  }
}

// =================================================================================
// 10. SETUP & LOOP
// =================================================================================

void setup() {
  Serial.begin(115200);
  delay(2000);
  Serial.println("\n--- SonicStream Master v4.3 ---");

  slaveLock = xSemaphoreCreateMutex();
  clientsLock = xSemaphoreCreateMutex();
  psram_buffer_lock = xSemaphoreCreateMutex();

  loadWiFiConfig();
  loadConfig();
  Serial.printf("Boot: Protocol=%s, WiFi=%s\n",
                currentMode == MODE_TCP ? "TCP" : "UDP",
                wifiOpMode == WIFI_OP_AP ? "AP" : "STA");

  // v4.2: Reduced from 1MB to 64KB (was 99.5% unused).
  // 64KB = ~360ms of audio at 44.1kHz stereo 16-bit, still 30x more than needed.
  i2s_input_buffer.buffer = (uint8_t *)ps_malloc(64 * 1024);
  i2s_input_buffer.capacity = 64 * 1024;
  i2s_input_buffer.filled = 0;

  // v4.2: Initialize 5-Band EQ
  initEQ();
  loadEQConfig();

  setupWiFi();

  i2s_config_t i2sc = {(i2s_mode_t)(I2S_MODE_SLAVE | I2S_MODE_RX),
                       SAMPLE_RATE,
                       I2S_BITS_PER_SAMPLE_16BIT,
                       I2S_CHANNEL_FMT_RIGHT_LEFT,
                       I2S_COMM_FORMAT_STAND_I2S,
                       ESP_INTR_FLAG_LEVEL1,
                       6,
                       256,
                       true, // tx_desc_auto_clear: prevent replaying old buffer
                       false,
                       -1};
  i2s_pin_config_t i2sp = {-1, I2S_BCK_PIN, I2S_WS_PIN, -1, I2S_DATA_PIN};
  i2s_driver_install(I2S_NUM, &i2sc, 0, NULL);
  i2s_set_pin(I2S_NUM, &i2sp);

  pinMode(BUTTON_PIN, INPUT_PULLUP);
  pinMode(BUTTON_PIN, INPUT_PULLUP);

  // Dynamic Queue Allocation for v3.5
  // Calculate exact size needed based on current mode
  size_t payloadSize =
      (currentMode == MODE_TCP) ? MAX_TCP_PAYLOAD : MAX_UDP_PAYLOAD;
  // NetworkPacket struct has 'uint8_t data[MAX_PACKET_SIZE]' (1460).
  // In UDP mode, we only use 300 bytes.

  size_t itemSize =
      (currentMode == MODE_TCP)
          ? sizeof(NetworkPacket)
          : (sizeof(NetworkPacket) - MAX_PACKET_SIZE + MAX_UDP_PAYLOAD);

  Serial.printf("Allocating Queue: %d items of size %d bytes (Mode: %s)\n",
                SBC_QUEUE_SIZE, itemSize,
                currentMode == MODE_TCP ? "TCP" : "UDP");

  uint8_t *queue_storage = (uint8_t *)ps_malloc(SBC_QUEUE_SIZE * itemSize);
  StaticQueue_t *queue_struct =
      (StaticQueue_t *)ps_malloc(sizeof(StaticQueue_t));

  if (queue_storage && queue_struct) {
    sbc_packet_queue = xQueueCreateStatic(SBC_QUEUE_SIZE, itemSize,
                                          queue_storage, queue_struct);
  } else {
    Serial.println("Failed to allocate PSRAM for Queue! Fallback to small "
                   "internal queue.");
    sbc_packet_queue = xQueueCreate(20, sizeof(NetworkPacket));
  }

  if (sbc_packet_queue == NULL) {
    Serial.println("CRITICAL: Queue creation failed!");
    while (1)
      delay(1000);
  }

  xTaskCreatePinnedToCore(i2s_reader_task, "Reader", 4096, NULL, 10, NULL, 1);
  xTaskCreatePinnedToCore(sbc_encoder_task, "Encoder", 32768, NULL, 5, NULL, 1);

  if (currentMode == MODE_UDP)
    xTaskCreatePinnedToCore(udp_sender_task, "UDPSend", 4096, NULL, 7, NULL, 0);
  else {
    xTaskCreatePinnedToCore(tcp_acceptor_task, "Accept", 4096, NULL, 6, NULL,
                            0);
    xTaskCreatePinnedToCore(tcp_broadcast_task, "TCPBcast", 4096, NULL, 7, NULL,
                            0);
  }
  xTaskCreate(udp_config_receiver_task, "CfgRx", 4096, NULL, 6, NULL);

  server.on("/", handleRoot);
  server.on("/api/system/info", HTTP_GET, handleSystemInfo);
  server.on("/api/system/drop_threshold", HTTP_POST, []() {
    if (server.hasArg("val")) {
      parseCommand("set_drop_threshold," + server.arg("val"));
      server.send(200);
    } else
      server.send(400);
  });
  server.on("/api/system/mode", HTTP_POST, []() {
    if (server.hasArg("val")) {
      parseCommand("set_mode," + server.arg("val"));
      server.send(200);
    } else
      server.send(400);
  });
  server.on("/api/system/codec", HTTP_POST, []() {
    if (server.hasArg("val")) {
      parseCommand("set_codec," + server.arg("val"));
      server.send(200);
    } else
      server.send(400);
  });
  server.on("/api/wifi/mode", HTTP_POST, []() {
    if (server.hasArg("val")) {
      parseCommand("set_wifi_mode," + server.arg("val"));
      server.send(200);
    } else
      server.send(400);
  });
  server.on("/api/wifi/ap", HTTP_POST, []() {
    if (server.hasArg("plain")) {
      String b = server.arg("plain");
      int s1 = b.indexOf("\"ssid\":\"") + 8;
      int e1 = b.indexOf("\"", s1);
      int s2 = b.indexOf("\"pass\":\"") + 8;
      int e2 = b.indexOf("\"", s2);
      if (s1 > 7 && s2 > 7) {
        strncpy(ap_ssid, b.substring(s1, e1).c_str(), 31);
        strncpy(ap_password, b.substring(s2, e2).c_str(), 31);
        saveWiFiConfig();
      }
      server.send(200);
    } else
      server.send(400);
  });
  server.on("/api/wifi/home", HTTP_POST, []() {
    if (server.hasArg("plain")) {
      String b = server.arg("plain");
      int s1 = b.indexOf("\"ssid\":\"") + 8;
      int e1 = b.indexOf("\"", s1);
      int s2 = b.indexOf("\"pass\":\"") + 8;
      int e2 = b.indexOf("\"", s2);
      if (s1 > 7 && s2 > 7) {
        strncpy(home_ssid, b.substring(s1, e1).c_str(), 31);
        strncpy(home_password, b.substring(s2, e2).c_str(), 31);
        saveWiFiConfig();
        pendingWiFiCredsBroadcast = true;
      }
      server.send(200);
    } else
      server.send(400);
  });
  server.on("/api/wifi/broadcast", HTTP_POST, []() {
    broadcastWiFiCreds();
    server.send(200);
  });
  server.on("/api/system/delay", HTTP_POST, []() {
    if (server.hasArg("mode") && server.hasArg("val")) {
      parseCommand("set_system_delay," + server.arg("mode") + "," +
                   server.arg("val"));
      server.send(200);
    } else
      server.send(400);
  });
  server.on("/api/system/volume", HTTP_POST, []() {
    if (server.hasArg("val")) {
      parseCommand("set_volume," + server.arg("val"));
      server.send(200);
    } else
      server.send(400);
  });
  server.on("/api/slaves", HTTP_GET, handleListSlaves);
  server.on("/api/slaves/bulk_update", HTTP_POST, handleBulkUpdate);
  // v4.2: EQ API
  server.on("/api/eq/set", HTTP_POST, []() {
    if (server.hasArg("band") && server.hasArg("gain")) {
      parseCommand("set_eq," + server.arg("band") + "," + server.arg("gain"));
      server.send(200);
    } else server.send(400);
  });
  server.on("/api/eq/toggle", HTTP_POST, []() {
    if (server.hasArg("val")) {
      parseCommand(server.arg("val") == "on" ? "eq_on" : "eq_off");
      server.send(200);
    } else server.send(400);
  });
  server.on("/api/eq/status", HTTP_GET, []() {
    String json = "{\"enabled\":" + String(eq_enabled ? "true" : "false") + ",";
    json += "\"gains\":[" + String(eq_gains[0],1) + "," + String(eq_gains[1],1) + ","
         + String(eq_gains[2],1) + "," + String(eq_gains[3],1) + "," + String(eq_gains[4],1) + "]}";
    server.send(200, "application/json", json);
  });
  server.begin();
  printHelp();
}

void loop() {
  if (digitalRead(BUTTON_PIN) == LOW) {
    delay(50);
    if (digitalRead(BUTTON_PIN) == LOW) {
      currentMode = (currentMode == MODE_UDP) ? MODE_TCP : MODE_UDP;
      isSwitching = true;
      switchingStartTime = millis();
      ackMask = 0;
      Serial.printf("\n--- Button -> %s ---\n",
                    currentMode == MODE_TCP ? "TCP" : "UDP");
      while (digitalRead(BUTTON_PIN) == LOW)
        delay(10);
    }
  }
  if (Serial.available()) {
    String s = Serial.readStringUntil('\n');
    s.trim();
    if (s.length())
      parseCommand(s);
  }
  server.handleClient();
  vTaskDelay(10);
}

String macToString(const uint8_t *m) {
  char s[18];
  sprintf(s, "%02X:%02X:%02X:%02X:%02X:%02X", m[0], m[1], m[2], m[3], m[4],
          m[5]);
  return String(s);
}
const char *roleToString(SlaveRole r) {
  if (r == ROLE_LEFT)
    return "Left";
  if (r == ROLE_RIGHT)
    return "Right";
  if (r == ROLE_STEREO)
    return "Stereo";
  return "Unassigned";
}
