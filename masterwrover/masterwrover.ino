/**
 * =================================================================================
 * Master WROVER - SonicStream v5.2 (Modo Música / Modo Video + Dual-Codec)
 * =================================================================================
 * Features:
 * 1. Dual Profiles (toggled via Master BOOT button or Web UI):
 *    - Modo Música (Default): TCP + Home WiFi (STA, auto-AP fallback) + aptX (500ms buffer)
 *    - Modo Video (Low Latency): UDP + Direct AP + SBC-XQ Bitpool 42 (30ms buffer)
 * 2. Selectable SBC-XQ Bitpool (32, 42, 53, 64) on the fly via WebServer/Serial
 * 3. Configurable UDP Redundancy (FEC ON/OFF) on the fly via WebServer/Serial
 * 4. Multi-Slave optimization: Core rebalance + smooth clock sync + fast AP/STA reconnect
 */

#include "AudioTools.h"
#include "AudioTools/AudioCodecs/CodecSBC.h"
#include "openaptx.h"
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
#define DEFAULT_SBC_BITPOOL 42 // v5.1: Default SBC-XQ Bitpool 42 (~264 kbps, 96-byte frames)
#define SBC_ALLOCATION SBC_AM_LOUDNESS

#define MAX_PACKET_SIZE 1460
#define MAX_UDP_PAYLOAD 560 // v5.2: Fits 4 SBC-XQ frames (~11.6ms, ~86 pkt/s)
#define MAX_TCP_PAYLOAD 1440
#define DEFAULT_DROP_THRESHOLD 10
uint16_t playout_delay_udp = 30;
uint16_t playout_delay_tcp = 500; // v5.1: Default 500ms for Modo Música safety
uint8_t system_volume = 80;
uint8_t sbc_bitpool = DEFAULT_SBC_BITPOOL;
volatile bool udp_fec_enabled = false; // v5.2: Optional UDP redundancy (FEC), default OFF for lighter multi-slave airtime
volatile bool codecReloadRequested = false;
#define SYNC_PERIOD_SECONDS 5 // v5.2: 5s sync period + immediate SYNC_PULSE on slave connect
#define MAX_SLAVES 10
#define MAX_TCP_CLIENTS 10
#define SBC_QUEUE_SIZE 400

// Default AP credentials
#define DEFAULT_AP_SSID "SonicStream_v5.2"
#define DEFAULT_AP_PASSWORD "password123"
#define DEFAULT_AP_CHANNEL 0 // 0 means AUTO channel selection

IPAddress multicast_ip(239, 0, 0, 1);
uint16_t stream_port = 1234;
uint16_t config_port = 1235;

// =================================================================================
// 2. DATA STRUCTURES & GLOBALS
// =================================================================================

enum StreamMode : uint8_t { MODE_UDP, MODE_TCP };
enum AudioCodecType : uint8_t { CODEC_SBC = 0, CODEC_APTX = 1 };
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
  CFG_WIFI_MODE = 2,
  CFG_SLAVE_REBOOT = 3 // v4.4: Remote reboot (slaves only)
};

// v4.4: Remote slave reboot. 12 bytes -> unique size vs. other config packets
// (MasterConfig=6, SlaveAnnounce=11, WiFiCreds=130). target_mac FF:FF:FF:FF:FF:FF
// means "all slaves". The master never reacts to this packet.
#define SLAVE_REBOOT_MAGIC 0x52424F54 // "RBOT"
struct __attribute__((packed)) SlaveRebootPacket {
  uint8_t packet_type; // CFG_SLAVE_REBOOT
  uint32_t magic;      // SLAVE_REBOOT_MAGIC
  uint8_t target_mac[6];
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

struct __attribute__((packed)) SlaveConfigPacket {
  uint8_t role;
  uint16_t delay_ms;
  uint8_t mode;
  uint8_t is_switching;
  AudioCodecType codec;
  uint8_t wifi_mode;
  uint8_t sbc_bitpool;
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
WiFiOpMode wifiOpMode = WIFI_OP_STA; // v5.1: Default Modo Música (STA, falls back to AP if no home_ssid)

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

// State (v5.1: Modo Música defaults -> TCP + aptX)
StreamMode currentMode = MODE_TCP;
AudioCodecType currentCodec = CODEC_APTX;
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
volatile bool isSwitching = false;
unsigned long switchingStartTime = 0;
bool systemReady = false;
bool pendingWiFiCredsBroadcast = false;
bool wifiFallbackActive = false; // v4.4: True if STA configured had no SSID or fell back to AP
volatile unsigned long lastStationAssocTime = 0;
uint8_t prevApStationCount = 0;

// Timing Globals
volatile unsigned long lastSync = 0;
unsigned long lastBcast = 0, lastHeartbeat = 0;

// =================================================================================
// 3. FORWARD DECLARATIONS
// =================================================================================

void saveConfig();
void loadConfig();
void saveWiFiConfig();
void loadWiFiConfig();
void clearConfig();
void applyProfile(bool musicMode);
void sendConfigToSlave(int idx, bool force = false);
void broadcastWiFiCreds();
void sendWiFiCredsToIP(uint32_t ip);
int sendRebootToSlaves(int idx = -1);
void parseCommand(String command);
void printHelp();
int findSlave(String id);
String macToString(const uint8_t *mac);
const char *roleToString(SlaveRole role);
int findBestChannel();
String jsonEscape(const char *s);

bool hasConnectedTcpClient() {
  for (int i = 0; i < MAX_TCP_CLIENTS; i++) {
    if (audioClients[i] && audioClients[i]->connected())
      return true;
  }
  return false;
}

// =================================================================================
// 4. AUDIO OUTPUT PACKER
// =================================================================================

class QueueOutput : public AudioOutput {
private:
  NetworkPacket pending_packet;
  bool pending_active = false;

  void send_pending() {
    if (!pending_active || pending_packet.len == 0 || isSwitching) {
      pending_active = false;
      pending_packet.len = 0;
      return;
    }
    uint16_t d =
        (currentMode == MODE_TCP) ? playout_delay_tcp : playout_delay_udp;
    pending_packet.timestamp = micros() + (d * 1000);
    pending_packet.sequence_number = packet_sequence_number++;
    xQueueSend(sbc_packet_queue, &pending_packet, 0);
    pending_active = false;
    pending_packet.len = 0;
  }

public:
  void reset() {
    pending_active = false;
    pending_packet.len = 0;
  }

