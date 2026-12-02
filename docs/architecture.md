# Electronic-Sucker v3.0 — 系统架构与安全设计文档

> 基于 Seeed Studio XIAO ESP32（C3 / S3 / C6）与 Grove 16-Channel PWM Driver (PCA9685) 的纯 **ESP-IDF v5.5+**、协议优先（Protocol-First）多区真空末端执行器固件架构。

| | |
|---|---|
| 所属团队 | Seeed Solution |
| 硬件 | Seeed Studio XIAO ESP32（C3 / S3 / C6）+ Grove 16-Channel PWM Driver (PCA9685, `0x7F`, 25 MHz `EXTCLK`) + 双区气泵与电磁阀 |
| 固件框架 | 原生 **ESP-IDF v5.5+**（CMake + `idf.py` + `Kconfig`），零 Arduino / 第三方 Arduino 库依赖 |
| 接入协议 | 四端同构 JSON（USB Serial/JTAG、板载 UART1、Wi-Fi WebSocket、Wi-Fi HTTP REST），详见 [docs/protocol.md](protocol.md) |
| 研发工具链 | Python 3.10+（`uv` 管理 `typer` + `pyserial`，入口 `uv run sucker`）+ 宿主机 CMake/CTest |

---

## 1. 系统定位与总体拓扑

本项目聚焦于**独立运行的 XIAO ESP32 固件与开放通信协议**——不依赖宿主机常驻桥接进程，不内置前端控制面板。外部机械臂工控机、`reCamera`、PLC、脚本或第三方自建状态监控页直接按 [docs/protocol.md](protocol.md) 接入。

```text
  有线工控机 / CLI        ──(USB Serial/JTAG, 10ms 写超时)──┐
  嵌入式主控 (reCamera)   ──(板载 UART1 D6/D7, RX 上拉)    ──┼──▶  FreeRTOS cmdQueue
  无线联控 / 第三方看板   ──(Wi-Fi HTTP /api/v1/* & /ws)   ──┘           │
                                                                         ▼
                                                    ┌──────────────────────────────────┐
                                                    │  Control Task (高优先级 prio=10)  │
                                                    │  唯一独占 sucker_core + PCA9685   │
                                                    │  单播 ACK · 广播 state/watchdog   │
                                                    └────────────────┬─────────────────┘
                                                                     │ I2C 400kHz (0x7F, 25MHz EXTCLK)
                                                                     ▼
                                                    Grove PCA9685 (50Hz 舵机式 PWM / Digital)
                                                    ├─ Zone 1: CH0(P1) 气泵1 · CH2(P3) 电磁阀1
                                                    └─ Zone 2: CH1(P2) 气泵2 · CH3(P4) 电磁阀2
```

---

## 2. 硬件层与板级映射

### 2.1 XIAO 全系 GPIO 与硬件差异（单一配置源：`firmware/sdkconfig.defaults.<target>` + `Kconfig.projbuild`）

| 硬件资源 | `XIAO ESP32C3` | `XIAO ESP32S3`（推荐主力） | `XIAO ESP32C6` | 说明 |
|---|---|---|---|---|
| **核心 / RAM** | 单核 RISC-V / 400 KB | 双核 Xtensa / 512 KB | 单核 RISC-V / 512 KB | 三目标共享同一份 ESP-IDF 源码 |
| **Grove I2C** | `SDA=GPIO6, SCL=GPIO7` | `SDA=GPIO5, SCL=GPIO6` | `SDA=GPIO22, SCL=GPIO23` | 接 Grove PCA9685 (`0x7F`) |
| **板载 UART1 (`D6/D7`)** | `TX=GPIO21, RX=GPIO20` | `TX=GPIO43, RX=GPIO44` | `TX=GPIO16, RX=GPIO17` | `RX` 强制 `GPIO_PULLUP_ONLY` 防悬空杂波 |
| **USB 通道** | 原生 USB Serial/JTAG | 原生 USB Serial/JTAG | 原生 USB Serial/JTAG | 独立于 UART1，不占 TinyUSB RAM |
| **重置键 (`BOOT`)** | `GPIO9`（低有效） | `GPIO0`（低有效） | `GPIO9`（低有效） | 启动后复用为长按 3s Wi-Fi 重置键 |
| **用户 LED** | 无（`-1`） | `GPIO21`（低亮） | `GPIO15`（低亮） | 任意气泵开启时点亮 |
| **Wi-Fi 天线** | **必须接外置 U.FL 天线** | **必须接外置 U.FL 天线** | 板载陶瓷（`GPIO3=0, GPIO14=0`） | C6 在 `board_init()` 中显式初始化 RF 开关 |

