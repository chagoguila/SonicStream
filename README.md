# 🎵 SonicStream v5.2 - Multi-Room Wireless Audio Streaming System

**SonicStream** is an open-source, ultra-low-latency, multi-room wireless audio streaming system built for **ESP32** microcontrollers. Version **5.2** introduces dual-codec support (**aptX** & **SBC-XQ** with live selectable bitpool), one-touch **Music / Video profiles**, optional live **UDP FEC redundancy**, smooth EMA clock synchronization for multi-slave stability, core-rebalanced audio/network pipelines, and a modern responsive dark-mode Web Dashboard (PC & Mobile).

---

## 🌟 Key Features (v5.2)

* **Quick Profiles (Web Dashboard, Serial CLI & Master Physical Button)**:
  * **🎵 Music Mode (Default)**: `TCP` + Home Wi-Fi (`STA`, auto-AP fallback) + **aptX (352.8 kbps)** + safe 500 ms buffer & expanded PSRAM queues for uninterrupted multi-room playback.
  * **🎬 Video Mode (Low Latency)**: `UDP Multicast` + Direct Access Point (`AP`) + **SBC-XQ (Bitpool 42, ~264 kbps)** + 30 ms playout delay for tight lip-sync.
  * Short-press Master `GPIO 0` toggles between Music Mode and Video Mode; 3-second hold triggers emergency AP rescue.
* **Dual Audio Codecs & Live Tuning**:
  * **aptX (352.8 kbps)**: Low-complexity 4:1 ADPCM subband codec (`libopenaptx`) optimized for high-fidelity music streaming.
  * **SBC / SBC-XQ (209 – 386 kbps)**: Live-selectable Bitpool (`32`, `42`, `53`, `64`) via Web UI or Serial without rebooting Master or Slaves.
  * **5-Band Parametric Equalizer**: Custom biquad IIR filters (`60Hz`, `230Hz`, `910Hz`, `3.6kHz`, `14kHz`, `-12dB` to `+12dB`) + **Soft-Knee Peak Limiter** (2:1 above 85% peak).
* **Multi-Slave Performance & Network Architecture**:
  * **Dual-Core Rebalancing (Master)**: Core 1 dedicated 100% to real-time audio (frame-aligned 512B I2S Slave RX + DSP + Encoder); Core 0 dedicated 100% to Wi-Fi, TCP/UDP streaming, and control.
  * **Optional UDP FEC Redundancy (Live Toggle)**: Configurable `ON`/`OFF` from the Web UI (`POST /api/system/fec`) — defaults to `OFF` with 4-frame UDP packing (~86 pkt/s) to cut Wi-Fi airtime in half for 2+ slaves.
  * **Smooth EMA Clock Sync**: Rejects delayed `SYNC_PULSE` Wi-Fi jitter spikes on slaves (`updateClockSync`) and stamps per-client microsecond timestamps in TCP mode to prevent periodic dropouts with multiple speakers.
  * **Fast AP/STA Reconnection & Discovery**: Automatic Master AP scanning, LAN broadcast discovery in STA mode, and temporary stream pausing during SoftAP handshakes so slaves connect cleanly even while music is playing.
  * **Optimized Bluetooth Front-End (`BT.ino`)**: ~40 ms hardware DMA cushion (`14 x 512B`) with `auto_clear` to absorb smartphone CPU/Wi-Fi-BT TDD scheduling jitter.
* **Modern Responsive Web Dashboard**:
  * Served directly from [`masterwrover/index_html.h`](masterwrover/index_html.h) with dark-mode glassmorphism for desktop and mobile.
  * Profile switcher, protocol/codec toggles, live SBC-XQ Bitpool & UDP FEC controls, master volume, playout delays, 5-band EQ, Wi-Fi AP/STA manager, and remote per-slave or global reboot (`POST /api/slaves/reboot`).

---

## 📁 Repository Structure