  size_t write(const uint8_t *data, size_t len) {
    if (len == 0 || isSwitching)
      return len;

    // v5.2: In TCP mode use 1024B for aptX (8x128B = 23.2ms) or MAX_TCP_PAYLOAD for SBC.
    // In UDP mode use 512B for aptX (4x128B = 11.6ms, ~86 pkt/s) or 4 SBC frames (~11.6ms).
    size_t chunk_size =
        (currentCodec == CODEC_APTX)
            ? ((currentMode == MODE_TCP) ? 1024 : 512)
            : ((currentMode == MODE_TCP) ? MAX_TCP_PAYLOAD
                                         : min((size_t)MAX_UDP_PAYLOAD, len * 4));

    // If we have an active packet, check if this new data fits
    if (pending_active) {
      if (pending_packet.len + len <= chunk_size) {
        memcpy(pending_packet.data + pending_packet.len, data, len);
        pending_packet.len += len;
        if (pending_packet.len == chunk_size) {
          send_pending();
        }
        return len;
      } else {
        // Doesn't fit, send current
        send_pending();
      }
    }

    pending_active = true;
    pending_packet.type = AUDIO_PACKET;
    pending_packet.codec = currentCodec;
    pending_packet.volume = system_volume;
    pending_packet.len = 0;

    size_t to_copy = min(len, (size_t)chunk_size);
    memcpy(pending_packet.data, data, to_copy);
    pending_packet.len = to_copy;

    if (pending_packet.len == chunk_size) {
      send_pending();
    }

    return to_copy;
  }
};
QueueOutput queueOutput;

class FastAptxEncoder : public AudioEncoder {
protected:
  struct aptx_context *ctx = nullptr;
  Print *p_print = nullptr;
  uint8_t in_buf[768];  // 256 samples (128 stereo frames) * 3 bytes (24-bit)
  int in_pos = 0;
  uint8_t out_buf[128]; // 128 stereo frames / 4 = 32 aptX codewords * 4 bytes = 128 bytes

public:
  FastAptxEncoder() {}
  ~FastAptxEncoder() { end(); }

  bool begin() override {
    if (ctx) aptx_finish(ctx);
    ctx = aptx_init(0); // 0 = standard aptX (352.8 kbps, 4:1 ratio)
    in_pos = 0;
    return ctx != nullptr;
  }

  void end() override {
    if (ctx) {
      aptx_finish(ctx);
      ctx = nullptr;
    }
  }

  const char *mime() override { return "audio/aptx"; }
  void setAudioInfo(AudioInfo info) override { AudioEncoder::setAudioInfo(info); }
  void setOutput(Print &out_stream) override { p_print = &out_stream; }
  operator bool() override { return ctx != nullptr; }

  size_t write(const uint8_t *data, size_t len) override {
    if (!ctx || !p_print) return 0;
    const int16_t *samples = (const int16_t *)data;
    size_t num_samples = len / 2;

    for (size_t i = 0; i < num_samples; i++) {
      int16_t s = samples[i];
      in_buf[in_pos++] = 0;
      in_buf[in_pos++] = (uint8_t)(s & 0xFF);
      in_buf[in_pos++] = (uint8_t)((s >> 8) & 0xFF);

      if (in_pos == 768) { // Full 512B PCM block (128 stereo frames) -> single aptx_encode call
        size_t written = 0;
        aptx_encode(ctx, in_buf, 768, out_buf, sizeof(out_buf), &written);
        if (written > 0) {
          p_print->write(out_buf, written);
        }
        in_pos = 0;
      }
    }
    return len;
  }
};

void setup_codec() {
  queueOutput.reset();
  if (audioEncoder) { delete audioEncoder; audioEncoder = nullptr; }
  if (encodedOutput) { delete encodedOutput; encodedOutput = nullptr; }

  AudioInfo info(SAMPLE_RATE, 2, 16);

  if (currentCodec == CODEC_APTX) {
    FastAptxEncoder *aptx = new FastAptxEncoder();
    aptx->setAudioInfo(info);
    aptx->begin();
    encodedOutput = new EncodedAudioOutput(&queueOutput, aptx);
    encodedOutput->setAudioInfo(info);
    encodedOutput->begin();
    audioEncoder = aptx;
    Serial.println("Codec: aptX (352.8 kbps) initialized.");
  } else {
    SBCEncoder *sbc = new SBCEncoder(SBC_SUBBANDS, SBC_BLOCKS, sbc_bitpool, SBC_ALLOCATION);
    sbc->setAudioInfo(info);
    sbc->begin();
    encodedOutput = new EncodedAudioOutput(&queueOutput, sbc);
    encodedOutput->setAudioInfo(info);
    encodedOutput->begin();
    audioEncoder = sbc;
    Serial.printf("Codec: SBC-XQ (Bitpool %d) initialized.\n", sbc_bitpool);
  }
}

// =================================================================================
// 5. AUDIO PROCESSING TASKS (CORE 1)
// =================================================================================

TaskHandle_t encoderTaskHandle = NULL;

void i2s_reader_task(void *pv) {
  // v5.2: Read 512-byte (2.9ms) chunks matching PCM_BUFFER_SIZE and 128-frame DMA descriptors
  // so sbc_encoder_task encodes 1 frame smoothly every 2.9ms instead of bursting 4 frames every 11.6ms!
  uint8_t temp[PCM_BUFFER_SIZE];
  while (true) {
    size_t br = 0;
    if (i2s_read(I2S_NUM, temp, sizeof(temp), &br, pdMS_TO_TICKS(100)) ==
            ESP_OK &&
        br > 0) {
      if (isSwitching) {
        continue; // Do not buffer audio while switching modes/codecs
      }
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
      if (encoderTaskHandle != NULL) {
        xTaskNotifyGive(encoderTaskHandle);
      }
    }
  }
}

void broadcastSystemHeartbeat() {
  SlaveConfigPacket p = {
      ROLE_SYSTEM_HEARTBEAT, 0, (uint8_t)currentMode,
      isSwitching ? (uint8_t)1 : (uint8_t)0, currentCodec,
      (uint8_t)wifiOpMode, sbc_bitpool};
  WiFiUDP udp;
  udp.beginPacket(multicast_ip, config_port);
  udp.write((uint8_t *)&p, sizeof(p));
  udp.endPacket();
  // v5.2: Also send subnet broadcast so slaves in STA mode immediately discover Master IP
  udp.beginPacket(IPAddress(255, 255, 255, 255), config_port);
  udp.write((uint8_t *)&p, sizeof(p));
  udp.endPacket();
}

void sbc_encoder_task(void *pv) {
  setup_codec();
  uint8_t proc[PCM_BUFFER_SIZE];

  while (true) {
    if (codecReloadRequested && !isSwitching) {
      codecReloadRequested = false;
      setup_codec();
    }

    // v5.1: Track SoftAP station associations. Pause audio streaming when:
    // 1) System is switching protocol/codec/profile (isSwitching == true)
    // 2) In AP mode with 0 connected stations (keeps SoftAP radio 100% free for WPA2 handshake)
    // 3) Within 1200ms after a new station associates to SoftAP (lets DHCP + Announce/TCP connect finish cleanly)
    // 4) In TCP mode when 0 TCP clients are connected
    bool isApMode = (WiFi.getMode() & WIFI_AP) != 0;
    uint8_t staCount = isApMode ? WiFi.softAPgetStationNum() : 1;
    if (isApMode) {
      if (staCount > prevApStationCount) {
        lastStationAssocTime = millis();
        Serial.printf("AP: Station associated (total=%d), pausing audio briefly for handshake...\n", staCount);
      }
      prevApStationCount = staCount;
    }

    static bool prevPauseAudio = false;
    bool pauseAudio = isSwitching ||
                      (isApMode && staCount == 0) ||
                      (isApMode && lastStationAssocTime > 0 && (millis() - lastStationAssocTime < 1200)) ||
                      (currentMode == MODE_TCP && !hasConnectedTcpClient());

    if (pauseAudio) {
      xSemaphoreTake(psram_buffer_lock, portMAX_DELAY);
      i2s_input_buffer.read_ptr = 0;
      i2s_input_buffer.write_ptr = 0;
      i2s_input_buffer.filled = 0;
      xSemaphoreGive(psram_buffer_lock);
      queueOutput.reset();
      if (sbc_packet_queue != NULL && (isSwitching || !prevPauseAudio)) {
        xQueueReset(sbc_packet_queue);
      }
      prevPauseAudio = true;
    } else {
      prevPauseAudio = false;
      bool hasMore = false;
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
          hasMore = (i2s_input_buffer.filled >= PCM_BUFFER_SIZE);
        }
        xSemaphoreGive(psram_buffer_lock);

        if (!worked) break;

        int16_t *samples = (int16_t *)proc;
        int numSamples = PCM_BUFFER_SIZE / 2;

        applyEQ(samples, numSamples);
        applySoftKneeLimiter(samples, numSamples);

        if (encodedOutput != nullptr) {
          encodedOutput->write(proc, PCM_BUFFER_SIZE);
        }

        if (!hasMore) break;
      }
    }