### 2.2 PCA9685 通道映射与接线（单一配置源：[firmware/components/sucker_core/include/sucker/config.h](file:///home/spencer/Projects/Electronic-Sucker/firmware/components/sucker_core/include/sucker/config.h)）

| 软件通道（Grove 丝印） | 所属分区 | 接到 | `servo` 模式信号 |
|---|---|---|---|
| **CH0（`P1`）** | Zone 1 | 吸盘 1 — **气泵 1** | `2400 us` = 开，`544 us` = 关 |
| **CH1（`P2`）** | Zone 2 | 吸盘 2 — **气泵 2** | `2400 us` = 开，`544 us` = 关 |
| **CH2（`P3`）** | Zone 1 | 吸盘 1 — **电磁阀 1** | `2400 us` = 进气放料，`544 us` = 关 |
| **CH3（`P4`）** | Zone 2 | 吸盘 2 — **电磁阀 2** | `2400 us` = 进气放料，`544 us` = 关 |
| **GND** | 公共 | 外部电源负极 | **必须共地** |

> **按功能分组接线**：两路气泵接 `P1/P2`，两路电磁阀接 `P3/P4`，与 v2.0 硬件接线完全兼容。支持通过 `"ch": "all" | 1 | 2` 同步或分区独立控制。
> **供电要求**：气泵/电磁阀必须由独立外部直流电源供电（严禁从 XIAO 5V/USB 取电）；Wi-Fi TX 峰值电流叠加感性启动浪涌时，建议在 XIAO 5V 供电端并联 ≥ 470 uF 电解 + 0.1 uF 陶瓷退耦电容防欠压复位（Brownout）。

---

## 3. 固件分层设计

```text
firmware/
├── CMakeLists.txt & partitions.csv           # 4 MB 兼容分区表（nvs 24KB + factory 3MB）
├── sdkconfig.defaults                        # 公共默认：HTTPD_WS=y、关闭串口日志污染、1000 Hz FreeRTOS
├── sdkconfig.defaults.{esp32c3,s3,c6}        # 三板型硬件引脚与 WS 并发上限预设
├── sdkconfig.local.defaults.example          # 本地私有 Wi-Fi 默认凭证模板（真实 .local.defaults 已 gitignore）
├── components/
│   ├── sucker_core/                          # 纯 C++17 核心（零 ESP-IDF 依赖、零堆分配、100% 宿主机单测）
│   │   ├── controller.{h,cpp}                # 多区独立互锁/计时、看门狗、单路点动、NVS 脏检查、传感器预留
│   │   └── protocol.{h,cpp}                  # 四端同构 JSON + 文本兼容解析器、单播 ACK / 广播 Event
│   └── pca9685/                              # 原生 driver/i2c_master 驱动（上电单字节 FULL-OFF + 25MHz EXTCLK）
├── main/
│   ├── app_main.cpp                          # 启动顺序编排 + 高优先级 Control Task
│   ├── board.{h,cpp}                         # LED、BOOT 键 3s 长按去抖、C6 RF 开关、MAC 派生 ID
│   ├── nvs_store.{h,cpp}                     # 参数与 Wi-Fi 凭证 NVS 持久化（含 cleared 防重置回退标记）
│   ├── serial_io.{h,cpp}                     # USB Serial/JTAG (10ms 写超时) + UART1 (RX 上拉)
│   ├── net_manager.{h,cpp}                   # STA / AP / APSTA 状态机 + WIFI_PS_NONE + mDNS + 空闲防踢线
│   ├── captive_dns.{h,cpp}                   # 仅 AP 态运行的 UDP:53 Captive Portal DNS 劫持
│   └── http_server.{h,cpp}                   # 原生 esp_http_server：/api/v1/* 同步 RPC + /ws + AP 态 1KB 配网页
└── host_test/                                # 宿主机 CMake + CTest（-Wall -Wextra -Werror -Wpedantic）
```

