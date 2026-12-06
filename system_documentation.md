# SonicStream v4.3 - Technical & Architectural Documentation

## Executive Summary
**SonicStream v4.3** is an advanced, ultra-low-latency, multi-room wireless audio streaming system engineered for ESP32 microcontrollers. It features dual network streaming protocols (**UDP Multicast** with hardware packet redundancy and **TCP** with intelligent slow-client pruning), dual Wi-Fi operation modes (**Access Point** and **Station / Home Wi-Fi** with automatic synchronization across all slave nodes), high-efficiency **SBC (Subband Coding)** compression, sub-millisecond clock synchronization, dynamic drift compensation, an integrated 5-band parametric equalizer, DSP soft-knee limiting (anti-clipping), and a responsive dark-mode web management interface with real-time slave connection monitoring.

---

## 1. System Hardware & Module Architecture

### 1.1 Device Types & Roles

| Module Name | Controller / Chipset | Role & Purpose | Key Technical Characteristics |
| :--- | :--- | :--- | :--- |
| **BT Module** | ESP32 WROOM / Standard | Bluetooth A2DP Audio Receiver | Acts as an A2DP Sink (`BluetoothA2DPSink`), outputs raw uncompressed PCM over I2S to the Master WROVER. Configured for maximum BT power (+9dBm). |
| **Master Node** | ESP32 WROVER (with PSRAM) | System Core, Encoder & Streamer | Receives I2S audio, applies 10% (-0.9 dB) digital headroom attenuation, encodes audio using SBC, queues packets in PSRAM (`1MB`), streams via UDP Multicast/TCP Server, hosts REST API & Web Dashboard, and manages slave sync & Wi-Fi credentials. |
| **Slave C3** | ESP32-C3 | Wi-Fi Only Compact Audio Receiver | Lightweight slave node designed for ESP32-C3. Receives SBC stream over UDP/TCP, buffers frames, decodes SBC, adjusts playout against synchronized clock, and outputs audio over I2S. |
| **Slave Stereo** | ESP32 WROOM / Dual-Core | Dual-Mode Wi-Fi Slave & BT Sink | Advanced slave node. Supports Dual-Mode: Wi-Fi Audio Slave or Standalone Bluetooth Speaker Sink. Features post-decoding digital volume scaling, dynamic clock drift correction, and dynamic buffer resync. |

---

### 1.2 Pinout Matrix & Hardware Configurations

| Device | Bus / Interface | Function | GPIO Pin Assignment |
| :--- | :--- | :--- | :--- |
| **BT Module** | I2S Output | BCK (Bit Clock) | GPIO 25 |
| | | WS (Word Select / LRCK) | GPIO 26 |
| | | DATA (Data Out) | GPIO 27 |
| | Status LED | Connection Indicator | GPIO 2 |
| **Master WROVER** | I2S Input (Slave RX) | BCK (Bit Clock) | GPIO 25 |
| | | WS (Word Select / LRCK) | GPIO 26 |
| | | DATA (Data In) | GPIO 27 |
| | Hardware Button | Mode Switch (UDP/TCP toggle) | GPIO 0 (Pull-up) |
| **Slave C3** | I2S Output (TX Mode) | BCK (Bit Clock) | GPIO 2 |
| | | WS (Word Select / LRCK) | GPIO 3 |
| | | DATA (Data Out) | GPIO 4 |
| **Slave Stereo** | I2S Output (TX Mode) | BCK (Bit Clock) | GPIO 33 |
| | | WS (Word Select / LRCK) | GPIO 25 |
| | | DATA (Data Out) | GPIO 32 |
| | Hardware Button | Dual-Mode Switch (Wi-Fi/BT) | GPIO 0 (Pull-up) |

---

## 2. Audio Pipeline & DSP Engineering

