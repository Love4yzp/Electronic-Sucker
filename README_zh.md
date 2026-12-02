<div align="center">

# 电子吸盘浏览器控制器 (Electronic Sucker)

**基于 Seeed Studio XIAO ESP32 + Grove PCA9685 的开源双路电子吸盘与电磁阀控制器**

[English](README.md) · [简体中文](README_zh.md)

</div>

---

用网页上的「吸取 / 放下」按钮或 115200 文本串口协议，通过 **Seeed Studio XIAO ESP32 系列 + Grove 16-Channel PWM Driver (PCA9685)** 控制电子吸盘（气泵）与放气电磁阀；既可独立桌面调试，也可作为开源机械臂 **[reBot Arm (reBot-DevArm)](https://github.com/Seeed-Projects/reBot-DevArm)** 的末端吸盘控制模块接入。

> 📘 完整的运行逻辑、分层设计、协议说明、设计决策与缺陷记录见 **[docs/architecture.md](docs/architecture.md)**。
> 本文档只讲硬件清单、怎么装、怎么用。

```text
浏览器网页 (http://127.0.0.1:8787)      host/web/index.html
      │  HTTP + SSE 实时推送
      ▼
Python 桥接服务                         host/bridge/bridge.py（仅需标准库 + pyserial）
      │  USB-CDC 串口 115200，文本行协议
      ▼
XIAO ESP32 固件 (PlatformIO)            firmware/
      │  I2C (默认 0x7F，25 MHz EXTCLK) → Grove 16-Channel PWM Driver (PCA9685)
      │  50 Hz 舵机式 PWM（544 us = 关，2400 us = 开）
      ▼
CH0+CH1 (P1+P2) = 吸盘（气泵）×2      CH2+CH3 (P3+P4) = 电磁阀 ×2
```

---

## 一、硬件清单 (BOM)

| 部件 | 型号 / 链接 | 说明 |
|---|---|---|
| **主控板** | [Seeed Studio XIAO ESP32 家族](https://wiki.seeedstudio.com/SeeedStudio_XIAO_Series_Introduction/) | 预置 **XIAO ESP32C3**（默认）/ **XIAO ESP32S3** / **XIAO ESP32C6** 三个 PlatformIO 编译环境 |
| **PWM 驱动板** | [Grove - 16-Channel PWM Driver (PCA9685)](https://www.seeedstudio.com/Grove-16-Channel-PWM-Driver-PCA9685.html)（[Wiki](https://wiki.seeedstudio.com/Grove-16-Channel_PWM_Driver-PCA9685/)） | Grove I2C 连接，出厂默认地址 `0x7F` 且板载 25.000 MHz 外部晶振（`EXTCLK`）；使用 `Adafruit PWM Servo Driver Library` 获得 I2C 故障检测与完整寄存器控制 |
| **适配机械臂（可选）** | [reBot Arm (reBot-DevArm)](https://github.com/Seeed-Projects/reBot-DevArm) | Seeed 开源具身智能机械臂，可直接搭配本项目作为末端电子吸盘控制器 |
| **执行器** | 吸盘（气泵）模块 ×2 + 放气电磁阀模块 ×2 | 支持 50 Hz 舵机式 PWM（`servo` 模式）或满占空比开关（`digital` 模式） |
| **外部电源** | 匹配气泵与电磁阀电压/电流的独立直流电源（常见 300 mA ~ 1 A+） | **必须与 XIAO / PCA9685 共地**，严禁从开发板或 USB 口取电 |

---

## 二、接线

1. **XIAO ESP32 ↔ Grove 16-Channel PWM Driver (PCA9685)**：通过 Grove I2C 口直连（`SDA` / `SCL` / `3V3` / `GND`，XIAO ESP32C3/S3 对应 `D4/D5`）。模块背面 6 个地址焊盘出厂默认拉高，**默认 I2C 地址为 `0x7F`**（范围 `0x40 ~ 0x7F`，避开 `0x70` All-Call），并板载 **25.000 MHz** 外部晶振（`EXTCLK`）。如换用通用无外部晶振的 `0x40` PCA9685 模块，可在 [firmware/include/config.h](firmware/include/config.h) 修改或编译宏覆盖 `-DPCA9685_I2C_ADDR=0x40 -DPCA9685_USE_EXTCLK=0`。
2. **PCA9685 通道映射**（单一配置源：[firmware/include/config.h](firmware/include/config.h)；注意 Grove PCB 丝印为 1-based **`P1~P16`**，固件通道号为 0-based **`CH0~CH15`**）：

| 软件通道（板载丝印） | 接到 | 说明 |
|---|---|---|
| **CH0（`P1`）** | 吸盘 1 — **吸（气泵 1）**信号线 | `2400 us` (180°) = 吸，`544 us` (0°) = 停 |
| **CH1（`P2`）** | 吸盘 2 — **吸（气泵 2）**信号线 | 与 CH0（`P1`）完全同步 |
| **CH2（`P3`）** | 吸盘 1 — **放（电磁阀 1）**信号线 | `2400 us` (180°) = 进气放料，`544 us` (0°) = 关 |
| **CH3（`P4`）** | 吸盘 2 — **放（电磁阀 2）**信号线 | 与 CH2（`P3`）完全同步 |
| **GND** | 外部电源负极 | **必须共地** |

> **接线防踩坑（按「吸 / 放」功能分组，不是按「吸盘 1 / 2」成对排！）**：
> 两个吸盘各有一吸一放（共 4 根信号线）时，请把**两路“吸（气泵）”都插在 `P1 + P2`**、**两路“放（电磁阀）”都插在 `P3 + P4`**。切勿把吸盘 1 的「吸+放」插在相邻的 `P1 + P2`，否则点「吸取」时泵和放气阀会同时打开，表现为“气泵在转但吸盘没吸力”。
>
> **Grove 3 针排针方向**：靠板边标 `P1~P16` 的一排 = **PWM 信号线**（黄/白/橙），中间 `5V` = 蓝色 `Power In` 外接 5V，靠内 `GND` = 地线（黑/棕）。若执行器模块自带独立供电，只需接 **信号线 + GND 共地**，不要把两路 5V 电源并到一起。

> **供电警告**：气泵和电磁阀的工作电流通常在 300 mA ~ 1 A，**绝对不要从 XIAO ESP32 或 USB 口取电**，
> 请给执行器使用独立外部电源，并与 XIAO / PCA9685 共地。

**接完线后建议立刻逐路点动核对**（确认泵/阀没插反）：
```bash
uv run tests/hil/serial_test.py "TEST P1 1500"   # 应只有 吸盘1 的气泵响（板丝印 P1）
uv run tests/hil/serial_test.py "TEST P2 1500"   # 应只有 吸盘2 的气泵响（板丝印 P2）
uv run tests/hil/serial_test.py "TEST V1 1500"   # 应只有 吸盘1 的电磁阀咔哒响（板丝印 P3）
uv run tests/hil/serial_test.py "TEST V2 1500"   # 应只有 吸盘2 的电磁阀咔哒响（板丝印 P4）
```

### 控制原理

厂家模块接收的是 **50 Hz 舵机式 PWM 信号**（周期 20 ms），固件通过 PCA9685 输出 `2400 us`（开）与 `544 us`（关），与原 Arduino `Servo.write(180 / 0)` 波形一致。

如果模块是「两线通断」型（继电器 / MOS 管），在网页「参数设置 → 输出模式」里切成 **digital**（PCA9685 硬件 FULL-ON / FULL-OFF）即可，无需改线或重烧。

---

## 三、环境准备

- **[uv](https://docs.astral.sh/uv/getting-started/installation/)（`uv` 与 `uvx`）**：统一管理 Python 3.10+、虚拟环境、项目依赖（[pyproject.toml](pyproject.toml) + [uv.lock](uv.lock)）与独立 CLI 工具，无需手动 `pip install`：
  ```bash
  # 同步运行时与开发依赖（可选；直接运行 `uv run` 时也会自动同步）
  uv sync
  # 如仅需运行时依赖（不含 E2E 开发依赖）：
  uv sync --no-dev
  ```
- **PlatformIO Core (`pio`)**（用于编译、烧录和运行 C++ 单元测试）：
  ```bash
  # 方式一：免全局安装，按需用 uvx 直接执行
  uvx --from platformio pio --version
  # 方式二：作为隔离工具全局安装 `pio` 命令
  uv tool install platformio
  ```
- **Linux 串口权限**：确保当前用户属于 `dialout`（Debian/Ubuntu）或 `uucp`（Arch）组，加入后重新登录生效：
  ```bash
  sudo usermod -aG dialout "$USER"   # Debian / Ubuntu
  # 或：sudo usermod -aG uucp "$USER" # Arch Linux
  ```
- **Windows 用户**：无需使用 `./scripts/*.sh`，直接运行对应的 `uv run` 与 `uvx --from platformio pio`（或 `pio`）命令即可（见下文）。

---

## 四、编译、测试与烧录（PlatformIO）

项目使用 PlatformIO 管理全部工具链和依赖（[firmware/platformio.ini](firmware/platformio.ini)），预置多个 XIAO ESP32 板型配置：

| Env 名称 | 目标板型 | 说明 |
|---|---|---|
| `xiao_esp32c3`（默认） | Seeed Studio XIAO ESP32C3 | `espressif32@6.11.0` + Arduino 框架 |
| `xiao_esp32s3` | Seeed Studio XIAO ESP32S3 | `espressif32@6.11.0` + Arduino 框架 |
| `xiao_esp32c6` | Seeed Studio XIAO ESP32C6 | `pioarduino`（Arduino-ESP32 3.x） |
| `native` | 宿主机单元测试 | 无需插板子，直接测试状态机、协议与看门狗 |

```bash
# 1. 运行无硬件宿主机单元测试
uvx --from platformio pio test -d firmware -e native

# 2. 仅编译（切换板型只需改 -e；flash.sh 会优先调用已安装的 pio，否则自动回退到 uvx）
./scripts/flash.sh -e xiao_esp32c3 --build-only
./scripts/flash.sh -e xiao_esp32s3 --build-only
# Windows / 通用命令：
uvx --from platformio pio run -d firmware -e xiao_esp32c3

# 3. 编译并烧录（自动探测串口，也可用 -p 指定）
./scripts/flash.sh -e xiao_esp32c3
./scripts/flash.sh -e xiao_esp32s3 -p /dev/ttyACM0
# Windows / 通用命令：
uvx --from platformio pio run -d firmware -e xiao_esp32c3 -t upload
```

---

## 五、启动服务

```bash
./scripts/run.sh --open      # 启动并自动打开浏览器
# Windows / 通用命令：
uv run host/bridge/bridge.py --open
```

然后访问 **http://127.0.0.1:8787** 。`Ctrl+C` 停止（停止时会自动发送 `STOP` 关闭全部输出）。

常用参数：

```bash
uv run host/bridge/bridge.py --list                          # 列出可用串口
uv run host/bridge/bridge.py --port /dev/ttyACM0             # 手动指定串口（macOS: /dev/cu.usbmodem*，Windows: COM3）
uv run host/bridge/bridge.py --http-port 8899                # 换端口
uv run host/bridge/bridge.py --config ./my-settings.json     # 指定参数配置文件路径
```

---

## 六、网页怎么用

| 操作 | 说明 | 快捷键 |
|---|---|---|
| **吸取** | 先关阀再打开两路吸盘（气泵）吸住物体 | `空格` |
| **放下** | 先停泵再开两路电磁阀脉冲进气放料 | `回车` |
| **急停** | 全部通道立刻全关 | `Esc` |

- 顶部三个指示灯：**服务**（网页与后端连通）、**串口**（端口已打开）、**设备**（开发板握手成功）
- 中间两盏状态灯实时显示吸盘和电磁阀的真实通断状态
- 参数改动后 0.45 秒自动下发到设备并保存到 `~/.config/electronic-sucker/settings.json`（可用 `--config` 自定义路径）

### 参数

| 参数 | 默认 | 含义 |
|---|---|---|
| 吸取保持时长 | `0` | **0 = 一直吸住，直到点「放下」**；填正数则到点自动停 |
| 放气脉冲时长 | `800` | 电磁阀进气多久后自动关闭，与厂家参考代码一致 |
| 看门狗超时 | `15000` | 超过这么久没收到命令就自动全关；`0` = 关闭（非 0 下限 6000 ms） |
| 输出模式 | `servo` | `servo` = 50Hz 舵机脉宽；`digital` = PCA9685 满占空比开关 |

---

## 七、安全机制

1. **上电第一时间全通道清零**：PCA9685 是独立芯片，MCU 复位时不会自动清零其寄存器。固件 `setup()` 在初始化串口前就通过 I2C 将 16 个通道全部置为硬件 FULL-OFF。
2. **看门狗**：桥接服务每 1.5 秒发一次心跳；服务崩溃、电脑休眠或 USB 拔掉时，固件会在超时后自主关闭全部输出。固件与桥接服务**双重限制看门狗非零下限为 6000 ms**。
3. **USB-CDC 防阻塞**：开启 `Serial.setTxTimeoutMs(10)`，拔掉 USB 时串口写缓冲不会卡死主循环。
4. **退出即断电 & 仅本机可访问**：`Ctrl+C` 停止服务前发送 `STOP`；HTTP 服务默认只绑定 `127.0.0.1`。

---

## 八、串口协议（可直接用串口工具调试）

115200 8N1，命令以 `\n` 结尾，不区分大小写。设备回单行 JSON。

| 命令 | 作用 |
|---|---|
| `PICK [ms]` | 两路吸盘同时开；`ms > 0` 到点自动关，缺省用 `pick_ms` |
| `DROP [ms]` | 吸盘关 + 两路电磁阀脉冲进气放料 |
| `STOP` / `OFF` | 全部输出立刻关闭 |
| `TEST P1\|P2\|V1\|V2 [ms]` | **单独点动一路**，装机核对接线（上限 10 秒） |
| `SET pick_ms N` | 吸取保持时长，`0` = 保持到 `DROP` |
| `SET drop_ms N` | 放气脉冲时长 |
| `SET watchdog N` | 看门狗超时，`0` = 关闭，1~5999 自动抬到 `6000` |
| `MODE servo\|digital` | 切换输出模式 |
| `STATUS` | 回传一行状态 JSON |
| `PING` | 心跳，回 `PONG` |

---

## 九、测试体系

```bash
# 无硬件单元测试（固件核心 + Python 桥接服务）
uvx --from platformio pio test -d firmware -e native
uv run -m unittest discover -s tests/unit -v

# 真机硬件在环（HIL）测试与看门狗压测
uv run tests/hil/serial_test.py --seq
uv run tests/hil/serial_test.py --stress 40

# 浏览器端到端验证（需服务运行并连接硬件）
uv run tests/e2e/ui_test.py
```

---

## 十、目录结构

```text
Electronic-Sucker/
├── pyproject.toml                  uv 项目与依赖定义（pyserial，dev: websocket-client）
├── uv.lock                         锁定依赖版本，保证 `uv run` / `uv sync` 可复现
├── firmware/                       PlatformIO 固件工程（XIAO ESP32 + PCA9685）
│   ├── platformio.ini              多板型 env（xiao_esp32c3 / xiao_esp32s3 / xiao_esp32c6 / native）
│   ├── include/
│   │   ├── config.h                I2C 地址、50Hz 脉宽、通道映射、默认参数
│   │   └── output_driver.h         硬件输出抽象接口
│   ├── lib/sucker_core/            纯 C++ 状态机、看门狗与串口协议（零硬件依赖）
│   ├── src/
│   │   ├── main.cpp                USB-CDC 主循环入口
│   │   └── pca9685_driver.h/.cpp   Grove PCA9685 I2C 驱动
│   └── test/test_controller/       native 宿主机单元测试
├── host/
│   ├── bridge/bridge.py            串口桥接服务 + HTTP/SSE 接口
│   └── web/index.html              控制网页（单文件，无构建步骤）
├── tests/
│   ├── unit/test_bridge.py         无硬件上位机桥接单元测试
│   ├── hil/serial_test.py          真机串口自测与看门狗压测
│   └── e2e/ui_test.py              Chrome 端到端界面测试
├── scripts/
│   ├── flash.sh                    PlatformIO 编译 / 烧录脚本（优先 `pio`，回退 `uvx`）
│   └── run.sh                      启动上位机服务（`uv run`）
├── docs/
│   └── architecture.md             架构设计、协议说明与缺陷全记录
├── README.md                       英文主文档
├── README_zh.md                    中文文档
└── LICENSE                         MIT 许可
```

---

## 维护与贡献

- **所属团队**：Seeed Solution
- **维护者 (Maintainer)**：[@love4yzp](https://github.com/love4yzp)
- **贡献者 (Contributors)**：[@love4yzp](https://github.com/love4yzp)、[@Allenkzl](https://github.com/Allenkzl)、[@suharvest](https://github.com/suharvest)

---

## 许可

[MIT License](LICENSE) © 2026 Seeed Studio (Seeed Solution)

> 免责声明：本项目控制的是真实的物理设备。气泵与电磁阀必须由独立电源供电并与
> XIAO / PCA9685 共地，请勿从开发板取电。使用前请确认急停可用、看门狗已启用。