---

## 4. 六条核心安全防线

1. **上电第一行硬件清零**：`app_main()` 在初始化串口和 Wi-Fi 之前先调用 `g_ctrl.begin()`，通过 I2C 直接单字节写 PCA9685 `ALLLED_ON_H=0x00`、`ALLLED_OFF_H=0x10`（不依赖 `MODE1.AI`），彻底消除 MCU 复位后的残留输出窗口。
2. **单任务独占 I2C + HTTP 引用计数同步 RPC**：USB、UART1、HTTP、WebSocket 全部只向 `cmdQueue` 投递 `CmdRequest`；仅高优先级 `Control Task` 独占访问 `Controller` 与 `Pca9685Driver`。HTTP 请求通过堆分配、自旋锁引用计数的 `HttpReplyCtx` 等待真实执行结果（典型 < 2 ms，超时 500 ms 返回 `503`），既绝不返回假 `200`，又彻底杜绝超时后栈帧 UAF。
3. **看门狗防下溢 + 只读查询绝不喂狗**：
   - `Control Task` 严格遵守「排空队列 → 采样 `now = board_now_ms()` → `int32_t` 有符号时间差比较」；
   - 看门狗非 0 值经 `Controller::clampWatchdog()` 强制钳位 `>= 6000 ms`（NVS 启动恢复时二次校验）；
   - `GET /api/v1/status`、`{"cmd":"status"}`、`STATUS` 以及畸形/非法指令**绝不调用 `touch()`**，防止外部监控看板轮询掩盖控制端宕机。
4. **串口协议流零污染 & 防拔线阻塞**：`sdkconfig.defaults` 关闭控制台与启动日志向串口输出，确保 USB Serial/JTAG 与 UART1 仅有纯净 JSON/协议行；USB 写固定 `10 ms` 超时；行缓冲 `256 B` 溢出时丢弃至行尾并回 `{"err":"line_too_long"}`。
5. **Wi-Fi 配网三板斧与 AP 防踢线**：
   - 无凭证进纯 `AP`（`Sucker-<MAC后4位>` / `192.168.4.1` + Captive Portal DNS + ~1 KB 配网表单）；
   - 有凭证但 10 s 连不上自动进 `AP+STA` 救援模式；**仅当 `ap_clients == 0` 且 `!ctrl.anyOutputActive()` 时**才每 30 s 后台重连 STA 或收敛回纯 STA，绝不在工作中踢线；
   - 长按 `BOOT` 键 3 s 先 `stop()` 全停泵阀，再写 NVS `cleared=1`（防止重启回退编译期默认 SSID）并拉起 AP 热点；
   - STA 连上后调用 `esp_wifi_set_ps(WIFI_PS_NONE)` 消除省电抖动。