```
[BT Source / Mobile]
       │ (A2DP Bluetooth SBC)
       ▼
[BT Module (BT.ino)] ───(I2S PCM 44.1kHz 16-bit Stereo)───► [Master WROVER (masterwrover.ino)]
                                                                  │
                                                        [I2S Reader Task (Core 1)]
                                                                  │
                                                        [PSRAM Circular Buffer (1MB)]
                                                                  │
                                                        [SBC Encoder Task (Core 1)]
                                                          ├── 10% Pre-Scaling (Headroom)
                                                          └── SBC Compression (53 Bitpool)
                                                                  │
                                                        [PSRAM SBC Packet Queue (200 pkts)]
                                                                  │
                                                  ┌───────────────┴───────────────┐
                                                  ▼                               ▼
                                          [UDP Sender (Core 0)]        [TCP Server (Core 0)]
                                          (Multicast + 1ms Redundancy)   (Multi-Client Async Write)
                                                  │                               │
                                                  └───────────────┬───────────────┘
                                                                  │ (Wi-Fi Network)
                                                                  ▼
                                                      [Slave Nodes (C3 / Stereo)]
                                                                  │
                                                       [Network Receiver Task]
                                                                  │
                                                        [Jitter Buffer & Prefill]
                                                          ├── Sync Timestamp Calculation
                                                          └── Clock Drift Correction
                                                                  │
                                                        [SBC Decoder & DSP]
                                                          └── Post-Decoded Volume Scaling
                                                                  │
                                                        [PCM Queue (12 buffers)]
                                                                  │
                                                        [I2S Playback Task] ──► [DAC / DAC Amp]
```

### 2.1 Headroom Pre-Scaling (Anti-Clipping DSP)
To eliminate audible distortion and clipping during lossy SBC encoding/decoding, the Master WROVER executes a digital headroom algorithm on incoming 16-bit PCM samples prior to passing them into the SBC Encoder:

```cpp
// 10% Amplitude Reduction (0.9x Multiplier)
int16_t *samples = (int16_t *)proc;
for (int i = 0; i < PCM_BUFFER_SIZE / 2; i++) {
  samples[i] = (int16_t)(((int32_t)samples[i] * 90) / 100);
}
```
* **Rationale**: Lossy compression codecs (such as SBC) often create transient peaks exceeding 0dBFS due to filter bank reconstruction (intersample clipping). Attenuating raw audio by 10% ensures full-scale audio signals maintain adequate headroom without integer overflow during decoding.

### 2.2 SBC Codec Settings
* **Sample Rate**: 44,100 Hz
* **Channels**: 2 (Stereo)
* **Bit Depth**: 16-bit PCM
* **Subbands**: 8
* **Blocks**: 16
* **Bitpool**: 53 (High Quality audio configuration ~328 kbps)
* **Allocation**: Loudness (1)

---

## 3. Networking & Transport Protocols

### 3.1 Network Network Ports & Multicast Configuration
* **Audio Stream Port**: `1234` (UDP Multicast & TCP Server)
* **Control & Sync Port**: `1235` (UDP Multicast)
* **Web UI / REST API Port**: `80` (HTTP)
* **Multicast IP Address**: `239.0.0.1`

### 3.2 Protocol Comparison & Packet Transmit Mechanics

| Feature | UDP Multicast Streaming | TCP Streaming |
| :--- | :--- | :--- |
| **Primary Use Case** | Ultra-low latency (<30ms) multi-speaker sync | High reliability across congested Wi-Fi environments |
| **Payload Size** | `250` bytes max per packet | `1440` bytes max per packet |
| **Playout Delay Default** | `30` ms | `300` ms (up to 2000 ms configurable) |
| **Loss Prevention** | **Hardware Time Redundancy**: Sends a duplicate packet separated by a `1ms` delay (`vTaskDelay(1)`). | **Slow Client Pruning**: Tracks per-client dropped writes; drops clients exceeding `tcp_drop_threshold` (default 10). |
| **Network Overhead** | Low bandwidth, single transmission regardless of slave count. | Linear bandwidth scaling per connected TCP client. |

