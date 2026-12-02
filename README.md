<div align="center">

# Electronic Sucker

**Open-source browser & serial controller for dual-channel electronic suction cups and solenoid valves, built on Seeed Studio XIAO ESP32 + Grove PCA9685**

[English](README.md) · [简体中文](README_zh.md)

</div>

---

Control dual vacuum pumps and release solenoid valves from a zero-build web UI or a 115200-baud text serial protocol — usable standalone or as a suction end-effector controller for robotic arms such as **[reBot Arm (reBot-DevArm)](https://github.com/Seeed-Projects/reBot-DevArm)**.

> 📘 Architecture, timing, design decisions, and post-mortems: **[docs/architecture.md](docs/architecture.md)** (Chinese).

```text
Browser UI (http://127.0.0.1:8787)      host/web/index.html
      │  HTTP + SSE
      ▼
Python Serial Bridge                    host/bridge/bridge.py
      │  USB-CDC Serial @ 115200, newline text protocol
      ▼
XIAO ESP32 Firmware (PlatformIO)        firmware/
      │  I2C (0x7F, 25 MHz EXTCLK) → Grove 16-Channel PWM Driver (PCA9685)
      │  50 Hz Servo PWM (544 us = OFF, 2400 us = ON)
      ▼
CH0+CH1 (P1+P2) = Vacuum Pumps ×2      CH2+CH3 (P3+P4) = Solenoid Valves ×2
```

---

## Hardware BOM

| Component | Model / Reference | Notes |
|---|---|---|
| **MCU** | [Seeed Studio XIAO ESP32 Series](https://wiki.seeedstudio.com/SeeedStudio_XIAO_Series_Introduction/) | PlatformIO envs: `xiao_esp32c3` (default), `xiao_esp32s3`, `xiao_esp32c6` |
| **PWM Driver** | [Grove - 16-Channel PWM Driver (PCA9685)](https://www.seeedstudio.com/Grove-16-Channel-PWM-Driver-PCA9685.html) ([Wiki](https://wiki.seeedstudio.com/Grove-16-Channel_PWM_Driver-PCA9685/)) | Grove I2C, factory address `0x7F`, onboard 25 MHz `EXTCLK` crystal |
| **Actuators** | Vacuum Pump ×2 + Solenoid Valve ×2 | 50 Hz servo PWM (`servo` mode) or full on/off (`digital` mode) |
| **Power Supply** | Dedicated DC supply for pumps/valves (typically 300 mA – 1 A+) | **Must share GND** with XIAO / PCA9685; never power from USB or XIAO |
| **Robotic Arm (Optional)** | [reBot Arm (reBot-DevArm)](https://github.com/Seeed-Projects/reBot-DevArm) | Compatible suction end-effector host |

---

## Wiring

1. **I2C**: Connect XIAO ESP32 to Grove PCA9685 via Grove I2C (`SDA` / `SCL` / `3V3` / `GND`; `D4/D5` on XIAO ESP32C3/S3). Default address is `0x7F` with 25 MHz `EXTCLK` (for generic `0x40` boards without an external crystal, edit [firmware/include/config.h](firmware/include/config.h) or pass `-DPCA9685_I2C_ADDR=0x40 -DPCA9685_USE_EXTCLK=0`).
2. **Channels** (source of truth: [firmware/include/config.h](firmware/include/config.h); Grove silkscreen `P1–P16` = software `CH0–CH15`):

| Channel (Silkscreen) | Connected To | Signal (`servo` mode) |
|---|---|---|
| **CH0 (`P1`)** | Cup #1 — **Vacuum Pump** | `2400 us` = ON, `544 us` = OFF |
| **CH1 (`P2`)** | Cup #2 — **Vacuum Pump** | Synchronized with `CH0` |
| **CH2 (`P3`)** | Cup #1 — **Solenoid Valve** (release) | `2400 us` = Release, `544 us` = OFF |
| **CH3 (`P4`)** | Cup #2 — **Solenoid Valve** (release) | Synchronized with `CH2` |
| **GND** | External power supply negative | **Common ground required** |

> **Grouped by Function, Not by Cup**: Both pumps go on **`P1 + P2`**, and both release valves go on **`P3 + P4`**. Plugging a valve into `P2` will vent while pumping.
>
> **3-Pin Header & Power**: Outer pin (`P1–P16`) = **Signal**, middle = `5V` (from the blue `Power In` terminal), inner = `GND`. If your actuator driver has its own power input, connect only **Signal + GND** (do not tie two 5 V rails together). Never draw actuator power from XIAO or USB.

Verify each channel individually after wiring:

```bash
uv run sucker jog P1 1500   # Cup #1 pump only
uv run sucker jog P2 1500   # Cup #2 pump only
uv run sucker jog V1 1500   # Cup #1 valve click only
uv run sucker jog V2 1500   # Cup #2 valve click only
```

---

## Quick Start

All everyday workflows go through the cross-platform `sucker` CLI (Linux / macOS / Windows). Run via `uv run sucker ...` inside the repo, or install globally once with `uv tool install -e .`.

### 1. Prerequisites

- Install **[uv](https://docs.astral.sh/uv/getting-started/installation/)** (auto-manages Python dependencies and runs PlatformIO via `uvx`).
- **Linux serial permissions**: add your user to the serial group and re-login:
  ```bash
  sudo usermod -aG dialout "$USER"   # Debian / Ubuntu
  # sudo usermod -aG uucp "$USER"    # Arch Linux
  ```

### 2. Build, Flash & Monitor Firmware

Supported `-e` environments in [firmware/platformio.ini](firmware/platformio.ini): `xiao_esp32c3` (default), `xiao_esp32s3`, `xiao_esp32c6`.

```bash
uv run sucker build                      # build only (default: xiao_esp32c3)
uv run sucker flash                      # build & flash, auto-detect port
uv run sucker flash -e xiao_esp32s3      # specify board (-p for port)
uv run sucker monitor                    # open 115200 serial monitor (Ctrl+C to exit)
```

### 3. Start Web Service & Check Status

```bash
uv run sucker web --open                 # foreground bridge + UI (binds 0.0.0.0 for LAN/NetBird by default; --no-lan for local only)
```

Open **http://127.0.0.1:8787** (`Ctrl+C` stops the service and shuts off all channels). Common CLI commands:

```bash
uv run sucker ports                      # list candidate serial ports
uv run sucker status                     # check pump/valve/device output status (Web API first, else serial)
uv run sucker status --watch             # continuously refresh status (Ctrl+C to exit)
uv run sucker pick / drop / stop         # quick pick / drop / E-Stop from terminal
uv run sucker --help                     # show all commands and options
```

- **Web shortcuts**: `Space` = Pick, `Enter` = Drop, `Esc` = E-Stop.

---

## Safety

- **Boot & Exit All-Off**: Firmware forces all 16 PCA9685 channels off on boot (before USB serial init); `Ctrl+C` sends `STOP` before exiting.
- **Watchdog**: Bridge sends `PING` every 1.5 s; if the host disconnects or crashes, firmware cuts all outputs once `watchdog` expires (minimum non-zero: `6000` ms).
- **External Power**: Pumps and valves must use a dedicated DC supply with shared `GND`.

---

## Serial Protocol

`115200 8N1`, newline-terminated (`\n`), case-insensitive. Responses are single-line JSON.

| Command | Description |
|---|---|
| `PICK [ms]` | Turn on both pumps (`ms > 0` auto-stops; omitted uses `pick_ms`, `0` = hold until `DROP`) |
| `DROP [ms]` | Turn off pumps, then pulse both solenoid valves |
| `STOP` / `OFF` | Immediately turn off all channels |
| `TEST P1\|P2\|V1\|V2 [ms]` | Jog a single channel for wiring check (max `10000` ms) |
| `SET pick_ms N` | Default pick duration (`0` = hold until `DROP`) |
| `SET drop_ms N` | Valve release pulse duration (`800` ms default) |
| `SET watchdog N` | Watchdog timeout in ms (`0` = off; `1..5999` clamped to `6000`) |
| `MODE servo\|digital` | Switch output signal mode |
| `STATUS` | Emit current JSON state |
| `PING` | Heartbeat; replies `PONG` |

---

## Testing

```bash
# Hardware-free unit tests (firmware + host bridge)
uvx --from platformio pio test -d firmware -e native
uv run -m unittest discover -s tests/unit -v

# Hardware-in-the-loop (HIL) serial & watchdog stress tests
uv run tests/hil/serial_test.py --seq
uv run tests/hil/serial_test.py --stress 40

# Browser E2E test (requires service running with hardware attached)
uv run tests/e2e/ui_test.py
```

---

## Directory Structure

```text
Electronic-Sucker/
├── pyproject.toml                  uv project & dependency definition
├── uv.lock                         Locked dependency versions
├── firmware/                       PlatformIO firmware (XIAO ESP32 + PCA9685)
│   ├── platformio.ini              Envs: xiao_esp32c3 / xiao_esp32s3 / xiao_esp32c6 / native
│   ├── include/
│   │   ├── config.h                I2C address, pulse widths, channel map, defaults
│   │   └── output_driver.h         Output driver interface
│   ├── lib/sucker_core/            Pure C++ state machine, watchdog & protocol
│   ├── src/
│   │   ├── main.cpp                USB-CDC main loop
│   │   └── pca9685_driver.h/.cpp   PCA9685 I2C driver
│   └── test/test_controller/       Native C++ unit tests
├── host/
│   ├── cli.py                      Cross-platform Typer CLI entrypoint (sucker)
│   ├── bridge/bridge.py            Serial bridge + HTTP/SSE server
│   └── web/index.html              Single-file web UI
├── tests/
│   ├── unit/test_bridge.py         Host bridge unit tests
│   ├── unit/test_cli.py            CLI unit tests
│   ├── hil/serial_test.py          HIL serial & watchdog stress tests
│   └── e2e/ui_test.py              Browser E2E tests
├── docs/
│   └── architecture.md             Detailed architecture & defect records (ZH)
├── README.md
├── README_zh.md
└── LICENSE
```

---

## Maintainers & Contributors

- **Organization**: Seeed Solution
- **Maintainer**: [@love4yzp](https://github.com/love4yzp)
- **Contributors**: [@love4yzp](https://github.com/love4yzp), [@Allenkzl](https://github.com/Allenkzl), [@suharvest](https://github.com/suharvest)

## License

[MIT License](LICENSE) © 2026 Seeed Studio (Seeed Solution)