```
├── BT/
│   └── BT.ino               # Bluetooth A2DP Audio Receiver (~40ms DMA buffer -> I2S out)
├── masterwrover/
│   ├── masterwrover.ino     # Master Controller, aptX/SBC-XQ Encoder, DSP & Web Server (ESP32 WROVER)
│   └── index_html.h         # Embedded Responsive Dark-Mode Web Dashboard
├── slavestereo/
│   └── slavestereo.ino      # Dual-mode Wi-Fi / BT Stereo Audio Receiver (ESP32 WROVER w/ PSRAM)
├── slavec3/
│   └── slavec3.ino          # Compact Wi-Fi Audio Slave (ESP32-C3)
├── system_documentation.md  # Detailed technical & architectural specifications
└── web_preview.html         # Standalone HTML/CSS/JS preview dashboard
```

---

## ⚙️ Hardware & Pin Configuration

| Device | Role | Pin Assignment |
| :--- | :--- | :--- |
| **BT Module** | Bluetooth A2DP Receiver (I2S Master TX) | BCK: GPIO 25, WS: GPIO 26, DATA: GPIO 27 |
| **Master WROVER** | System Core & Encoder (I2S Slave RX) | I2S IN: BCK GPIO 25, WS GPIO 26, DATA GPIO 27 \| Button: GPIO 0 |
| **Slave Stereo** | Stereo Audio Output (ESP32 WROVER) | BCK: GPIO 33, WS: GPIO 25, DATA: GPIO 32 \| Button: GPIO 0 |
| **Slave C3** | Compact Audio Output (ESP32-C3) | BCK: GPIO 2, WS: GPIO 3, DATA: GPIO 4 |

---

## 🛠️ Arduino IDE Requirements

1. **Board Settings (Master WROVER & Slave Stereo)**:
   * Board: `ESP32 Dev Module` (with `PSRAM: Enabled`) or `ESP32 WROVER Module`
   * PSRAM: **Enabled** *(required for full 240-packet slave queue and 400-packet master queue)*
   * Partition Scheme: `Huge APP (3MB No OTA / 1MB SPIFFS)`
2. **Board Settings (Slave C3 & BT Module)**:
   * Board: `ESP32C3 Dev Module` (Slave C3) / `ESP32 Dev Module` (BT)
   * Partition Scheme: `Huge APP (3MB No OTA / 1MB SPIFFS)`
3. **Libraries Required**:
   * `AudioTools` (`arduino-audio-tools`) by pschatzmann
   * `arduino-libsbc` by pschatzmann
   * `libopenaptx` (`arduino-libopenaptx`) by pschatzmann
   * `ESP32-A2DP` by pschatzmann

---

## 💬 Useful Serial Commands (115200 baud)

* **Master**: `status`, `set_profile,<music|video>`, `set_mode,<udp|tcp>`, `set_codec,<sbc|aptx>`, `set_bitpool,<32|42|53|64>`, `set_fec,<on|off>`, `set_wifi_mode,<ap|sta>`, `set_home_wifi,<ssid>,<pass>`, `reboot_slaves`, `help`
* **Slaves**: `status`, `wifi,<ssid>,<pass>`, `set_wifi_mode,<ap|sta>`, `set_mode,<udp|tcp>`, `help`

---

## 🗺️ Roadmap & Upcoming Features (v6.0+)

* [ ] **Integrated Web Radio (Multi-Room)**: Built-in MP3/AAC HTTP stream decoder on Master WROVER with client-side Radio Browser search & NVS favorites.
* [ ] **Fine Crystal-Drift Compensation**: Sub-millisecond sample-level drift correction without packet drops and 64-bit/modular wrap-around-safe clock sync.
* [ ] **Opus Codec Integration**: High-efficiency variable-bitrate Opus encoding/decoding.
* [ ] **Home Assistant Integration**: MQTT / REST discovery for automated multi-room volume and zone control.

---

## 📜 License

MIT License - feel free to use, modify, and distribute!