---

## 4. Master-Slave Data Protocol & Data Structures

All network structures are packed (`__attribute__((packed))`) to ensure exact binary alignment across 32-bit RISC-V (C3) and Xtensa LX6/LX7 architectures.

### 4.1 `NetworkPacket` (Audio & Clock Sync)
Header size: `11` bytes (UDP) / `15` bytes (TCP).
```cpp
struct __attribute__((packed)) NetworkPacket {
  PacketType type;          // 0: AUDIO_PACKET, 1: FEC_PACKET, 2: SYNC_PULSE
  AudioCodecType codec;     // 0: CODEC_SBC
  uint8_t volume;           // System volume (0 - 100)
  uint32_t timestamp;       // Master micros() timestamp + playout delay
  uint32_t sequence_number; // Incrementing packet counter
  uint16_t len;             // Payload data length
  uint8_t data[1460];       // Compressed audio data (SBC payload)
};
```

### 4.2 `SlaveConfigPacket` (Configuration & Role Assignment)
```cpp
struct __attribute__((packed)) SlaveConfigPacket {
  uint8_t role;         // 0: UNASSIGNED, 1: LEFT, 2: RIGHT, 3: STEREO, 255: HEARTBEAT
  uint16_t delay_ms;    // Slave-specific delay in milliseconds
  uint8_t mode;        // 0: MODE_UDP, 1: MODE_TCP
  uint8_t is_switching;// 1 if system protocol mode switch is in progress
  AudioCodecType codec;// Audio codec type (CODEC_SBC)
};
```

### 4.3 `WiFiCredsPacket` (Wi-Fi Provisioning Broadcast)
```cpp
struct __attribute__((packed)) WiFiCredsPacket {
  uint8_t packet_type;  // CFG_WIFI_CREDS (1)
  char ap_ssid[32];     // Access Point SSID
  char ap_pass[32];     // Access Point Password
  char home_ssid[32];   // Home Station Wi-Fi SSID
  char home_pass[32];   // Home Station Wi-Fi Password
  uint8_t wifi_mode;    // 0: WIFI_OP_AP, 1: WIFI_OP_STA
};
```

### 4.4 `SlaveAnnouncePacket` (Slave Heartbeat & Discovery)
```cpp
struct __attribute__((packed)) SlaveAnnouncePacket {
  uint8_t mac[6];          // MAC Address of the Slave
  uint32_t ip_addr;        // Local IP address of the Slave
  uint8_t ack_mode_change; // ACK flag during protocol transition
};
```

### 4.5 `SlaveRebootPacket` (v4.4 Remote Slave Reboot)
Size: `12` bytes. Distinct size avoids packet collision with any other configuration structure.
```cpp
#define SLAVE_REBOOT_MAGIC 0x52424F54 // "RBOT"
struct __attribute__((packed)) SlaveRebootPacket {
  uint8_t packet_type;   // CFG_SLAVE_REBOOT (3)
  uint32_t magic;        // 0x52424F54
  uint8_t target_mac[6]; // FF:FF:FF:FF:FF:FF for broadcast (all slaves) or specific MAC
  uint8_t reserved;
};
```
* **Security & Isolation**: Master sends to multicast (`239.0.0.1:1235`) and slave unicast IPs repeated 3 times. The Master's own receiver discards this packet. Slaves inspect the magic number and target MAC before executing an asynchronous reboot with a staggered delay based on MAC address.

---

## 5. Dual Wi-Fi Mode Architecture (AP & STA Synchronization)

### 5.1 Operating Modes
1. **AP Mode (Access Point)**: Master hosts its own Wi-Fi network (default `SonicStream_v4.1`). Automatically performs standard channel scanning to pick the clearest non-overlapping channel (1, 6, or 11).
2. **STA Mode (Station / Home Wi-Fi)**: Master connects to an existing home router.

