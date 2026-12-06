/**
 * =================================================================================
 * BT.ino - Bluetooth Audio Receiver - Sonic Mode 2.0 (Optimized)
 * =================================================================================
 *
 * This module receives Bluetooth A2DP audio and outputs it via I2S to the
 * Master WROVER module for WiFi distribution.
 *
 * v2.0 OPTIMIZED: Uses the same integrated I2SStream pattern as slavestereo
 * for better Bluetooth reception quality and audio stability.
 *
 * Hardware: ESP32 WROOM or similar (standard ESP32)
 * Connection: I2S output -> Master WROVER I2S input
 *
 * Features:
 * 1. Bluetooth A2DP Sink with optimized AudioTools integration
 * 2. Maximum Bluetooth TX power for range
 * 3. Optimized I2S buffering via AudioTools library
 * 4. Status LEDs and connection callbacks
 */

#include "AudioTools.h"
#include "BluetoothA2DPSink.h"
#include "esp_bt.h"

// =================================================================================
// =================== CONFIGURATION
// =================================================================================

// --- Bluetooth Device Name ---
#define BT_DEVICE_NAME "SonicStream v5.2"

// --- I2S Output to Master WROVER ---
#define I2S_BCK_PIN 25  // Bit Clock
#define I2S_WS_PIN 26   // Word Select (LRCK)
#define I2S_DATA_PIN 27 // Data Out

// --- Audio Settings ---
#define SAMPLE_RATE 44100
#define BITS_PER_SAMPLE 16

// --- Bluetooth Power (ESP_PWR_LVL_P9 = +9dBm = maximum) ---
#define BT_TX_POWER ESP_PWR_LVL_P9

// --- Optional Status LED ---
#define LED_PIN 2    // Built-in LED on most ESP32 boards
#define USE_LED true // Set to false to disable LED

// =================================================================================
// =================== GLOBALS
// =================================================================================

// Using the SAME pattern as slavestereo for optimal performance:
// I2SStream handles buffering internally with optimized DMA settings
I2SStream i2s_stream;

// BluetoothA2DPSink constructor with integrated I2SStream
// This is the KEY difference - the library handles audio routing optimally
BluetoothA2DPSink a2dp_sink(i2s_stream);

volatile bool bt_connected = false;
volatile bool audio_playing = false;

// =================================================================================
// =================== CALLBACKS
// =================================================================================

// Called when Bluetooth connection state changes
void connection_state_changed(esp_a2d_connection_state_t state, void *ptr) {
  switch (state) {
  case ESP_A2D_CONNECTION_STATE_CONNECTED:
    Serial.println("Bluetooth connected!");
    bt_connected = true;
    if (USE_LED)
      digitalWrite(LED_PIN, HIGH);
    break;

  case ESP_A2D_CONNECTION_STATE_DISCONNECTED:
    Serial.println("Bluetooth disconnected.");
    bt_connected = false;
    audio_playing = false;
    if (USE_LED)
      digitalWrite(LED_PIN, LOW);
    break;

  case ESP_A2D_CONNECTION_STATE_CONNECTING:
    Serial.println("Bluetooth connecting...");
    break;

  case ESP_A2D_CONNECTION_STATE_DISCONNECTING:
    Serial.println("Bluetooth disconnecting...");
    break;
  }
}

// Called when audio playback state changes
void audio_state_changed(esp_a2d_audio_state_t state, void *ptr) {
  switch (state) {
  case ESP_A2D_AUDIO_STATE_STARTED:
    Serial.println("Audio playback started");
    audio_playing = true;
    break;

  default: // ESP_A2D_AUDIO_STATE_STOPPED and ESP_A2D_AUDIO_STATE_REMOTE_SUSPEND
    Serial.println("Audio playback stopped/suspended");
    audio_playing = false;
    break;
  }
}

// =================================================================================
// =================== SETUP & LOOP
// =================================================================================