    // Wait for notification from i2s_reader_task (or wake up after 2ms max)
    ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(2));

    if (!isSwitching && (millis() - lastSync > (SYNC_PERIOD_SECONDS * 1000))) {
      NetworkPacket sp = {SYNC_PULSE, currentCodec, system_volume, (uint32_t)micros(), 0, 0, {0}};
      xQueueSend(sbc_packet_queue, &sp, 0);
      lastSync = millis();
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
      if (isSwitching) continue;

      if (pkt.type == SYNC_PULSE) {
        pkt.timestamp = micros();
      }

      // 1. Primary multicast transmission
      udp.beginPacket(multicast_ip, stream_port);
      udp.write((uint8_t *)&pkt, headerSize + pkt.len);
      udp.endPacket();

      // 2. v5.2: Optional FEC redundancy for audio (configurable via WebServer/Serial) + SYNC_PULSE
      if ((udp_fec_enabled && pkt.type == AUDIO_PACKET) || pkt.type == SYNC_PULSE) {
        vTaskDelay(pdMS_TO_TICKS(1));
        if (pkt.type == SYNC_PULSE) {
          pkt.timestamp = micros();
        }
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
      cli.setTimeout(25); // v5.2: Fast 25ms timeout so one slow slave never stalls another slave
      xSemaphoreTake(clientsLock, portMAX_DELAY);
      for (int i = 0; i < MAX_TCP_CLIENTS; i++) {
        if (!audioClients[i] || !audioClients[i]->connected()) {
          if (audioClients[i]) {
            audioClients[i]->stop();
            delete audioClients[i];
          }
          audioClients[i] = new WiFiClient(cli);
          client_failures[i] = 0;
          lastStationAssocTime = 0; // Handshake complete, allow audio immediately
          lastSync = 0;             // Force immediate SYNC_PULSE for the new client
          Serial.printf("TCP: Client connected on slot %d\n", i);
          break;
        }
      }
      xSemaphoreGive(clientsLock);
    }
    vTaskDelay(pdMS_TO_TICKS(50));
  }
}