### 5.2 Automatic Provisioning & Synchronization Flow
1. **Credentials Propagation**: When home Wi-Fi credentials are set on the Master (via Web Dashboard or Serial), Master broadcasts a `WiFiCredsPacket` to `239.0.0.1:1235`.
2. **New Slave Auto-Provisioning**: When an unconfigured slave joins the network and sends a `SlaveAnnouncePacket`, the Master immediately unicasts `WiFiCredsPacket` directly to the slave's IP (`sendWiFiCredsToIP`).
3. **NVS Persistence**: Slaves receive credentials and save them in the `wifi_cfg` NVS namespace.
4. **Synchronized Mode Switching**: When changing from AP to STA mode (or vice versa), the Master broadcasts the new mode 3 times, waits 2 seconds for slave acknowledgment, and reboots into the targeted Wi-Fi state. If STA connection fails on any node, it automatically falls back to AP mode.

---

## 6. Clock Synchronization, Jitter Buffering & Drift Correction

### 6.1 Clock Offset Synchronization
Master sends a `SYNC_PULSE` packet every 10 seconds containing `micros()`.
Slaves update their local clock offset:
$$\text{clock\_offset} = \text{packet.timestamp} - \text{micros}()$$

### 6.2 Target Playout Delay Calculation
For each received audio packet, the exact microsecond target playout time is calculated as:
$$\text{target\_time} = \text{packet.timestamp} - \text{clock\_offset} + (\text{my\_delay\_ms} \times 1000)$$
$$\text{wait\_time} = \text{target\_time} - \text{micros}()$$

* If $\text{wait\_time} > 1000 \, \mu\text{s}$: Task yields execution via `vTaskDelay`.
* If $0 < \text{wait\_time} \le 1000 \, \mu\text{s}$: High-precision delay via `delayMicroseconds`.
* If $\text{wait\_time} \le 0$: Frame is late and decoded immediately.

### 6.3 Clock Drift & Buffer Overflow Correction
To prevent audio latency from creeping upward when a slave's local hardware oscillator runs slower than the Master's:
```cpp
// Expert Drift Correction in Slave Stereo
if (wait < -15000) {
  // Frame is over 15ms late due to clock drift or sudden delay reduction.
  // Discard frame to resynchronize playout directly with the Master clock.
  continue;
}
```

### 6.4 Adaptive Jitter Buffer Prefilling
Before starting playback after boot or disconnection, slaves buffer a threshold of packets:
* **TCP Mode Prefill**: Dynamically scaled: $\text{constrain}(\text{delay\_ms} / 4, \text{MIN\_PREFILL}, \text{MAX\_PREFILL})$.
* **UDP Mode Prefill**: Fixed at `2` packets for minimal latency.

### 6.5 Dynamic Delay Resync (Zero-Reboot Reconfiguration)
When a user updates a slave's `delay_ms` via the Web UI or Serial CLI, the slave resets `is_prefilled = false` and flushes internal packet and PCM queues (`xQueueReset`). This applies new physical channel delays instantly without restarting the ESP32 chip.

### 6.6 TCP Inactivity Watchdog (Auto-Recovery)
To eliminate socket freeze / "TCP Half-Open" deadlocks during extended silent/idle periods:
* Slaves track `lastDataTime` on every incoming TCP packet.
* If no data is received for **5 seconds** in `tcp_receiver_task`, the slave forcefully disconnects (`cli.stop()`), resets `is_prefilled = false`, and initiates a fresh socket connection to the Master.

### 6.7 Automatic Jitter Buffer Reset on Idle
In `jitter_buffer_task`, if `is_prefilled` is true but `network_packet_queue` remains empty (`queueLevel == 0`) for **>500ms** (due to music pause or stream stop):
* The slave automatically resets `is_prefilled = false`.
* When audio stream resumes after a long pause, the slave buffers incoming packets up to the required prefill threshold BEFORE beginning I2S playback. This guarantees glitch-free, seamless audio recovery after any pause without requiring manual protocol toggling.

