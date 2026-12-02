<div align="center">

# Electronic Sucker

**Protocol-first, pure ESP-IDF firmware for multi-zone robotic vacuum end-effectors on Seeed Studio XIAO ESP32 + Grove PCA9685**

[English](README.md) · [简体中文](README_zh.md)

</div>

---

Control dual (expandable up to 8) vacuum pumps and release solenoid valves directly over **USB-CDC**, **onboard UART (`D6/D7`)**, **Wi-Fi WebSocket**, or **Wi-Fi HTTP REST** — **no host bridge daemon, no language-locked SDK, no built-in web UI**. Designed as a standalone Smart Vacuum EOAT for robotic arms (e.g. **[reBot Arm](https://github.com/Seeed-Projects/reBot-DevArm)**), `reCamera`, PLCs, or custom automation scripts.

> 📘 Wire protocol specification for integrators: **[docs/protocol.md](docs/protocol.md)**  
> 🏗️ Firmware architecture, FreeRTOS concurrency & safety post-mortems: **[docs/architecture.md](docs/architecture.md)**

```text
Any Client (Arm / reCamera / PLC / Script / Custom Dashboard)
      │  USB-CDC · UART1 (D6/D7) · Wi-Fi WebSocket (/ws) · HTTP REST (/api/v1/*)
      ▼
XIAO ESP32 Firmware (Native ESP-IDF v5.5+)          firmware/
      │  I2C 400kHz (0x7F, 25 MHz EXTCLK) → Grove 16-Channel PWM Driver (PCA9685)
      │  50 Hz Servo PWM (544 us = OFF, 2400 us = ON) or Digital FULL-ON/OFF
      ▼
Zone 1: CH0(P1) Pump 1 · CH2(P3) Valve 1    Zone 2: CH1(P2) Pump 2 · CH3(P4) Valve 2
```

---

## Hardware BOM

| Component | Model / Reference | Notes |
|---|---|---|
| **MCU** | [Seeed Studio XIAO ESP32 Series](https://wiki.seeedstudio.com/SeeedStudio_XIAO_Series_Introduction/) | Unified ESP-IDF v5.5+ targets: `esp32s3` (recommended), `esp32c3`, `esp32c6` |
| **PWM Driver** | [Grove - 16-Channel PWM Driver (PCA9685)](https://www.seeedstudio.com/Grove-16-Channel-PWM-Driver-PCA9685.html) | Grove I2C, address `0x7F`, onboard 25 MHz `EXTCLK` crystal |
| **Actuators** | Vacuum Pump ×2 + Solenoid Valve ×2 | 50 Hz servo PWM (`servo`) or full on/off (`digital`) |
| **Power Supply** | Dedicated DC supply (300 mA – 1 A+) | **Common GND required**; never power pumps/valves from XIAO or USB |

> **Antenna Reminder**: `XIAO ESP32C3` and `XIAO ESP32S3` require the external U.FL Wi-Fi antenna to be attached. `XIAO ESP32C6` initializes its onboard ceramic antenna RF switch (`GPIO3/GPIO14`) automatically.

---

## Wiring

1. **I2C**: Connect XIAO ESP32 to Grove PCA9685 via Grove I2C (`SDA`/`SCL`/`3V3`/`GND`; `D4/D5` on all XIAO ESP32 boards).
2. **Optional UART1 (Wired Embedded Host)**: `D6 (TX)` / `D7 (RX, internal pull-up enabled)` / `GND` @ `115200 8N1`.
3. **PCA9685 Channels** (source of truth: [firmware/components/sucker_core/include/sucker/config.h](firmware/components/sucker_core/include/sucker/config.h)):

| Channel (Silkscreen) | Zone | Connected To | `servo` Mode |
|---|---|---|---|
| **CH0 (`P1`)** | Zone 1 | Cup #1 — **Vacuum Pump** | `2400 us` = ON, `544 us` = OFF |
| **CH1 (`P2`)** | Zone 2 | Cup #2 — **Vacuum Pump** | `2400 us` = ON, `544 us` = OFF |
| **CH2 (`P3`)** | Zone 1 | Cup #1 — **Solenoid Valve** | `2400 us` = Release, `544 us` = OFF |
| **CH3 (`P4`)** | Zone 2 | Cup #2 — **Solenoid Valve** | `2400 us` = Release, `544 us` = OFF |
| **GND** | Common | External PSU negative | **Common ground required** |

Verify each channel individually after wiring:

```bash
uv run sucker jog P1 1500
uv run sucker jog P2 1500
uv run sucker jog V1 1500
uv run sucker jog V2 1500
```

---

## Quick Start

### 1. Prerequisites
- **[ESP-IDF v5.5+](https://docs.espressif.com/projects/esp-idf/en/stable/esp32/get-started/)** (`IDF_PATH` set, or installed at `~/esp/esp-idf-v5.5.4`).
- **[uv](https://docs.astral.sh/uv/getting-started/installation/)** for the `sucker` CLI and Python tests.
- *(Optional)* Local default Wi-Fi credentials: copy [firmware/sdkconfig.local.defaults.example](firmware/sdkconfig.local.defaults.example) to `firmware/sdkconfig.local.defaults` (gitignored; never committed).

### 2. Build & Flash Firmware

```bash
uv run sucker build -t esp32s3                   # build XIAO ESP32S3 (default)
uv run sucker build -t esp32c3 -t esp32s3 -t esp32c6   # build all three targets
uv run sucker flash -t esp32c3 [-p /dev/ttyACM0] # build & flash
uv run sucker monitor                            # stream USB JSON protocol lines
```

### 3. Wi-Fi Provisioning (3 Ways)
1. **AP Captive Portal (`192.168.4.1`)**: When unconfigured or unable to reach the router within 10 s, the device opens `Sucker-<MAC4>`. Connect and browse `http://192.168.4.1` to save Wi-Fi credentials.
2. **Hold onboard `BOOT` button for 3 s**: Stops all pumps/valves immediately, clears Wi-Fi NVS credentials, and enters AP provisioning mode.
3. **Wired CLI / Serial**:
   ```bash
   uv run sucker wifi "MyRouterSSID" "MyPassword" --hostname sucker-01
   uv run sucker wifi --reset
   ```

### 4. Control via CLI or Direct Protocol

```bash
# CLI (USB serial by default, or pass --host <ip / sucker-xxxx.local> for Wi-Fi HTTP)
uv run sucker status
uv run sucker status --host 10.8.0.137 --json
uv run sucker pick 0 --ch 1 --host 10.8.0.137    # Zone 1 hold
uv run sucker drop 800 --ch 1 --host 10.8.0.137  # Zone 1 release pulse
uv run sucker stop --host 10.8.0.137

# Direct HTTP REST (zero tooling needed)
curl -s http://sucker-xxxx.local/api/v1/status
curl -s -X POST http://sucker-xxxx.local/api/v1/pick -d '{"ch":1,"ms":2000}'
```

---

## Safety Highlights

- **Boot All-Off First**: PCA9685 all-16-channel hardware `FULL-OFF` runs before serial or Wi-Fi init.
- **Watchdog & Role Isolation**: Minimum non-zero watchdog is `6000 ms`; read-only `status` and malformed inputs **never** feed the watchdog. WebSocket enforces **1 exclusive `control`** (`ws://<ip>/ws?role=control`, `&force=1` to preempt) and **up to 3 read-only `view` clients** (default `/ws`; allows `status` and emergency `stop`), while HTTP write calls return `409` when WS `control` is active (`status` and `stop` always allowed).
- **Single-Threaded I2C**: All channels enqueue into a FreeRTOS `cmdQueue` consumed exclusively by the high-priority `Control Task`.

---

## Testing

```bash
# Hardware-free unit tests (pure C++17 sucker_core + Python CLI)
uv run sucker test-core
uv run -m unittest discover -s tests/unit -v

# Hardware-in-the-loop (HIL): USB 40-round + HTTP 15-shot + WS 40-round + watchdog safety
uv run tests/hil/device_test.py --all
```

---

## Maintainers & License

- **Organization**: Seeed Solution · **Maintainer**: [@love4yzp](https://github.com/love4yzp)
- [MIT License](LICENSE) © 2026 Seeed Studio (Seeed Solution)
