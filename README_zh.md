<div align="center">

# Electronic Sucker（智能真空末端执行器固件）

**基于 Seeed Studio XIAO ESP32 + Grove PCA9685 的纯 ESP-IDF、协议优先多区电子吸盘与电磁阀固件**

[English](README.md) · [简体中文](README_zh.md)

</div>

---

直接通过 **USB-CDC**、**板载 UART (`D6/D7`)**、**Wi-Fi WebSocket** 或 **Wi-Fi HTTP REST** 控制双区（可扩展至 8 区）真空吸盘与放气电磁阀——**无宿主机桥接进程、无语言绑定 SDK、无内置控制面板**。可直接作为 **[reBot Arm](https://github.com/Seeed-Projects/reBot-DevArm)**、`reCamera`、PLC 或任意自动化脚本的独立末端执行器。

> 📘 上下游对接协议规范：**[docs/protocol.md](docs/protocol.md)**  
> 🏗️ 固件架构、FreeRTOS 并发模型与安全防线：**[docs/architecture.md](docs/architecture.md)**

```text
任意上位机（机械臂 / reCamera / PLC / 脚本 / 自建监控页）
      │  USB-CDC · 板载 UART1 (D6/D7) · Wi-Fi WebSocket (/ws) · HTTP REST (/api/v1/*)
      ▼
XIAO ESP32 固件（原生 ESP-IDF v5.5+）                firmware/
      │  I2C 400kHz (0x7F，25 MHz EXTCLK) → Grove 16-Channel PWM Driver (PCA9685)
      │  50 Hz 舵机式 PWM（544 us = 关，2400 us = 开）或数字满占空比开关
      ▼
Zone 1：CH0(P1) 气泵1 · CH2(P3) 电磁阀1     Zone 2：CH1(P2) 气泵2 · CH3(P4) 电磁阀2
```

---

## 一、硬件清单 (BOM)

| 部件 | 型号 / 链接 | 说明 |
|---|---|---|
| **主控板** | [Seeed Studio XIAO ESP32 系列](https://wiki.seeedstudio.com/SeeedStudio_XIAO_Series_Introduction/) | 统一 ESP-IDF v5.5+：`esp32s3`（推荐主力）、`esp32c3`、`esp32c6` |
| **PWM 驱动板** | [Grove - 16-Channel PWM Driver (PCA9685)](https://www.seeedstudio.com/Grove-16-Channel-PWM-Driver-PCA9685.html) | Grove I2C，默认地址 `0x7F`，板载 25 MHz `EXTCLK` 晶振 |
| **执行器** | 吸盘（气泵）×2 + 放气电磁阀 ×2 | 支持 50 Hz 舵机 PWM（`servo`）或开关电平（`digital`） |
| **外部电源** | 独立直流电源（300 mA ~ 1 A+） | **必须与主控共地**，严禁从 XIAO 或 USB 给气泵/电磁阀供电 |

> **无线天线提醒**：`XIAO ESP32C3` 与 `XIAO ESP32S3` 使用 Wi-Fi 时**必须接上外置 U.FL 贴片天线**；`XIAO ESP32C6` 固件启动时自动初始化板载陶瓷天线 RF 开关（`GPIO3/GPIO14`）。

---

## 二、接线

1. **I2C**：XIAO ESP32 通过 Grove I2C（`D4/D5`，即 `SDA`/`SCL`/`3V3`/`GND`）连接 Grove PCA9685。
2. **可选板载 UART1（有线直连 `reCamera` 等主控）**：`D6 (TX)` / `D7 (RX，已开内部上拉)` / `GND`，`115200 8N1`。
3. **PCA9685 通道映射**（单一配置源：[firmware/components/sucker_core/include/sucker/config.h](firmware/components/sucker_core/include/sucker/config.h)）：

| 软件通道（丝印） | 分区 | 接到 | `servo` 信号 |
|---|---|---|---|
| **CH0（`P1`）** | Zone 1 | 吸盘 1 — **气泵 1** | `2400 us` = 吸，`544 us` = 停 |
| **CH1（`P2`）** | Zone 2 | 吸盘 2 — **气泵 2** | `2400 us` = 吸，`544 us` = 停 |
| **CH2（`P3`）** | Zone 1 | 吸盘 1 — **电磁阀 1** | `2400 us` = 放气，`544 us` = 关 |
| **CH3（`P4`）** | Zone 2 | 吸盘 2 — **电磁阀 2** | `2400 us` = 放气，`544 us` = 关 |
| **GND** | 公共 | 外部电源负极 | **必须共地** |

接完线后逐路点动核对：

```bash
uv run sucker jog P1 1500
uv run sucker jog P2 1500
uv run sucker jog V1 1500
uv run sucker jog V2 1500
```

---

## 三、快速开始

### 1. 环境准备
- 安装 **[ESP-IDF v5.5+](https://docs.espressif.com/projects/esp-idf/zh_CN/stable/esp32/get-started/)**（设置 `IDF_PATH` 或安装于 `~/esp/esp-idf-v5.5.4`）。
- 安装 **[uv](https://docs.astral.sh/uv/getting-started/installation/)** 运行 `sucker` CLI 与测试。
- *（可选）本地默认 Wi-Fi 凭证*：复制 [firmware/sdkconfig.local.defaults.example](firmware/sdkconfig.local.defaults.example) 为 `firmware/sdkconfig.local.defaults`（已在 `.gitignore` 忽略，绝不入库）。

### 2. 编译与烧录固件

```bash
uv run sucker build -t esp32s3                       # 编译 XIAO ESP32S3（默认）
uv run sucker build -t esp32c3 -t esp32s3 -t esp32c6 # 一次编译全系三个板型
uv run sucker flash -t esp32c3 [-p /dev/ttyACM0]     # 编译并烧录
uv run sucker monitor                                # 实时查看纯净 JSON 协议流
```

### 3. 三种 Wi-Fi 配网方式
1. **AP 热点配网（`192.168.4.1`）**：未配网或开机 10 秒连不上路由器时，自动开启 `Sucker-<MAC后4位>`，手机连上打开 `http://192.168.4.1`（支持 Captive Portal 弹窗）保存 SSID 与密码。
2. **长按板载 `BOOT` 键 3 秒**：立即急停全部泵阀、清空 NVS Wi-Fi 凭证并切入 AP 配网热点。
3. **有线串口直配**：
   ```bash
   uv run sucker wifi "MyRouterSSID" "MyPassword" --hostname sucker-01
   uv run sucker wifi --reset
   ```

### 4. 命令行与协议直连调试

- **WebSocket 角色（80 端口）**：默认 `ws://<ip>/ws` 为只读 **`view`（最多 3 路，允许 `status` 与 `stop` 急停）**；操控请连 **`ws://<ip>/ws?role=control`**（唯一独占，加 `&force=1` 强行接管）。WS `control` 在线时，HTTP 写操作返回 `409 control_busy`（`status` 和 `stop` 永远放行）。

```bash
# CLI（默认走 USB 串口；传 --host <IP 或 sucker-xxxx.local> 走 Wi-Fi HTTP）
uv run sucker status
uv run sucker status --host 10.8.0.137 --json
uv run sucker pick 0 --ch 1 --host 10.8.0.137    # 仅 Zone 1 持续吸取
uv run sucker drop 800 --ch 1 --host 10.8.0.137  # 仅 Zone 1 放气 800 ms
uv run sucker stop --host 10.8.0.137

# 直接用 curl 对接开放 REST API
curl -s http://sucker-xxxx.local/api/v1/status
curl -s -X POST http://sucker-xxxx.local/api/v1/pick -d '{"ch":1,"ms":2000}'
```

---

## 四、测试与验证

```bash
# 无硬件单元测试（纯 C++17 sucker_core + Python CLI）
uv run sucker test-core
uv run -m unittest discover -s tests/unit -v

# 真机全链路 HIL 压测（USB 40 轮 + HTTP 15 连发无泄漏 + WS 40 轮 + 看门狗防伪喂狗实测）
uv run tests/hil/device_test.py --all
```

---

## 维护与许可

- **所属团队**：Seeed Solution · **维护者**：[@love4yzp](https://github.com/love4yzp)
- [MIT License](LICENSE) © 2026 Seeed Studio (Seeed Solution)