---

## 7. NVS Storage Schema

### Master NVS Partition Map
* **Namespace `wifi_cfg`**:
  * `ap_ssid` (String): Access Point SSID
  * `ap_pass` (String): Access Point Password
  * `home_ssid` (String): Station Wi-Fi SSID
  * `home_pass` (String): Station Wi-Fi Password
  * `wifi_mode` (UChar): `0` (AP) or `1` (STA)
  * `channel` (Int): AP Channel (`0` for Auto)
* **Namespace `slaves_v3`**:
  * `config` (Blob): Binary array of `slave_info_t` structures
  * `count` (Int): Total number of paired slaves
  * `mode` (UChar): `0` (UDP) or `1` (TCP)
  * `delay_udp` (UShort): Playout delay for UDP (default `30` ms)
  * `delay_tcp` (UShort): Playout delay for TCP (default `300` ms)
  * `volume` (UChar): Master system volume (`0`–`100`)
  * `drop_thresh` (UChar): TCP client drop threshold (default `10`)
  * `codec` (UChar): Audio codec identifier (`0` for SBC)

### Slave NVS Partition Map
* **Namespace `wifi_cfg`**: `ap_ssid`, `ap_pass`, `home_ssid`, `home_pass`, `wifi_mode`
* **Namespace `wifi_slave`**: `role` (UChar), `delay` (UShort), `s_mode` / `stream_mode` (UChar), `master_ip` (UInt32), `codec` (UChar)
* **Namespace `dual_mode`** (Slave Stereo only): `op_mode` (UChar: `0` for Wi-Fi Slave, `1` for Bluetooth Sink)

---

## 8. Command Reference & Management Interfaces

### 8.1 Master Serial Commands

| Command Format | Arguments | Description | Example |
| :--- | :--- | :--- | :--- |
| `status` / `list` | None | Displays network mode, Wi-Fi status, volume, and connected slaves. | `status` |
| `set_mode` | `<udp\|tcp>` | Switches the global streaming protocol across all devices. | `set_mode,udp` |
| `set_wifi_mode` | `<ap\|sta>` | Switches Wi-Fi operating mode and restarts the system. | `set_wifi_mode,sta` |
| `set_home_wifi` | `<ssid>,<password>` | Sets home Wi-Fi credentials and broadcasts to all slaves. | `set_home_wifi,MyRouter,SecretPass` |
| `set_ap_wifi` | `<ssid>,<password>` | Configures local Access Point credentials. | `set_ap_wifi,SonicSystem,12345678` |
| `broadcast_wifi` | None | Forces immediate broadcast of Wi-Fi credentials. | `broadcast_wifi` |
| `set_role` | `<id\|mac>,<left\|right\|stereo>` | Sets speaker audio channel assignment. | `set_role,Slave1,left` |
| `set_delay` | `<id\|mac>,<ms>` | Sets per-slave playout latency offset. | `set_delay,Slave1,15` |
| `set_name` | `<#\|mac>,<name>` | Assigns a custom friendly name to a slave. | `set_name,1,Living Left` |
| `reboot_slaves` | `[<#\|mac>]` | Remotely reboots all slaves (or a single slave). Master stays online. | `reboot_slaves` |
| `set_volume` | `<0-100>` | Adjusts global digital audio volume. | `set_volume,85` |
| `set_system_delay`| `<udp\|tcp>,<ms>` | Configures global playout target latency. | `set_system_delay,udp,30` |
| `set_drop_threshold`| `<1-250>` | Configures TCP slow-client drop threshold. | `set_drop_threshold,15` |
| `save` | None | Flushes all system configurations into NVS memory. | `save` |
| `clear` | None | Erases all paired slave device entries from memory. | `clear` |
| `help` | None | Prints the CLI help menu. | `help` |

---