void tcp_broadcast_task(void *pv) {
  NetworkPacket pkt;
  const size_t headerSize = offsetof(NetworkPacket, data);
  while (true) {
    if (xQueueReceive(sbc_packet_queue, &pkt, portMAX_DELAY) == pdPASS) {
      if (isSwitching) continue;
      xSemaphoreTake(clientsLock, portMAX_DELAY);
      size_t packetSize = headerSize + pkt.len;
      for (int i = 0; i < MAX_TCP_CLIENTS; i++) {
        if (audioClients[i] && audioClients[i]->connected()) {
          // v5.2: Stamp exact microsecond per client on SYNC_PULSE so Slave 2 doesn't inherit Slave 1's TX delay
          if (pkt.type == SYNC_PULSE) {
            pkt.timestamp = micros();
          }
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
  preferences.putUChar("bitpool", sbc_bitpool);
  preferences.putBool("fec", udp_fec_enabled);
  preferences.end();
}

void loadConfig() {
  preferences.begin("slaves_v3", true);
  configured_slave_count = preferences.getInt("count", 0);
  if (configured_slave_count < 0 || configured_slave_count > MAX_SLAVES)
    configured_slave_count = 0;
  currentMode = (StreamMode)preferences.getUChar("mode", (uint8_t)MODE_TCP);
  playout_delay_udp = preferences.getUShort("delay_udp", 30);
  playout_delay_tcp = preferences.getUShort("delay_tcp", 500); // v5.1: Default 500ms for Modo Música
  system_volume = preferences.getUChar("volume", 80);
  tcp_drop_threshold =
      preferences.getUChar("drop_thresh", DEFAULT_DROP_THRESHOLD);
  currentCodec = (AudioCodecType)preferences.getUChar("codec", (uint8_t)CODEC_APTX); // v5.1: Default aptX
  sbc_bitpool = preferences.getUChar("bitpool", DEFAULT_SBC_BITPOOL);
  if (sbc_bitpool < 24 || sbc_bitpool > 64)
    sbc_bitpool = DEFAULT_SBC_BITPOOL;
  udp_fec_enabled = preferences.getBool("fec", false);
  if (configured_slave_count > 0) {
    preferences.getBytes("config", configured_slaves,
                         sizeof(configured_slaves));
    // v4.4: Clear runtime timestamps so slaves start as offline after Master reboot
    for (int i = 0; i < configured_slave_count; i++) {
      configured_slaves[i].last_seen = 0;
      configured_slaves[i].last_config_sent_time = 0;
    }
  }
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
  // v5.1: Default WiFi mode is STA (Modo Música); setupWiFi() safely falls back to AP if home_ssid is empty
  wifiOpMode =
      (WiFiOpMode)preferences.getUChar("wifi_mode", (uint8_t)WIFI_OP_STA);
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
        (uint8_t)currentMode, isSwitching ? (uint8_t)1 : (uint8_t)0,
        currentCodec, (uint8_t)wifiOpMode, sbc_bitpool};
    WiFiUDP udp;
    if (configured_slaves[idx].ip_addr != 0) {
      udp.beginPacket(IPAddress(configured_slaves[idx].ip_addr), config_port);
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

// v4.4: Remote reboot of slaves ONLY (the master keeps running).
// idx = -1 -> all slaves; otherwise only configured_slaves[idx].
// Returns the number of slaves targeted.
int sendRebootToSlaves(int idx) {
  SlaveRebootPacket pkt;
  memset(&pkt, 0, sizeof(pkt));
  pkt.packet_type = CFG_SLAVE_REBOOT;
  pkt.magic = SLAVE_REBOOT_MAGIC;

  uint32_t ips[MAX_SLAVES];
  int n = 0, targets = 0;
  xSemaphoreTake(slaveLock, portMAX_DELAY);
  if (idx < 0) {
    memset(pkt.target_mac, 0xFF, 6);
    targets = configured_slave_count;
  } else if (idx < configured_slave_count) {
    memcpy(pkt.target_mac, configured_slaves[idx].mac, 6);
    targets = 1;
  }
  for (int i = 0; i < configured_slave_count; i++) {
    if (idx >= 0 && i != idx)
      continue;
    if (configured_slaves[i].ip_addr != 0)
      ips[n++] = configured_slaves[i].ip_addr;
  }
  xSemaphoreGive(slaveLock);
  if (targets == 0)
    return 0;

  // Multicast + unicast, repeated 3x (UDP has no delivery guarantee).
  WiFiUDP udp;
  for (int rep = 0; rep < 3; rep++) {
    udp.beginPacket(multicast_ip, config_port);
    udp.write((uint8_t *)&pkt, sizeof(pkt));
    udp.endPacket();
    for (int i = 0; i < n; i++) {
      udp.beginPacket(IPAddress(ips[i]), config_port);
      udp.write((uint8_t *)&pkt, sizeof(pkt));
      udp.endPacket();
    }
    delay(30);
  }
  Serial.printf("Reboot command sent to %d slave(s).\n", targets);
  return targets;
}

bool setupWiFi() {
  if (wifiOpMode == WIFI_OP_STA && strlen(home_ssid) > 0) {
    Serial.printf("Connecting to Home WiFi (STA persistent mode): %s\n", home_ssid);
    WiFi.mode(WIFI_STA);
    WiFi.setAutoReconnect(true);
    WiFi.persistent(false);
    WiFi.begin(home_ssid, home_password);

    int attempts = 0;
    while (WiFi.status() != WL_CONNECTED) {
      delay(500);
      Serial.print(".");
      attempts++;

      // Allow Serial commands while waiting for router (e.g., after power outage)
      if (Serial.available()) {
        String s = Serial.readStringUntil('\n');
        s.trim();
        if (s.length())
          parseCommand(s);
      }

      // Allow holding BOOT button (3s) to force switch back to AP mode if router is permanently gone
      if (digitalRead(BUTTON_PIN) == LOW) {
        unsigned long pressStart = millis();
        while (digitalRead(BUTTON_PIN) == LOW) {
          if (millis() - pressStart > 3000) {
            Serial.println("\nButton held 3s! Switching to AP mode...");
            wifiOpMode = WIFI_OP_AP;
            saveWiFiConfig();
            delay(500);
            ESP.restart();
          }
          delay(20);
        }
      }

      // Re-trigger WiFi.begin every 15 seconds if router is still booting up
      if (attempts % 30 == 0) {
        Serial.printf("\nStill waiting for Home WiFi '%s' (hold BOOT 3s or send 'set_wifi_mode,ap' to switch to AP)...\n", home_ssid);
        WiFi.disconnect();
        delay(100);
        WiFi.begin(home_ssid, home_password);
      }
    }

    Serial.printf("\nConnected! IP: %s\n", WiFi.localIP().toString().c_str());
    esp_wifi_set_ps(WIFI_PS_NONE);
    return true;
  }

  // If wifiOpMode was STA but home_ssid is empty, ensure wifiOpMode is consistent with AP
  if (wifiOpMode == WIFI_OP_STA) {
    wifiFallbackActive = true;
    wifiOpMode = WIFI_OP_AP;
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
// 8. PROFILES & SERIAL INTERFACE
// =================================================================================

void applyProfile(bool musicMode) {
  isSwitching = true;
  switchingStartTime = millis();
  ackMask = 0;

  if (musicMode) {
    currentMode = MODE_TCP;
    currentCodec = CODEC_APTX;
    playout_delay_tcp = 500;
    if (strlen(home_ssid) > 0) {
      wifiOpMode = WIFI_OP_STA;
      wifiFallbackActive = false;
    } else {
      wifiOpMode = WIFI_OP_AP;
      wifiFallbackActive = true;
    }
    Serial.printf("\n>>> Activating MODO MUSICA (TCP | aptX | %s | 500ms) <<<\n",
                  wifiOpMode == WIFI_OP_STA ? "STA" : "AP-Fallback");
  } else {
    currentMode = MODE_UDP;
    currentCodec = CODEC_SBC;
    sbc_bitpool = DEFAULT_SBC_BITPOOL; // 42 (~264 kbps)
    playout_delay_udp = 30;
    wifiOpMode = WIFI_OP_AP;
    wifiFallbackActive = false;
    Serial.printf("\n>>> Activating MODO VIDEO (UDP | SBC-XQ Bitpool %d | AP | 30ms) <<<\n",
                  sbc_bitpool);
  }

  saveConfig();
  saveWiFiConfig();
  pendingWiFiCredsBroadcast = true;
  broadcastWiFiCreds();
  broadcastSystemHeartbeat();
}

void parseCommand(String input) {
  int comma = input.indexOf(',');
  String cmd = (comma == -1) ? input : input.substring(0, comma);
  String args = (comma == -1) ? "" : input.substring(comma + 1);
  cmd.trim();
  args.trim();

  if (cmd.equalsIgnoreCase("list") || cmd.equalsIgnoreCase("status")) {
    Serial.println("\n--- System Status (v5.2) ---");
    bool realAp = (WiFi.getMode() & WIFI_AP) != 0;
    bool isMusic = (currentMode == MODE_TCP && currentCodec == CODEC_APTX);
    bool isVideo = (currentMode == MODE_UDP && currentCodec == CODEC_SBC && realAp);
    Serial.printf("Profile: %s\n", isMusic ? "MODO MUSICA" : (isVideo ? "MODO VIDEO" : "CUSTOM"));
    Serial.printf("Protocol: %s (FEC: %s) | Codec: %s (SBC Bitpool: %d) | WiFi Mode: %s\n",
                  currentMode == MODE_TCP ? "TCP" : "UDP",
                  udp_fec_enabled ? "ON" : "OFF",
                  currentCodec == CODEC_APTX ? "aptX" : "SBC-XQ",
                  sbc_bitpool,
                  realAp ? "AP" : "STA");
    Serial.printf("AP SSID: %s | Home SSID: %s\n", ap_ssid, home_ssid);
    if (!realAp)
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
  } else if (cmd.equalsIgnoreCase("set_profile")) {
    if (args.equalsIgnoreCase("music") || args.equalsIgnoreCase("musica")) {
      applyProfile(true);
    } else if (args.equalsIgnoreCase("video")) {
      applyProfile(false);
    } else {
      Serial.println("Usage: set_profile,<music|video>");
    }
  } else if (cmd.equalsIgnoreCase("set_bitpool")) {
    int bp = args.toInt();
    if (bp < 24 || bp > 64) {
      Serial.println("Invalid bitpool (use 24-64, e.g. 32, 42, 53, 64).");
      return;
    }
    sbc_bitpool = (uint8_t)bp;
    saveConfig();
    if (currentCodec == CODEC_SBC) {
      codecReloadRequested = true;
    }
    broadcastSystemHeartbeat();
    Serial.printf("SBC-XQ Bitpool set to %d\n", sbc_bitpool);
  } else if (cmd.equalsIgnoreCase("set_fec")) {
    udp_fec_enabled = args.equalsIgnoreCase("on") || args.equalsIgnoreCase("1") || args.equalsIgnoreCase("true");
    saveConfig();
    Serial.printf("UDP FEC Redundancy: %s\n", udp_fec_enabled ? "ON" : "OFF");
  } else if (cmd.equalsIgnoreCase("set_mode")) {
    StreamMode m = args.equalsIgnoreCase("udp") ? MODE_UDP : MODE_TCP;
    if (m == currentMode)
      Serial.println("Already in that mode.");
    else {
      isSwitching = true;
      switchingStartTime = millis();
      ackMask = 0;
      currentMode = m;
      saveConfig();
      broadcastSystemHeartbeat();
      Serial.println("Switching protocol...");
    }
  } else if (cmd.equalsIgnoreCase("set_codec")) {
    AudioCodecType c = args.equalsIgnoreCase("aptx") ? CODEC_APTX : CODEC_SBC;
    if (c == currentCodec)
      Serial.println("Already using that codec.");
    else {
      isSwitching = true;
      switchingStartTime = millis();
      ackMask = 0;
      currentCodec = c;
      saveConfig();
      broadcastSystemHeartbeat();
      Serial.printf("Switching codec to %s...\n", c == CODEC_APTX ? "aptX" : "SBC-XQ");
    }
  } else if (cmd.equalsIgnoreCase("set_wifi_mode")) {
    WiFiOpMode m = args.equalsIgnoreCase("sta") ? WIFI_OP_STA : WIFI_OP_AP;
    if (m == WIFI_OP_STA && strlen(home_ssid) == 0) {
      Serial.println("ERROR: No home WiFi configured!");
      return;
    }
    isSwitching = true;
    switchingStartTime = millis();
    ackMask = 0;
    wifiOpMode = m;
    wifiFallbackActive = false;
    saveWiFiConfig();
    pendingWiFiCredsBroadcast = true;
    broadcastWiFiCreds();
    broadcastSystemHeartbeat();
    Serial.printf("Switching WiFi mode to %s...\n", m == WIFI_OP_AP ? "AP" : "STA");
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
    if (ssid.length() == 0 || ssid.length() > 31) {
      Serial.println("Invalid SSID (1-31 chars).");
      return;
    }
    strncpy(home_ssid, ssid.c_str(), 31);
    home_ssid[31] = 0;
    if (pass.length() > 0) {
      strncpy(home_password, pass.c_str(), 31);
      home_password[31] = 0;
    }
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
    ssid.trim();
    pass.trim();
    if (ssid.length() == 0 || ssid.length() > 31) {
      Serial.println("Invalid AP SSID (1-31 chars).");
      return;
    }
    if (pass.length() > 0 && (pass.length() < 8 || pass.length() > 31)) {
      Serial.println("Invalid AP password (must be 8-31 chars, or empty to keep current).");
      return;
    }
    strncpy(ap_ssid, ssid.c_str(), 31);
    ap_ssid[31] = 0;
    if (pass.length() >= 8) {
      strncpy(ap_password, pass.c_str(), 31);
      ap_password[31] = 0;
    }
    saveWiFiConfig();
    broadcastWiFiCreds();
    pendingWiFiCredsBroadcast = true;
    Serial.printf("AP WiFi set and broadcasted: %s\n", ap_ssid);
  } else if (cmd.equalsIgnoreCase("set_role")) {
    int c2 = args.indexOf(',');
    if (c2 == -1) {
      Serial.println("Usage: set_role,<id>,<left|right|stereo|unassigned>");
      return;
    }
    String id = args.substring(0, c2);
    String r_s = args.substring(c2 + 1);
    int idx = findSlave(id);
    if (idx == -1 && id.toInt() > 0)
      idx = id.toInt() - 1;
    if (idx >= 0 && idx < configured_slave_count) {
      SlaveRole r = ROLE_UNASSIGNED;
      bool valid = true;
      if (r_s.equalsIgnoreCase("left"))
        r = ROLE_LEFT;
      else if (r_s.equalsIgnoreCase("right"))
        r = ROLE_RIGHT;
      else if (r_s.equalsIgnoreCase("stereo"))
        r = ROLE_STEREO;
      else if (!r_s.equalsIgnoreCase("unassigned"))
        valid = false;
      if (valid) {
        configured_slaves[idx].role = r;
        saveConfig();
        sendConfigToSlave(idx, true);
        Serial.println("Role set.");
      }
    } else
      Serial.println("Slave not found.");
  } else if (cmd.equalsIgnoreCase("set_name")) {
    // v4.4: Was missing - web bulk_update already called it.
    int c2 = args.indexOf(',');
    if (c2 == -1) {
      Serial.println("Usage: set_name,<id>,<name>");
      return;
    }
    String id = args.substring(0, c2);
    String nm = args.substring(c2 + 1);
    nm.trim();
    int idx = findSlave(id);
    if (idx == -1 && id.toInt() > 0)
      idx = id.toInt() - 1;
    if (idx >= 0 && idx < configured_slave_count && nm.length() > 0) {
      strncpy(configured_slaves[idx].name, nm.c_str(),
              sizeof(configured_slaves[idx].name) - 1);
      configured_slaves[idx].name[sizeof(configured_slaves[idx].name) - 1] = 0;
      saveConfig();
      Serial.println("Name set.");
    } else
      Serial.println("Slave not found or empty name.");
  } else if (cmd.equalsIgnoreCase("reboot_slaves")) {
    // v4.4: reboot_slaves        -> reboot ALL slaves (master keeps running)
    //       reboot_slaves,<id>   -> reboot one slave (index, name or MAC)
    int idx = -1;
    if (args.length() > 0) {
      idx = findSlave(args);
      if (idx == -1 && args.toInt() > 0)
        idx = args.toInt() - 1;
      if (idx < 0 || idx >= configured_slave_count) {
        Serial.println("Slave not found.");
        return;
      }
    }
    if (sendRebootToSlaves(idx) == 0)
      Serial.println("No slaves registered.");
  } else if (cmd.equalsIgnoreCase("set_delay")) {
    int c2 = args.indexOf(',');
    if (c2 == -1) {
      Serial.println("Usage: set_delay,<id>,<ms>");
      return;
    }
    String id = args.substring(0, c2);
    int d = args.substring(c2 + 1).toInt();
    if (d < 0) d = 0;
    if (d > 5000) d = 5000;
    int idx = findSlave(id);
    if (idx == -1 && id.toInt() > 0)
      idx = id.toInt() - 1;
    if (idx >= 0 && idx < configured_slave_count) {
      configured_slaves[idx].delay_ms = (uint16_t)d;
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
    if (val < 0) val = 0;
    if (val > 5000) val = 5000;
    if (mode.equalsIgnoreCase("udp"))
      playout_delay_udp = (uint16_t)val;
    else if (mode.equalsIgnoreCase("tcp"))
      playout_delay_tcp = (uint16_t)val;
    else {
      Serial.println("Invalid mode (use udp or tcp).");
      return;
    }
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
  Serial.println("\n--- SonicStream v5.2 Help ---");
  Serial.println("status                  - System status");
  Serial.println("set_profile,<music|video> - Switch preset (Modo Musica / Modo Video)");
  Serial.println("set_bitpool,<32|42|53|64> - Set SBC-XQ bitpool on the fly");
  Serial.println("set_fec,<on|off>        - Toggle UDP FEC packet redundancy");
  Serial.println("set_mode,<udp|tcp>      - Switch protocol");
  Serial.println("set_codec,<sbc|aptx>    - Switch audio codec (SBC-XQ or aptX)");
  Serial.println("set_wifi_mode,<ap|sta>  - Switch WiFi mode");
  Serial.println("set_home_wifi,<ssid>,<pass> - Set home WiFi");
  Serial.println("set_ap_wifi,<ssid>,<pass>   - Set AP WiFi");
  Serial.println("broadcast_wifi          - Send creds to slaves");
  Serial.println("set_role,<#>,<role>     - Set slave role");
  Serial.println("set_delay,<#>,<ms>      - Set slave delay");
  Serial.println("set_name,<#>,<name>     - Rename slave");
  Serial.println("reboot_slaves[,<#>]     - Reboot all slaves (or one). Master keeps running");
  Serial.println("set_volume,<0-100>      - Set global volume");
  Serial.println("set_system_delay,<udp|tcp>,<ms> - Set global playout delay");
  Serial.println("set_eq,<band>,<dB>      - Set EQ band gain (band 1-5, dB -12 to 12)");
  Serial.println("eq_on / eq_off          - Enable/disable EQ");
  Serial.println("eq_status               - Show EQ settings");
  Serial.println("save / clear            - NVS Management");
}

// =================================================================================
// 9. WEB SERVER
// =================================================================================

#include "index_html.h"

String jsonEscape(const char *s) {
  String out = "";
  while (*s) {
    char c = *s++;
    if (c == '\"') out += "\\\"";
    else if (c == '\\') out += "\\\\";
    else if (c == '\n') out += "\\n";
    else if (c == '\r') out += "\\r";
    else if (c == '\t') out += "\\t";
    else if ((uint8_t)c >= 0x20) out += c;
  }
  return out;
}

void handleRoot() { server.send_P(200, "text/html; charset=utf-8", index_html); }

void handleSystemInfo() {
  bool realAp = (WiFi.getMode() & WIFI_AP) != 0;
  String ipStr = realAp ? WiFi.softAPIP().toString() : WiFi.localIP().toString();
  String json = "{\"protocol\":\"" +
                String(currentMode == MODE_TCP ? "TCP" : "UDP") + "\",";
  json += "\"codec\":\"" + String(currentCodec == CODEC_APTX ? "APTX" : "SBC") + "\",";
  json += "\"sbc_bitpool\":" + String(sbc_bitpool) + ",";
  json += "\"fec_enabled\":" + String(udp_fec_enabled ? "true" : "false") + ",";
  json += "\"wifi_mode\":\"" + String(realAp ? "AP" : "STA") + "\",";
  json += "\"wifi_fallback\":" + String(wifiFallbackActive ? "true" : "false") + ",";
  json += "\"ip\":\"" + ipStr + "\",";
  json += "\"ap_ssid\":\"" + jsonEscape(ap_ssid) + "\",";
  json += "\"home_ssid\":\"" + jsonEscape(home_ssid) + "\",";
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
    // v4.4: Slave is online ONLY if last_seen > 0 and seen within last 15 seconds
    bool online = (configured_slaves[i].last_seen > 0) &&
                  (now - configured_slaves[i].last_seen < 15000);
    json += "{\"name\":\"" + jsonEscape(configured_slaves[i].name) + "\",";
    json += "\"mac\":\"" + macToString(configured_slaves[i].mac) + "\",";
    json += "\"ip\":\"" + (configured_slaves[i].ip_addr ? IPAddress(configured_slaves[i].ip_addr).toString() : String("")) + "\",";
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
  bool anyUpdated = false;
  xSemaphoreTake(slaveLock, portMAX_DELAY);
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
    int idx = findSlave(mac);
    if (idx >= 0 && idx < configured_slave_count) {
      String nm = get("name");
      nm.trim();
      if (nm.length() > 0) {
        strncpy(configured_slaves[idx].name, nm.c_str(),
                sizeof(configured_slaves[idx].name) - 1);
        configured_slaves[idx].name[sizeof(configured_slaves[idx].name) - 1] = 0;
      }
      String r_s = get("role");
      if (r_s.equalsIgnoreCase("left"))
        configured_slaves[idx].role = ROLE_LEFT;
      else if (r_s.equalsIgnoreCase("right"))
        configured_slaves[idx].role = ROLE_RIGHT;
      else if (r_s.equalsIgnoreCase("stereo"))
        configured_slaves[idx].role = ROLE_STEREO;
      else if (r_s.equalsIgnoreCase("unassigned"))
        configured_slaves[idx].role = ROLE_UNASSIGNED;

      int d = get("delay").toInt();
      if (d < 0) d = 0;
      if (d > 5000) d = 5000;
      configured_slaves[idx].delay_ms = (uint16_t)d;

      sendConfigToSlave(idx, true);
      anyUpdated = true;
    }
    cursor = end + 1;
  }
  xSemaphoreGive(slaveLock);
  // v4.4: Single NVS write for the entire bulk update
  if (anyUpdated) {
    saveConfig();
  }
  server.send(200, "text/plain", "OK");
}

void udp_config_receiver_task(void *pv) {
  WiFiUDP udp;
  bool mcastJoined = false;
  uint8_t buf[256];
  while (true) {
    bool wifiOk = (wifiOpMode == WIFI_OP_AP) || (WiFi.status() == WL_CONNECTED);
    if (!wifiOk) {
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
          sendWiFiCredsToIP(pkt->ip_addr);
        }
        if (found != -1) {
          bool wasOffline = (configured_slaves[found].last_seen == 0) ||
                            (millis() - configured_slaves[found].last_seen > 15000);
          configured_slaves[found].ip_addr = pkt->ip_addr;
          configured_slaves[found].last_seen = millis(); // v4.2: Track liveness
          if (isSwitching && pkt->ack_mode_change) {
            if (!(ackMask & (1 << found))) {
              ackMask |= (1 << found);
              Serial.printf("Switch ACK received from %s\n", configured_slaves[found].name);
            }
          } else if (!isSwitching) {
            // v5.2: Only send config immediately if slave just came online (or every 15s),
            // slashing redundant UDP control traffic by 85%!
            if (wasOffline) {
              sendConfigToSlave(found, true);
              lastSync = 0;
              lastStationAssocTime = 0;
            } else {
              sendConfigToSlave(found, false);
            }
          }
        }
        xSemaphoreGive(slaveLock);
      }
    }

    // v5.2: All control UDP broadcasts run here on Core 0 (never inside sbc_encoder_task on Core 1!)
    unsigned long now = millis();
    if (isSwitching) {
      if (now - lastBcast > 250) {
        xSemaphoreTake(slaveLock, portMAX_DELAY);
        for (int i = 0; i < configured_slave_count; i++)
          sendConfigToSlave(i, true);
        xSemaphoreGive(slaveLock);
        broadcastSystemHeartbeat();
        if (pendingWiFiCredsBroadcast) {
          broadcastWiFiCreds();
        }
        lastBcast = now;
      }

      uint32_t onlineMask = 0;
      xSemaphoreTake(slaveLock, portMAX_DELAY);
      for (int i = 0; i < configured_slave_count; i++) {
        if (configured_slaves[i].last_seen > 0 &&
            (now - configured_slaves[i].last_seen < 15000)) {
          onlineMask |= (1 << i);
        }
      }
      xSemaphoreGive(slaveLock);

      bool allOnlineAcked = (onlineMask > 0) && ((ackMask & onlineMask) == onlineMask);
      bool anyAcked = (ackMask != 0);
      bool noSlavesWaitDone = (onlineMask == 0 && !anyAcked && (now - switchingStartTime > 1200));
      bool timeout = (now - switchingStartTime > 3500);
      bool minWait = (now - switchingStartTime > 250);
      if (((allOnlineAcked || (onlineMask == 0 && anyAcked)) && minWait) ||
          noSlavesWaitDone || timeout) {
        if (timeout && !anyAcked && onlineMask > 0) {
          Serial.println("Protocol/Codec switch timeout (proceeding).");
        } else {
          Serial.println("Protocol/Codec switch sync complete.");
        }
        saveConfig();
        saveWiFiConfig();
        delay(300);
        ESP.restart();
      }
    } else {
      // When in TCP mode with 0 connected clients, broadcast heartbeat every 2.5s so STA slaves immediately learn Master IP
      unsigned long hbInterval = (currentMode == MODE_TCP && !hasConnectedTcpClient()) ? 2500 : 6000;
      if (now - lastHeartbeat > hbInterval) {
        broadcastSystemHeartbeat();
        if (pendingWiFiCredsBroadcast) {
          broadcastWiFiCreds();
          pendingWiFiCredsBroadcast = false;
        }
        lastHeartbeat = now;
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
  delay(500);
  Serial.println("\n--- SonicStream Master v5.2 ---");

  pinMode(BUTTON_PIN, INPUT_PULLUP);

  slaveLock = xSemaphoreCreateMutex();
  clientsLock = xSemaphoreCreateMutex();
  psram_buffer_lock = xSemaphoreCreateMutex();

  loadWiFiConfig();
  loadConfig();
  Serial.printf("Boot: Protocol=%s, Codec=%s (Bitpool=%d), WiFi=%s\n",
                currentMode == MODE_TCP ? "TCP" : "UDP",
                currentCodec == CODEC_APTX ? "aptX" : "SBC-XQ",
                sbc_bitpool,
                wifiOpMode == WIFI_OP_AP ? "AP" : "STA");

  // v5.0: Allocate 16KB in fast internal SRAM (10x faster than PSRAM, zero SPI cache contention)
  i2s_input_buffer.buffer = (uint8_t *)heap_caps_malloc(16 * 1024, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
  if (!i2s_input_buffer.buffer) {
    i2s_input_buffer.buffer = (uint8_t *)ps_malloc(16 * 1024);
  }
  i2s_input_buffer.capacity = 16 * 1024;
  i2s_input_buffer.filled = 0;

  // v4.2: Initialize 5-Band EQ
  initEQ();
  loadEQConfig();

  setupWiFi();

  // v5.2: 12 descriptors x 128 stereo frames (512 bytes = 2.9ms each, ~35ms total RX DMA)
  // Exact 1:1 match with PCM_BUFFER_SIZE (512B) for zero-burst frame-aligned I2S reading
  i2s_config_t i2sc = {(i2s_mode_t)(I2S_MODE_SLAVE | I2S_MODE_RX),
                       SAMPLE_RATE,
                       I2S_BITS_PER_SAMPLE_16BIT,
                       I2S_CHANNEL_FMT_RIGHT_LEFT,
                       I2S_COMM_FORMAT_STAND_I2S,
                       ESP_INTR_FLAG_LEVEL1,
                       12,
                       128,
                       true, // tx_desc_auto_clear: prevent replaying old buffer
                       false,
                       -1};
  i2s_pin_config_t i2sp = {-1, I2S_BCK_PIN, I2S_WS_PIN, -1, I2S_DATA_PIN};
  i2s_driver_install(I2S_NUM, &i2sc, 0, NULL);
  i2s_set_pin(I2S_NUM, &i2sp);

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

  // v5.2 Core Rebalancing:
  // Core 1 = 100% Audio (I2S DMA Reader + EQ/Limiter/Codec Encoder)
  // Core 0 = 100% Network (WiFi MAC + lwIP + UDP/TCP Streaming + Control)
  xTaskCreatePinnedToCore(i2s_reader_task, "Reader", 4096, NULL, 9, NULL, 1);
  xTaskCreatePinnedToCore(sbc_encoder_task, "Encoder", 32768, NULL, 5, &encoderTaskHandle, 1);

  if (currentMode == MODE_UDP)
    xTaskCreatePinnedToCore(udp_sender_task, "UDPSend", 4096, NULL, 8, NULL, 0);
  else {
    xTaskCreatePinnedToCore(tcp_acceptor_task, "Accept", 4096, NULL, 6, NULL,
                            0);
    xTaskCreatePinnedToCore(tcp_broadcast_task, "TCPBcast", 4096, NULL, 8, NULL,
                            0);
  }
  xTaskCreatePinnedToCore(udp_config_receiver_task, "CfgRx", 4096, NULL, 6, NULL, 0);

  server.on("/", handleRoot);
  server.on("/api/system/info", HTTP_GET, handleSystemInfo);
  server.on("/api/system/profile", HTTP_POST, []() {
    if (server.hasArg("val")) {
      String v = server.arg("val");
      server.send(200, "text/plain", "OK");
      delay(100);
      parseCommand("set_profile," + v);
    } else
      server.send(400);
  });
  server.on("/api/system/bitpool", HTTP_POST, []() {
    if (server.hasArg("val")) {
      parseCommand("set_bitpool," + server.arg("val"));
      server.send(200, "text/plain", "OK");
    } else
      server.send(400);
  });
  server.on("/api/system/fec", HTTP_POST, []() {
    if (server.hasArg("val")) {
      parseCommand("set_fec," + server.arg("val"));
      server.send(200, "text/plain", "OK");
    } else
      server.send(400);
  });
  server.on("/api/system/drop_threshold", HTTP_POST, []() {
    if (server.hasArg("val")) {
      parseCommand("set_drop_threshold," + server.arg("val"));
      server.send(200);
    } else
      server.send(400);
  });
  server.on("/api/system/mode", HTTP_POST, []() {
    if (server.hasArg("val")) {
      String v = server.arg("val");
      server.send(200, "text/plain", "OK");
      delay(80);
      parseCommand("set_mode," + v);
    } else
      server.send(400);
  });
  server.on("/api/system/codec", HTTP_POST, []() {
    if (server.hasArg("val")) {
      String v = server.arg("val");
      server.send(200, "text/plain", "OK");
      delay(80);
      parseCommand("set_codec," + v);
    } else
      server.send(400);
  });
  server.on("/api/wifi/mode", HTTP_POST, []() {
    if (server.hasArg("val")) {
      WiFiOpMode m = server.arg("val").equalsIgnoreCase("sta") ? WIFI_OP_STA : WIFI_OP_AP;
      if (m == WIFI_OP_STA && strlen(home_ssid) == 0) {
        server.send(400, "text/plain", "No home WiFi configured");
        return;
      }
      // v4.4: Send HTTP response FIRST so the browser gets confirmation before reboot!
      server.send(200, "text/plain", "OK");
      delay(100);
      parseCommand("set_wifi_mode," + server.arg("val"));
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
        String newSsid = b.substring(s1, e1);
        String newPass = b.substring(s2, e2);
        newSsid.trim();
        if (newSsid.length() == 0 || newSsid.length() > 31) {
          server.send(400, "text/plain", "Invalid SSID");
          return;
        }
        // v4.4: Empty password means "keep existing password" (never leave AP open!).
        // If provided, must be 8-31 chars.
        if (newPass.length() > 0 && (newPass.length() < 8 || newPass.length() > 31)) {
          server.send(400, "text/plain", "Password must be 8-31 chars");
          return;
        }
        strncpy(ap_ssid, newSsid.c_str(), 31);
        ap_ssid[31] = 0;
        if (newPass.length() >= 8) {
          strncpy(ap_password, newPass.c_str(), 31);
          ap_password[31] = 0;
        }
        saveWiFiConfig();
        // v4.4: Notify slaves immediately when AP credentials change
        broadcastWiFiCreds();
        pendingWiFiCredsBroadcast = true;
      }
      server.send(200, "text/plain", "OK");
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
        String newSsid = b.substring(s1, e1);
        String newPass = b.substring(s2, e2);
        newSsid.trim();
        if (newSsid.length() == 0 || newSsid.length() > 31) {
          server.send(400, "text/plain", "Invalid SSID");
          return;
        }
        strncpy(home_ssid, newSsid.c_str(), 31);
        home_ssid[31] = 0;
        if (newPass.length() > 0) {
          strncpy(home_password, newPass.c_str(), 31);
          home_password[31] = 0;
        }
        saveWiFiConfig();
        broadcastWiFiCreds();
        pendingWiFiCredsBroadcast = true;
      }
      server.send(200, "text/plain", "OK");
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
  // v4.4: Reboot slaves only. Optional ?mac=XX:XX:XX:XX:XX:XX for a single one.
  server.on("/api/slaves/reboot", HTTP_POST, []() {
    int idx = -1;
    if (server.hasArg("mac") && server.arg("mac").length() > 0) {
      idx = findSlave(server.arg("mac"));
      if (idx < 0) {
        server.send(404, "application/json", "{\"ok\":false,\"error\":\"slave not found\"}");
        return;
      }
    }
    int n = sendRebootToSlaves(idx);
    server.send(200, "application/json", "{\"ok\":true,\"targets\":" + String(n) + "}");
  });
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
  static unsigned long lastWifiRetry = 0;

  // v4.4: Runtime STA WiFi watchdog (Option B: persistent Home WiFi reconnect)
  if (wifiOpMode == WIFI_OP_STA && WiFi.status() != WL_CONNECTED) {
    if (millis() - lastWifiRetry > 10000) {
      lastWifiRetry = millis();
      Serial.printf("WiFi STA disconnected. Reconnecting to '%s'...\n", home_ssid);
      WiFi.disconnect();
      WiFi.begin(home_ssid, home_password);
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
        Serial.println("\n--- Button held 3s -> Emergency Reset WiFi Mode to AP ---");
        wifiOpMode = WIFI_OP_AP;
        saveWiFiConfig();
        while (digitalRead(BUTTON_PIN) == LOW)
          delay(10);
        delay(500);
        ESP.restart();
      } else {
        // v5.1: Short press toggles between Modo Música and Modo Video
        bool isCurrentlyVideo = (currentMode == MODE_UDP && currentCodec == CODEC_SBC);
        applyProfile(isCurrentlyVideo);
      }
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