void setup() {
  Serial.begin(115200);
  delay(1000);
  Serial.println(
      "\n=== Bluetooth Audio Receiver - Sonic Mode 2.0 (Optimized) ===\n");

  // Initialize LED if enabled
  if (USE_LED) {
    pinMode(LED_PIN, OUTPUT);
    digitalWrite(LED_PIN, LOW);
  }

  // Configure I2S using AudioTools (same pattern as slavestereo)
  // This provides optimized DMA buffering automatically
  Serial.println("Configuring I2S via AudioTools...");
  auto cfg = i2s_stream.defaultConfig(TX_MODE);
  cfg.pin_bck = I2S_BCK_PIN;
  cfg.pin_ws = I2S_WS_PIN;
  cfg.pin_data = I2S_DATA_PIN;
  cfg.sample_rate = SAMPLE_RATE;
  cfg.bits_per_sample = BITS_PER_SAMPLE;
  cfg.channels = 2;
  cfg.channel_format = I2SChannelSelect::Stereo;
  // v5.2: ~40ms DMA cushion (14 * 512 bytes = 7168 bytes = 40.6ms at 44.1kHz stereo 16-bit)
  // Absorbs smartphone CPU/WiFi-BT TDD scheduling jitter while keeping latency low for Video Mode.
  cfg.buffer_count = 14;
  cfg.buffer_size = 512;
  cfg.auto_clear = true; // Output clean silence on pause/underrun instead of repeating last buffer
  i2s_stream.begin(cfg);

  Serial.println("I2S initialized successfully");
  Serial.printf("  BCK: GPIO%d, WS: GPIO%d, DATA: GPIO%d\n", I2S_BCK_PIN,
                I2S_WS_PIN, I2S_DATA_PIN);

  // Configure Bluetooth callbacks
  Serial.println("Configuring Bluetooth...");
  a2dp_sink.set_on_connection_state_changed(connection_state_changed);
  a2dp_sink.set_on_audio_state_changed(audio_state_changed);

  // Start Bluetooth A2DP Sink
  // Note: When using BluetoothA2DPSink(i2s_stream) constructor,
  // the library handles audio routing internally - no callback needed!
  a2dp_sink.start(BT_DEVICE_NAME);

  // Set Bluetooth TX power to maximum AFTER starting
  delay(100); // Small delay to ensure BT stack is initialized
  esp_bredr_tx_power_set(BT_TX_POWER, BT_TX_POWER);

  // Verify power settings
  esp_power_level_t min_pwr, max_pwr;
  esp_bredr_tx_power_get(&min_pwr, &max_pwr);
  Serial.printf("Bluetooth TX Power: min=%d, max=%d (9 = +9dBm max)\n", min_pwr,
                max_pwr);

  Serial.println("\n--- Bluetooth Ready ---");
  Serial.printf("Device name: %s\n", BT_DEVICE_NAME);
  Serial.println("Using OPTIMIZED integrated I2SStream (same as slavestereo)");
  Serial.println("Waiting for connection...");
  Serial.println("\nI2S Output -> Connect to Master WROVER:");
  Serial.printf("  BCK -> GPIO25, WS -> GPIO26, DATA -> GPIO27\n");
}

void loop() {
  // Status printing every 10 seconds
  static unsigned long lastPrint = 0;
  if (millis() - lastPrint > 10000) {
    lastPrint = millis();

    if (bt_connected) {
      if (audio_playing) {
        Serial.println("Status: Connected, Audio Playing [Optimized Mode]");
      } else {
        Serial.println("Status: Connected, Audio Paused");
      }
    } else {
      Serial.println("Status: Waiting for Bluetooth connection...");
    }
  }

  // LED blink when waiting for connection
  if (USE_LED && !bt_connected) {
    static unsigned long lastBlink = 0;
    if (millis() - lastBlink > 500) {
      lastBlink = millis();
      digitalWrite(LED_PIN, !digitalRead(LED_PIN));
    }
  }

  delay(100);
}
