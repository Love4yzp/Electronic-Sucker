<div align="center">

# 电子吸盘浏览器控制器 (Electronic Sucker)

**基于 Seeed Studio XIAO ESP32 + Grove PCA9685 的开源双路电子吸盘与电磁阀控制器**

[English](README.md) · [简体中文](README_zh.md)

</div>

---

用无构建网页或 115200 文本串口协议控制双路电子吸盘（气泵）与放气电磁阀——可独立桌面使用，也可作为 **[reBot Arm (reBot-DevArm)](https://github.com/Seeed-Projects/reBot-DevArm)** 等开源机械臂的末端吸盘控制模块。

> 📘 架构设计、协议细节、设计决策与缺陷记录见 **[docs/architecture.md](docs/architecture.md)**。

```text
浏览器网页 (http://127.0.0.1:8787)      host/web/index.html
      │  HTTP + SSE
      ▼
Python 桥接服务                         host/bridge/bridge.py
      │  USB-CDC 串口 115200，文本行协议
      ▼
XIAO ESP32 固件 (PlatformIO)            firmware/
      │  I2C (0x7F，25 MHz EXTCLK) → Grove 16-Channel PWM Driver (PCA9685)
      │  50 Hz 舵机式 PWM（544 us = 关，2400 us = 开）
      ▼
CH0+CH1 (P1+P2) = 吸盘（气泵）×2      CH2+CH3 (P3+P4) = 电磁阀 ×2
```

---

## 一、硬件清单 (BOM)

| 部件 | 型号 / 链接 | 说明 |
|---|---|---|
| **主控板** | [Seeed Studio XIAO ESP32 家族](https://wiki.seeedstudio.com/SeeedStudio_XIAO_Series_Introduction/) | 支持 `xiao_esp32c3`（默认）、`xiao_esp32s3`、`xiao_esp32c6` |
| **PWM 驱动板** | [Grove - 16-Channel PWM Driver (PCA9685)](https://www.seeedstudio.com/Grove-16-Channel-PWM-Driver-PCA9685.html)（[Wiki](https://wiki.seeedstudio.com/Grove-16-Channel_PWM_Driver-PCA9685/)） | Grove I2C，出厂默认地址 `0x7F`，板载 25 MHz `EXTCLK` 晶振 |
| **执行器** | 吸盘（气泵）×2 + 放气电磁阀 ×2 | 支持 50 Hz 舵机 PWM（`servo`）或满占空比开关（`digital`） |
| **外部电源** | 独立直流电源（常见 300 mA ~ 1 A+） | **必须与 XIAO / PCA9685 共地**，严禁从开发板或 USB 取电 |
| **机械臂（可选）** | [reBot Arm (reBot-DevArm)](https://github.com/Seeed-Projects/reBot-DevArm) | 可直接搭配作为末端电子吸盘控制器 |

---

## 二、接线

1. **I2C**：通过 Grove I2C（`SDA` / `SCL` / `3V3` / `GND`，XIAO ESP32C3/S3 对应 `D4/D5`）直连。模块默认地址为 `0x7F` 且带 25 MHz `EXTCLK` 晶振（通用无晶振 `0x40` 模块请修改 [firmware/include/config.h](firmware/include/config.h) 或传编译宏 `-DPCA9685_I2C_ADDR=0x40 -DPCA9685_USE_EXTCLK=0`）。
2. **通道映射**（单一配置源：[firmware/include/config.h](firmware/include/config.h)；板载丝印 `P1~P16` 对应软件通道 `CH0~CH15`）：

| 软件通道（板载丝印） | 接到 | 信号（`servo` 模式） |
|---|---|---|
| **CH0（`P1`）** | 吸盘 1 — **吸（气泵 1）** | `2400 us` = 吸，`544 us` = 停 |
| **CH1（`P2`）** | 吸盘 2 — **吸（气泵 2）** | 与 `CH0` 同步 |
| **CH2（`P3`）** | 吸盘 1 — **放（电磁阀 1）** | `2400 us` = 放气，`544 us` = 关 |
| **CH3（`P4`）** | 吸盘 2 — **放（电磁阀 2）** | 与 `CH2` 同步 |
| **GND** | 外部电源负极 | **必须共地** |

> **接线防踩坑（按「吸 / 放」分组，不要按「吸盘 1 / 2」成对插）**：两路气泵插 **`P1 + P2`**，两路电磁阀插 **`P3 + P4`**。若把电磁阀插进 `P2`，点「吸取」时会同时抽气和漏气。
>
> **3 针排针与供电**：靠板边 `P1~P16` = **PWM 信号**、中间 = `5V`（蓝色 `Power In` 外接电源）、靠内 = `GND`。若执行器自带供电，只接 **信号 + GND**，不要把两路 5V 并在一起；严禁从 XIAO 或 USB 取电。

接完线后建议逐路点动核对：

```bash
uv run sucker jog P1 1500   # 吸盘 1 气泵
uv run sucker jog P2 1500   # 吸盘 2 气泵
uv run sucker jog V1 1500   # 吸盘 1 电磁阀
uv run sucker jog V2 1500   # 吸盘 2 电磁阀
```

---

## 三、快速开始

项目提供跨平台统一 CLI `sucker`（Linux / macOS / Windows 通用）；仓库内直接用 `uv run sucker ...`，如需全局命令可执行一次 `uv tool install -e .`。

### 1. 环境准备

- 安装 **[uv](https://docs.astral.sh/uv/getting-started/installation/)**（自动管理 Python 依赖，并通过 `uvx` 按需运行 PlatformIO）。
- **Linux 串口权限**：将当前用户加入串口组后重新登录：
  ```bash
  sudo usermod -aG dialout "$USER"   # Debian / Ubuntu
  # sudo usermod -aG uucp "$USER"    # Arch Linux
  ```

### 2. 编译、烧录与串口监视

[firmware/platformio.ini](firmware/platformio.ini) 支持 `-e` 切换板型：`xiao_esp32c3`（默认）、`xiao_esp32s3`、`xiao_esp32c6`。

```bash
uv run sucker build                      # 仅编译（默认 xiao_esp32c3）
uv run sucker flash                      # 编译并烧录，自动探测串口
uv run sucker flash -e xiao_esp32s3      # 指定板型（-p 可指定串口）
uv run sucker monitor                    # 打开 115200 串口监视器（Ctrl+C 退出）
```

### 3. 启动 Web 服务与查看状态

```bash
uv run sucker web --open                 # 前台启动 Web 桥接（默认开放局域网/NetBird，--no-lan 仅本机）
```

浏览器打开 **http://127.0.0.1:8787**（`Ctrl+C` 停止并自动关闭全部输出）。常用控制台命令：

```bash
uv run sucker ports                      # 列出候选串口
uv run sucker status                     # 查看吸盘/电磁阀/连接状态（优先走 Web API，否则直连串口）
uv run sucker status --watch             # 持续刷新状态（Ctrl+C 退出）
uv run sucker pick / drop / stop         # 终端快捷吸取 / 放下 / 急停
uv run sucker --help                     # 查看全部子命令与参数
```

- **网页快捷键**：`空格` 吸取、`回车` 放下、`Esc` 急停。

---

## 四、安全机制

- **上电与退出清零**：固件在初始化串口前即把 PCA9685 全部 16 路置为硬件关断；`Ctrl+C` 退出服务前会自动下发 `STOP`。
- **看门狗保护**：桥接服务每 1.5 秒发送心跳，主机断连或崩溃时固件在超时后自主全关（非 `0` 下限 `6000` ms）。
- **独立供电**：气泵与电磁阀必须使用独立直流电源并与主控共地。

---

## 五、串口协议

`115200 8N1`，`\n` 结尾，不区分大小写，返回单行 JSON。

| 命令 | 说明 |
|---|---|
| `PICK [ms]` | 两路气泵开启；`ms > 0` 到点自动关，缺省用 `pick_ms`（`0` = 保持到 `DROP`） |
| `DROP [ms]` | 关泵并脉冲开启两路电磁阀放料 |
| `STOP` / `OFF` | 全部通道立即关闭 |
| `TEST P1\|P2\|V1\|V2 [ms]` | 单路点动核对接线（上限 `10000` ms） |
| `SET pick_ms N` | 设置吸取保持时长（`0` = 保持到 `DROP`） |
| `SET drop_ms N` | 设置放气脉冲时长（默认 `800` ms） |
| `SET watchdog N` | 设置看门狗超时（`0` = 关闭，`1..5999` 自动抬到 `6000`） |
| `MODE servo\|digital` | 切换输出模式 |
| `STATUS` | 返回当前状态 JSON |
| `PING` | 心跳，回复 `PONG` |

---

## 六、测试

```bash
# 无硬件单元测试（固件 + Python 桥接）
uvx --from platformio pio test -d firmware -e native
uv run -m unittest discover -s tests/unit -v

# 真机串口与看门狗压测
uv run tests/hil/serial_test.py --seq
uv run tests/hil/serial_test.py --stress 40

# 浏览器端到端验证（需服务运行并连接硬件）
uv run tests/e2e/ui_test.py
```

---

## 七、目录结构

```text
Electronic-Sucker/
├── pyproject.toml                  uv 项目与依赖配置
├── uv.lock                         锁定依赖版本
├── firmware/                       PlatformIO 固件工程（XIAO ESP32 + PCA9685）
│   ├── platformio.ini              环境：xiao_esp32c3 / xiao_esp32s3 / xiao_esp32c6 / native
│   ├── include/
│   │   ├── config.h                I2C 地址、脉宽、通道映射与默认参数
│   │   └── output_driver.h         输出驱动抽象接口
│   ├── lib/sucker_core/            纯 C++ 状态机、看门狗与串口协议
│   ├── src/
│   │   ├── main.cpp                USB-CDC 主循环
│   │   └── pca9685_driver.h/.cpp   PCA9685 I2C 驱动
│   └── test/test_controller/       native 单元测试
├── host/
│   ├── cli.py                      Typer 跨平台统一控制台入口（sucker）
│   ├── bridge/bridge.py            串口桥接服务 + HTTP/SSE 接口
│   └── web/index.html              单文件控制网页
├── tests/
│   ├── unit/test_bridge.py         桥接服务单元测试
│   ├── unit/test_cli.py            CLI 单元测试
│   ├── hil/serial_test.py          真机串口与看门狗压测
│   └── e2e/ui_test.py              浏览器端到端测试
├── docs/
│   └── architecture.md             架构设计、协议说明与缺陷记录
├── README.md
├── README_zh.md
└── LICENSE
```

---

## 维护与贡献

- **所属团队**：Seeed Solution
- **维护者 (Maintainer)**：[@love4yzp](https://github.com/love4yzp)
- **贡献者 (Contributors)**：[@love4yzp](https://github.com/love4yzp)、[@Allenkzl](https://github.com/Allenkzl)、[@suharvest](https://github.com/suharvest)

## 许可

[MIT License](LICENSE) © 2026 Seeed Studio (Seeed Solution)