6. **WS 角色隔离与并发限流 + Flash 写保护**：
   - WebSocket 区分 **`control`（严格 1 路，支持 `?role=control&force=1` 抢占）** 与 **`view`（默认角色，锁定最多 3 路，允许 `status` 与 `stop` 急停，拒绝其余写命令与 `ping`）**；
   - `view` 满 3 路时仅淘汰最旧 `view`，绝不淘汰 `control`；`esp_http_server` 开启 TCP Keepalive 自动回收断网僵尸连接；
   - WS `control` 在线时，HTTP 写接口返回 `409 Conflict`（`GET /api/v1/status` 与 `POST /api/v1/stop` 永远放行）；
   - NVS 写入前做值比对，未变更不擦写 Flash；私有默认 Wi-Fi 凭证仅通过 `.gitignore` 忽略的 `firmware/sdkconfig.local.defaults` 本地注入。

---

## 5. 关键缺陷与工程教训记录

1. **看门狗无符号下溢**：`now` 必须在消费完命令后采样，且使用 `static_cast<int32_t>(now - lastCmdAt_)` 比较，避免跨毫秒下溢误触发（由 `host_test` 与 `device_test.py` 40 轮压测守卫）。
2. **测试断言误报**：状态报文自带 `"watchdog_ms"` 字段，断言看门狗触发必须精确匹配 `"ev":"watchdog"`。
3. **`esp_http_server` 自定义 `close_fn` 导致 socket 泄漏**：在 `httpd_config_t` 设置自定义 `close_fn` 后，ESP-IDF 不再自动关闭底层 fd；回调内必须显式调用 `close(sockfd)`，否则连续 7 次 HTTP 短连接后耗尽连接池触发 `Connection reset by peer`（由 `tests/hil/device_test.py` 15 次连续短连接回归测试守卫）。
4. **纯 ESP-IDF 下 XIAO UART0 控制台冲突**：XIAO C3/S3/C6 的 `D6/D7` 同时是默认 `UART0` 引脚；必须设 `CONFIG_ESP_CONSOLE_NONE=y` 避免启动日志同时污染 USB Serial/JTAG 与外接 `UART1`。
5. **WebSocket 超长帧未排空 RX 缓冲触发 TCP RST**：当 `pkt.len >= SERIAL_LINE_BUF_LEN` 时，若未排空内核接收缓冲即发错并 `close(sockfd)`，LwIP 会发出 `RST` 冲掉刚发出的 `{"err":"line_too_long"}` 帧；必须先非阻塞 `recv(..., MSG_DONTWAIT)` 抽干残留字节，再发送错误帧与标准 WS Close `1009` 后断开（由 `tests/hil/device_test.py --ws-roles` 守卫）。

---

## 6. 测试与验证体系

| 层级 | 命令 | 覆盖范围 |
|---|---|---|
| 宿主机核心单测 | `uv run sucker test-core` | 分区互锁、独立定时、`ms` 省略 vs `0`、`status`/非法输入不喂狗、看门狗下溢/回绕、NVS 脏检查、单播/广播隔离、JSON 边界与转义、传感器预留 |
| CLI 单元测试 | `uv run -m unittest discover -s tests/unit -v` | `idf.py` 多目标构建与本地覆盖注入、目标别名校验、HTTP/串口控制与配网、错误退出码 |
| 全板型固件编译 | `uv run sucker build -t esp32c3 -t esp32s3 -t esp32c6` | C3 / S3 / C6 三目标零错误编译与 Flash/RAM 水位核验 |
| 真机 HIL 压测 | `uv run tests/hil/device_test.py --all` | USB 40 轮压测 + HTTP 15 连发无泄漏回归 + WS 40 轮双向压测 + 真机只读轮询不喂狗 6 s 自动停泵实测 |

---

## 7. 演进规划指针

- v3.0 架构迁移提案与里程碑记录见 [docs/plans/2026-12-01-v3-espidf-refactor.md](plans/2026-12-01-v3-espidf-refactor.md)。
- 远期储备：负压传感器物理闭环（复用已预留的 `sensor` 字段）、末端机械法兰 `STEP/STL` 归档。

*文档随代码一同维护；改动行为时请同步更新本文档与 [docs/protocol.md](protocol.md)。*