### 8.2 WebServer REST API Mapping

All endpoints operate on port `80`.

| Endpoint | Method | Payload / Params | Functionality |
| :--- | :--- | :--- | :--- |
| `/` | `GET` | None | Renders embedded SPA HTML/CSS/JS web UI dashboard. |
| `/api/system/info` | `GET` | None | Returns JSON containing protocol, codec, Wi-Fi mode, IP, SSIDs, volume, and delays. |
| `/api/system/mode` | `POST` | `val=<udp\|tcp>` | Initiates synchronized system protocol migration. |
| `/api/system/volume` | `POST` | `val=<0-100>` | Updates global volume. |
| `/api/system/delay` | `POST` | `mode=<udp\|tcp>&val=<ms>`| Updates global playout latency. |
| `/api/system/drop_threshold`| `POST` | `val=<1-250>` | Sets TCP disconnect threshold. |
| `/api/wifi/mode` | `POST` | `val=<ap\|sta>` | Switches system Wi-Fi operating mode. |
| `/api/wifi/ap` | `POST` | JSON: `{"ssid":"", "pass":""}` | Saves Access Point credentials. |
| `/api/wifi/home` | `POST` | JSON: `{"ssid":"", "pass":""}` | Saves home router credentials and broadcasts to slaves. |
| `/api/wifi/broadcast` | `POST` | None | Triggers Wi-Fi credentials broadcast. |
| `/api/slaves` | `GET` | None | Returns JSON array of all paired slave nodes, roles, delays, and IP addresses. |
| `/api/slaves/bulk_update` | `POST` | JSON array of slaves | Performs bulk update of slave names, roles, and delays. |
| `/api/slaves/reboot` | `POST` | Optional: `?mac=XX:XX:XX:XX:XX:XX` | Remotely reboots all slaves (or single targeted slave). Master is unaffected. |

---

## 9. Firmware Build & Dependencies

### Required Arduino Libraries
1. `AudioTools` (by pschatzmann)
2. `arduino-libsbc` (by pschatzmann - Required for `CodecSBC.h`)
3. `ESP32-A2DP` (by pschatzmann - Required for `BluetoothA2DPSink.h`)
4. `Preferences` (ESP32 core native library)
5. `WiFi`, `WebServer`, `WiFiUdp` (ESP32 core native libraries)

### Build Configurations & Compilation Flags
* **Board Target (Master)**: ESP32 Dev Module (WROVER variant).
* **PSRAM**: Enabled (Required for 1MB PCM ring buffer and Static Queue allocations).
* **Partition Scheme**: Huge APP (3MB No OTA / 1MB SPIFFS) or default with PSRAM enabled.
* **Board Target (Slave C3)**: ESP32C3 Dev Module.
* **Board Target (Slave Stereo)**: ESP32 Dev Module.

---

## 10. Architectural Verification & Summary Checklist

- [x] **Headroom & Anti-Clipping DSP**: 10% attenuation implemented in `sbc_encoder_task`.
- [x] **Redundant Multicast UDP**: 1ms staggered twin packet transmission verified in `udp_sender_task`.
- [x] **TCP Slow-Client Pruning**: Drop threshold tracking active in `tcp_broadcast_task`.
- [x] **Clock Sync & Drift Correction**: Timestamp synchronization with >15ms late packet discarding in `jitter_buffer_task`.
- [x] **Wi-Fi Dual Mode & Credential Sync**: NVS persistence, multicast credential distribution, and automatic AP/STA migration verified.
- [x] **Zero-Reboot Delay Reconfiguration**: Queue clearing (`xQueueReset`) implemented for instant physical alignment.
- [x] **TCP Inactivity Watchdog (v4.2)**: 5s silent disconnect auto-recovery in `tcp_receiver_task`.
- [x] **Automatic Jitter Buffer Idle Reset (v4.2)**: 500ms queue empty threshold for seamless pause/resume playback.
