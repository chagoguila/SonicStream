# 🎵 SonicStream v4.4 - Multi-Room Wireless Audio Streaming System

**SonicStream** is an open-source, ultra-low-latency, multi-room wireless audio streaming system built for **ESP32** microcontrollers. It features dual network transport modes (**UDP Multicast** and **TCP**), automatic Wi-Fi provisioning, sub-millisecond clock synchronization across all speakers, an integrated 5-band parametric EQ, DSP soft-knee limiting, remote slave reboot commands, and a modern responsive dark-mode Web Dashboard (PC & Mobile).

---

## 🌟 Key Features

* **Dual Network Protocol**:
  * **UDP Multicast**: Ultra-low latency (<30ms playout delay) with hardware twin-packet time redundancy.
  * **TCP Streaming**: High reliability across congested home Wi-Fi networks with dynamic slow-client pruning.
* **Dual Wi-Fi Operations**:
  * **AP Mode**: Master creates its own standalone Wi-Fi access point with automatic clean-channel scanning.
  * **STA Mode (Home Wi-Fi)**: Master connects to home router and automatically provisions all paired slaves.
* **High-Quality Audio DSP**:
  * **SBC (Subband Coding)**: High bitpool (53) compression (~328 kbps) at 44.1 kHz stereo 16-bit.
  * **5-Band Parametric Equalizer**: Custom biquad IIR filters (60Hz, 230Hz, 910Hz, 3.6kHz, 14kHz) with -12dB to +12dB gain control.
  * **Soft-Knee Peak Limiter**: 2:1 compression ratio above 85% peak threshold prevents intersample clipping.
* **Modern Responsive Web Dashboard (v4.4)**:
  * Glassmorphism & dark-mode styling optimized for desktop and mobile devices.
  * **Remote Slave Reboot**: Dedicated buttons and REST API (`POST /api/slaves/reboot`) to reboot all slaves or individual slaves without restarting the Master.
  * Live status cards, real-time volume slider, mode switching, playout delay tuning, and 5-band EQ sliders.
  * Standalone local HTML preview mode included (`web_preview.html`).
* **Resilient Connection Watchdogs**:
  * **TCP Inactivity Watchdog**: Slave automatically reconnects if no data is received for 5 seconds.
  * **Jitter Buffer Idle Auto-Reset**: 500ms queue empty detection ensures smooth pause/resume without decoder stalls.

---

## 📁 Repository Structure

```
├── BT/
│   └── BT.ino               # Bluetooth A2DP Audio Receiver (ESP32 WROOM -> I2S out)
├── masterwrover/
│   └── masterwrover.ino     # Master Controller, SBC Encoder, DSP & Web Server (ESP32 WROVER)
├── slavestereo/
│   └── slavestereo.ino      # Dual-mode Stereo Audio Receiver (ESP32 WROOM)
├── slavec3/
│   └── slavec3.ino          # Wi-Fi Only Compact Audio Slave (ESP32-C3)
├── system_documentation.md  # Detailed technical & architectural specifications
└── web_preview.html         # Standalone HTML/CSS/JS preview dashboard
```

---

## ⚙️ Hardware & Pin Configuration

| Device | Role | Pin Assignment |
| :--- | :--- | :--- |
| **BT Module** | Bluetooth Receiver | BCK: GPIO 25, WS: GPIO 26, DATA: GPIO 27 |
| **Master WROVER** | System Core & Encoder | I2S IN: BCK GPIO 25, WS GPIO 26, DATA GPIO 27 \| Button: GPIO 0 |
| **Slave Stereo** | Stereo Audio Output | BCK: GPIO 33, WS: GPIO 25, DATA: GPIO 32 \| Button: GPIO 0 |
| **Slave C3** | Compact Audio Output | BCK: GPIO 2, WS: GPIO 3, DATA: GPIO 4 |

---

## 🛠️ Arduino IDE Requirements

1. **Board Settings (Master WROVER)**:
   * Board: `ESP32 Dev Module` or `ESP32 WROVER Module`
   * PSRAM: **Enabled**
   * Partition Scheme: `Huge APP (3MB No OTA / 1MB SPIFFS)`
2. **Libraries Required**:
   * `AudioTools` by pschatzmann
   * `arduino-libsbc` by pschatzmann
   * `ESP32-A2DP` by pschatzmann

---

## 🗺️ Roadmap & Upcoming Features (v4.4+)

* [ ] **Opus Codec Integration**: Implement high-efficiency, variable-bitrate Opus encoding/decoding for studio-grade fidelity at low network bitrates.
* [ ] **AAC Decoding Support**: Support native AAC stream passthrough for high-quality iOS and Android A2DP sources.
* [ ] **Home Assistant Integration**: MQTT / REST discovery for automated multi-room volume and zone control.

---

## 📜 License

MIT License - feel free to use, modify, and distribute!
