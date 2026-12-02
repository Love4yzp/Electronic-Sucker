<div align="center">

# Electronic Sucker

**Open-source browser & serial controller for dual-channel electronic suction cups and solenoid valves, built on Seeed Studio XIAO ESP32 + Grove PCA9685**

[English](README.md) · [简体中文](README_zh.md)

</div>

---

Control electronic suction cups (vacuum pumps) and release solenoid valves from a zero-build web UI or a simple 115200-baud text serial protocol — designed as a standalone desktop tool and a ready-to-integrate suction end-effector controller for open-source robotic arms such as **[reBot Arm (reBot-DevArm)](https://github.com/Seeed-Projects/reBot-DevArm)**.

> 📘 Full architecture, timing sequences, protocol specs, design decisions, and post-mortems are documented in **[docs/architecture.md](docs/architecture.md)** (Chinese).

```text
Browser UI (http://127.0.0.1:8787)      host/web/index.html
      │  HTTP + SSE real-time stream
      ▼
Python Serial Bridge                    host/bridge/bridge.py (stdlib + pyserial)
      │  USB-CDC Serial @ 115200, newline text protocol
      ▼
XIAO ESP32 Firmware (PlatformIO)        firmware/
      │  I2C (default 0x7F, 25 MHz EXTCLK) → Grove 16-Channel PWM Driver (PCA9685)
      │  50 Hz Servo PWM (544 us = OFF, 2400 us = ON)
      ▼
CH0+CH1 (P1+P2) = Vacuum Pumps ×2      CH2+CH3 (P3+P4) = Solenoid Valves ×2
```

---

## Hardware BOM

| Component | Model / Reference | Notes |
|---|---|---|
| **MCU Controller** | [Seeed Studio XIAO ESP32 Series](https://wiki.seeedstudio.com/SeeedStudio_XIAO_Series_Introduction/) | Pre-configured PlatformIO envs for **XIAO ESP32C3** (default), **XIAO ESP32S3**, and **XIAO ESP32C6** |
| **PWM Driver** | [Grove - 16-Channel PWM Driver (PCA9685)](https://www.seeedstudio.com/Grove-16-Channel-PWM-Driver-PCA9685.html) ([Wiki](https://wiki.seeedstudio.com/Grove-16-Channel_PWM_Driver-PCA9685/)) | Grove I2C, factory default address `0x7F` + onboard 25.000 MHz `EXTCLK` crystal; driven via `Adafruit PWM Servo Driver Library` for I2C fault detection and full register control |
| **Robotic Arm (Optional)** | [reBot Arm (reBot-DevArm)](https://github.com/Seeed-Projects/reBot-DevArm) | Compatible open-source robotic arm ecosystem for suction end-effector integration |
| **Actuators** | Dual Vacuum Pump / Suction Cup modules + Dual Solenoid Valve modules | Controlled via 50 Hz servo PWM (`servo` mode) or full-on/off (`digital` mode) |
| **External Power Supply** | Dedicated DC supply matching your pump/valve rating (typically 300 mA – 1 A+) | **Must share GND** with XIAO / PCA9685; never power actuators from USB or XIAO pins |

---

## Wiring

1. **XIAO ESP32 ↔ Grove 16-Channel PWM Driver (PCA9685)**: Connect directly via Grove I2C (`SDA` / `SCL` / `3V3` / `GND`; on XIAO ESP32C3/S3 this maps to `D4/D5`). Factory default I2C address is **`0x7F`** (all 6 rear address pads pulled HIGH, range `0x40–0x7F`, avoiding `0x70` All-Call), with an onboard **25.000 MHz** crystal on `EXTCLK`. For generic `0x40` PCA9685 boards without an external crystal, edit [firmware/include/config.h](firmware/include/config.h) or pass `-DPCA9685_I2C_ADDR=0x40 -DPCA9685_USE_EXTCLK=0`.
2. **PCA9685 Channel Mapping** (single source of truth: [firmware/include/config.h](firmware/include/config.h); Grove PCB silkscreen is 1-based **`P1–P16`**, software channels are 0-based **`CH0–CH15`**):

| Software Channel (PCB Silkscreen) | Connected To | Signal |
|---|---|---|
| **CH0 (`P1`)** | Suction Cup #1 — **Vacuum Pump** (suction) | `2400 us` (180°) = ON, `544 us` (0°) = OFF |
| **CH1 (`P2`)** | Suction Cup #2 — **Vacuum Pump** (suction) | Synchronized with CH0 (`P1`) |
| **CH2 (`P3`)** | Suction Cup #1 — **Solenoid Valve** (release) | `2400 us` (180°) = Release air, `544 us` (0°) = OFF |
| **CH3 (`P4`)** | Suction Cup #2 — **Solenoid Valve** (release) | Synchronized with CH2 (`P3`) |
| **GND** | External power supply negative | **Common ground required** |

> **Important Wiring Pitfall (Grouped by Function, Not by Cup!)**:
> Channels are grouped as **both Pumps on `P1 + P2`** and **both Release Valves on `P3 + P4`** — **not** "Cup #1 on `P1 + P2`, Cup #2 on `P3 + P4`". If you plug Cup #1's release valve into `P2`, `PICK` will turn on the pump and release valve simultaneously (pump whirs loudly, zero suction at the cup).
>
> **3-Pin Header Orientation on Grove PCA9685**: Outer pin (`P1–P16`) = **PWM Signal** (yellow/white/orange), middle pin (`5V`) = external 5 V rail from the blue `Power In` terminal, inner pin (`GND`) = ground (black/brown). If your pump/valve driver board already has its own dedicated power input, connect only **Signal + GND** (do not tie two separate 5 V rails together).

> **Power Warning**: Vacuum pumps and solenoid valves typically draw 300 mA – 1 A or more. **Never power them from the XIAO ESP32 or a USB port.** Always use an independent external power supply with a shared GND.

**Verify Each Channel After Wiring** (listen to each actuator individually):
```bash
uv run tests/hil/serial_test.py "TEST P1 1500"   # Cup #1 pump only (PCB P1)
uv run tests/hil/serial_test.py "TEST P2 1500"   # Cup #2 pump only (PCB P2)
uv run tests/hil/serial_test.py "TEST V1 1500"   # Cup #1 release valve click only (PCB P3)
uv run tests/hil/serial_test.py "TEST V2 1500"   # Cup #2 release valve click only (PCB P4)
```

### Control Signal Principle

Most commercial suction pump/valve control boards expect a **50 Hz servo-style PWM signal** (20 ms period). The firmware drives PCA9685 at `2400 us` (ON) and `544 us` (OFF), matching standard Arduino `Servo.write(180 / 0)`.

If your actuator driver is a simple two-wire switch (relay / MOSFET), switch **Output Mode** to `digital` (PCA9685 hardware FULL-ON / FULL-OFF) directly in the web UI — no rewiring or reflashing required.

---

## Prerequisites

- **[uv](https://docs.astral.sh/uv/getting-started/installation/) (`uv` & `uvx`)**: Manages Python 3.10+, virtual environments, project dependencies ([pyproject.toml](pyproject.toml) + [uv.lock](uv.lock)), and isolated CLI tools — no manual `pip install` needed.
  ```bash
  # Sync runtime + dev dependencies (optional; `uv run` also auto-syncs on demand)
  uv sync
  # Runtime only (without E2E dev dependencies):
  uv sync --no-dev
  ```
- **PlatformIO Core (`pio`)** (for building/flashing firmware and running native C++ unit tests):
  ```bash
  # Option A: run on demand without installing globally
  uvx --from platformio pio --version
  # Option B: install `pio` as an isolated uv tool
  uv tool install platformio
  ```
- **Linux serial permissions**: Make sure your user is in the `dialout` (Debian/Ubuntu) or `uucp` (Arch) group, then re-login:
  ```bash
  sudo usermod -aG dialout "$USER"   # Debian / Ubuntu
  # or: sudo usermod -aG uucp "$USER" # Arch Linux
  ```
- **Windows users**: Instead of `./scripts/*.sh`, invoke `uv run` and `uvx --from platformio pio` (or `pio`) directly (examples below).

---

## Build, Test & Flash Firmware (PlatformIO)

Pre-configured environments in [firmware/platformio.ini](firmware/platformio.ini):

| Env | Target Board | Notes |
|---|---|---|
| `xiao_esp32c3` (default) | Seeed Studio XIAO ESP32C3 | `espressif32@6.11.0` + Arduino |
| `xiao_esp32s3` | Seeed Studio XIAO ESP32S3 | `espressif32@6.11.0` + Arduino |
| `xiao_esp32c6` | Seeed Studio XIAO ESP32C6 | `pioarduino` (Arduino-ESP32 3.x) |
| `native` | Host C++ unit tests | No hardware required; tests state machine, interlocks, watchdog & protocol |

```bash
# 1. Run hardware-free firmware unit tests
uvx --from platformio pio test -d firmware -e native

# 2. Build only (switch board with -e; flash.sh uses `pio` if installed, else `uvx --from platformio pio`)
./scripts/flash.sh -e xiao_esp32c3 --build-only
# Windows / cross-platform equivalent:
uvx --from platformio pio run -d firmware -e xiao_esp32c3

# 3. Build and flash (auto-detects serial port, or pass -p)
./scripts/flash.sh -e xiao_esp32c3
./scripts/flash.sh -e xiao_esp32s3 -p /dev/ttyACM0
# Windows / cross-platform equivalent:
uvx --from platformio pio run -d firmware -e xiao_esp32c3 -t upload
```

---

## Start the Host Service

```bash
./scripts/run.sh --open
# Windows / cross-platform equivalent:
uv run host/bridge/bridge.py --open
```

Open **http://127.0.0.1:8787** in your browser. Press `Ctrl+C` to stop (automatically sends `STOP` to shut off all channels before exiting).

Common flags:

```bash
uv run host/bridge/bridge.py --list                          # List candidate serial ports
uv run host/bridge/bridge.py --port /dev/ttyACM0             # Specify port (macOS: /dev/cu.usbmodem*, Windows: COM3)
uv run host/bridge/bridge.py --http-port 8899                # Custom HTTP port
uv run host/bridge/bridge.py --config ./my-settings.json     # Custom settings file path
```

---

## Web UI Controls & Parameters

| Action | Behavior | Shortcut |
|---|---|---|
| **Pick (吸取)** | Closes valves first, then activates both suction pumps | `Space` |
| **Drop (放下)** | Stops pumps first, then pulses both solenoid valves to release | `Enter` |
| **E-Stop (急停)** | Immediately shuts off all channels | `Esc` |

Parameters are synced to the device automatically (0.45 s debounce) and persisted to `~/.config/electronic-sucker/settings.json` (or `--config`):

| Parameter | Default | Description |
|---|---|---|
| `pick_ms` | `0` | **0 = hold suction until `DROP`**; positive value auto-stops after N ms |
| `drop_ms` | `800` | Air-release valve pulse duration (ms) |
| `watchdog` | `15000` | Auto-shutoff timeout if host stops sending commands; `0` = disabled (non-zero floor: `6000` ms) |
| `mode` | `servo` | `servo` = 50 Hz servo pulse width; `digital` = PCA9685 FULL-ON / FULL-OFF |

---

## Safety Mechanisms

Safety failsafes live in the **firmware**, never solely in the browser:

1. **Immediate All-Off on Boot**: Because PCA9685 holds its own PWM registers across MCU resets, `setup()` initializes I2C and forces all 16 PCA9685 channels to hardware FULL-OFF *before* initializing USB serial.
2. **Firmware Watchdog**: The host bridge sends a `PING` heartbeat every 1.5 s. If the host crashes, sleeps, or USB is unplugged, the firmware autonomously turns off all outputs once the timeout expires. Both firmware and host enforce a **6000 ms minimum non-zero watchdog floor** (4× heartbeat interval).
3. **Non-Blocking USB-CDC**: Sets `Serial.setTxTimeoutMs(10)` so unplugging USB never stalls `loop()` or delays the watchdog.
4. **Clean Shutdown & Localhost Binding**: Sends `STOP` on `SIGINT`/`SIGTERM`, and binds HTTP to `127.0.0.1` by default.

---

## Serial Protocol

`115200 8N1`, newline-terminated (`\n`), case-insensitive commands. The device responds with single-line JSON.

| Command | Description |
|---|---|
| `PICK [ms]` | Turn on both pumps (`ms > 0` auto-stops after duration; omitted uses `pick_ms`) |
| `DROP [ms]` | Turn off pumps, then pulse both solenoid valves |
| `STOP` / `OFF` | Immediately turn off all channels |
| `TEST P1\|P2\|V1\|V2 [ms]` | Jog a single channel for wiring verification (max 10 s) |
| `SET pick_ms N` | Set default pick hold duration (`0` = hold until `DROP`) |
| `SET drop_ms N` | Set valve release pulse duration |
| `SET watchdog N` | Set watchdog timeout (`0` = off; `1..5999` clamped to `6000`) |
| `MODE servo\|digital` | Switch output signal mode |
| `STATUS` | Emit current JSON state line |
| `PING` | Heartbeat; replies `PONG` |

---

## Testing

```bash
# Hardware-free unit tests (firmware + host bridge)
uvx --from platformio pio test -d firmware -e native
uv run -m unittest discover -s tests/unit -v

# Hardware-in-the-loop (HIL) serial sequence & watchdog stress regression
uv run tests/hil/serial_test.py --seq
uv run tests/hil/serial_test.py --stress 40

# Browser end-to-end test (requires host bridge running with hardware connected)
uv run tests/e2e/ui_test.py
```

---

## Directory Structure

```text
Electronic-Sucker/
├── pyproject.toml                  uv project & dependency definition (pyserial, dev: websocket-client)
├── uv.lock                         Locked dependency versions for reproducible `uv run` / `uv sync`
├── firmware/                       PlatformIO firmware (XIAO ESP32 + PCA9685)
│   ├── platformio.ini              Environments: xiao_esp32c3 / xiao_esp32s3 / xiao_esp32c6 / native
│   ├── include/
│   │   ├── config.h                I2C address, 50 Hz pulse widths, channel map, defaults
│   │   └── output_driver.h         Hardware output abstraction interface
│   ├── lib/sucker_core/            Pure C++ state machine, watchdog & protocol (no HW deps)
│   ├── src/
│   │   ├── main.cpp                USB-CDC main loop
│   │   └── pca9685_driver.h/.cpp   Grove PCA9685 I2C driver
│   └── test/test_controller/       Native host unit tests (Unity)
├── host/
│   ├── bridge/bridge.py            Serial bridge + HTTP/SSE server
│   └── web/index.html              Single-file web UI (no build step)
├── tests/
│   ├── unit/test_bridge.py         Hardware-free host bridge unit tests
│   ├── hil/serial_test.py          Hardware-in-the-loop serial & watchdog stress tests
│   └── e2e/ui_test.py              Chrome CDP end-to-end UI tests
├── scripts/
│   ├── flash.sh                    PlatformIO build & flash helper (`pio` / `uvx`)
│   └── run.sh                      Host bridge launcher (`uv run`)
├── docs/
│   └── architecture.md             Detailed architecture, protocol & defect records (ZH)
├── README.md                       English documentation
├── README_zh.md                    Chinese documentation
└── LICENSE                         MIT License
```

---

## Maintainers & Contributors

- **Organization**: Seeed Solution
- **Maintainer**: [@love4yzp](https://github.com/love4yzp)
- **Contributors**: [@love4yzp](https://github.com/love4yzp), [@Allenkzl](https://github.com/Allenkzl), [@suharvest](https://github.com/suharvest)

---

## License

[MIT License](LICENSE) © 2026 Seeed Studio (Seeed Solution)

> **Safety Disclaimer**: This project controls physical pneumatic actuators. Pumps and solenoid valves must be powered by an independent power supply sharing GND with the XIAO / PCA9685. Never draw actuator power from the MCU board. Verify emergency stop and watchdog operation before unattended use.
