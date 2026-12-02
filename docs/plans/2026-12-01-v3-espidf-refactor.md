# Electronic-Sucker v3.0 重构提案（纯 ESP-IDF · Protocol-First 智能真空末端执行器）

> **文档性质**：架构演进提案与实施进展记录（记录文档，**不代表当前仓库已落地的代码现状**；当前已落地架构以 [docs/architecture.md](../architecture.md) 为准）。
> **创建日期**：2026-12-01
> **目标版本**：`v3.0`
> **当前状态**：`Implemented`（Milestone 1~4 已全部落地，三板型编译、宿主机单测、CLI 单测与真机 HIL 全链路通过）

## 进展总览

| 里程碑 | 内容 | 状态 |
|---|---|---|
| Milestone 1 | 纯 C++17 `sucker_core` 多区/JSON 升级 + 宿主机 CMake 单测 | ✅ 已完成 |
| Milestone 2 | 纯 ESP-IDF v5.5 基础固件（PCA9685 + NVS + USB-CDC + UART1 + `BOOT` 键） | ✅ 已完成 |
| Milestone 3 | Wi-Fi 配网三板斧 + 原生 `esp_http_server` (HTTP REST + WebSocket) | ✅ 已完成 |
| Milestone 4 | 宿主机清理（移除 `bridge.py` / `host/web/` / PlatformIO）与 `docs/protocol.md` 成册 | ✅ 已完成 |

---

## 1. 重构目标与核心定位

### 1.1 一句话定位
打造一款 **纯 ESP-IDF（v5.5+）驱动、协议优先（Protocol-First）、去宿主机中间商** 的通用机械臂真空末端执行器固件（Smart Vacuum EOAT）。

**核心交付物就是 XIAO ESP32 固件与开放通信协议**——不内置控制面板网页，不做语言绑定 SDK，不养宿主机常驻桥接进程。任何上位机（机械臂工控机、`reCamera`、PLC、Python/C++ 脚本，或用户自建的状态监控页）直接按开放协议接入。

### 1.2 四条架构铁律
1. **彻底告别 Arduino，全板型统一原生 ESP-IDF v5.5+**：
   - 消灭旧版 `xiao_esp32c3/s3`（Arduino 2.x）与 `xiao_esp32c6`（Arduino 3.x）的双框架分裂；
   - 全面采用 ESP-IDF 原生组件：`esp_http_server`（内置 WebSocket）、`cJSON`、`nvs_flash`、`driver/i2c_master`、`driver/usb_serial_jtag`、`driver/uart`、`esp_wifi`、`espressif/mdns`，**零第三方 Arduino 库依赖**（连 `Adafruit_PWMServoDriver` 一并替换为轻量原生 I2C 驱动）。
2. **彻底砍掉宿主机 `bridge.py` 与内置控制前端**：
   - 删除 `host/bridge/`、`host/web/`、`tests/e2e/ui_test.py`；
   - 固件里**仅在 AP 配网模式下**提供一个内联的 ~1 KB 极简配网表单（`http://192.168.4.1`，只填 SSID / 密码 / 主机名，不做设备控制 UI，无需打包脚本）；
   - `host/cli.py` 瘦身为纯研发与装机工具（编译 / 烧录 / 监视 / 串口配网 / 命令行快捷调试）。
3. **物理安全与协议契约 100% 收敛在固件内**：
   - 上电第一行硬件清零 PCA9685、多通道分区互锁、放气脉冲、看门狗、NVS 持久化配置全部在固件闭环；
   - **只读接口绝不喂看门狗**（防止外部状态监控页轮询掩盖主控宕机）。
4. **负压传感器留作 Backlog（不阻塞主干，协议先行预留字段）**：
   - 主干重构零新增硬件依赖，但在 `state` JSON 中提前固定 `sensor` 字段结构，后续加装负压传感器时不破坏协议兼容性。

---

## 2. 现状与目标态对比

| 维度 | 现状（v2.0） | 目标态（v3.0） |
|---|---|---|
| **固件框架** | PlatformIO + Arduino（C3/S3 走 2.x，C6 走 3.x，双栈分裂） | **原生 ESP-IDF v5.5+（CMake + `idf.py`）**，C3 / S3 / C6 统一一套 API 与构建体系 |
| **运行拓扑** | `客户端 → Python bridge.py → USB 串口 → ESP32` | `任意客户端 ──(USB / 板载 UART / Wi-Fi WS / HTTP REST)──▶ ESP32` |
| **依赖库** | `Adafruit_PWMServoDriver` + Python `bridge.py` + `host/web/` | **纯 ESP-IDF 内置组件 + `espressif/mdns`**，原生 150 行 PCA9685 驱动 |
| **参数持久化** | 宿主机 `~/.config/.../settings.json`，每次串口握手重下发 | **ESP32 片上 NVS**（带写入前脏检查，避免磨损 Flash） |
| **通道控制粒度** | 2 泵 + 2 阀绑死同步（`PICK` / `DROP` 全局动作） | **按 Zone 独立控制**（`"ch": "all" \| 1 \| 2`，可扩展至 8 组） |
| **通信协议** | 串口文本 + `bridge.py` 私有 REST/SSE 两套方言 | **USB / UART / WebSocket / HTTP REST 四端同构 JSON 契约**（串口保留简写兼容） |
| **串口缓冲** | `64 B`（承载 JSON 或长 Wi-Fi 密码会溢出） | 扩容至 **`256 B`**，USB 走硬件 `USB Serial/JTAG`（10 ms 写超时防阻塞） |
| **Wi-Fi 配网** | 无网络能力 | **三板斧**：AP 热点（`192.168.4.1` Captive Portal）+ 长按 `BOOT` 键 3s 重置 + 有线串口直配 |
| **宿主机单测** | PlatformIO `native` 环境 | **原生 CMake + CTest（纯 C++17 `sucker_core` + Unity）**，0 硬件秒跑 |

---

## 3. 目标目录结构

```text
Electronic-Sucker/
├── firmware/                                 # 原生 ESP-IDF v5.5+ 工程（唯一核心交付物）
│   ├── CMakeLists.txt                        # ESP-IDF 顶层工程定义
│   ├── sdkconfig.defaults                    # 公共默认配置（HTTPD_WS=y、日志不污染 USB-CDC、Wi-Fi 调优等）
│   ├── sdkconfig.defaults.esp32c3            # XIAO ESP32C3 板级预设（GPIO、WS 上限 2、无用户 LED）
│   ├── sdkconfig.defaults.esp32s3            # XIAO ESP32S3 板级预设（推荐主力：双核、WS 上限 4、GPIO21 LED）
│   ├── sdkconfig.defaults.esp32c6            # XIAO ESP32C6 板级预设（GPIO、RF 开关初始化、GPIO15 LED）
│   ├── sdkconfig.local.defaults.example      # 本地私有 Wi-Fi / AP 默认凭证模板（仅占位符，入库）
│   ├── sdkconfig.local.defaults              # [gitignore，不入库] 本地私有默认 Wi-Fi / AP 凭证覆盖
│   ├── components/
│   │   ├── sucker_core/                      # 纯 C++17 业务核心（零 ESP-IDF 依赖，100% 宿主机 CMake 单测）
│   │   │   ├── CMakeLists.txt                # 同时兼容 ESP-IDF component 与宿主机独立 CMake
│   │   │   ├── include/sucker/
│   │   │   │   ├── config.h                  # 通道映射、默认时序、看门狗下限、缓冲尺寸
│   │   │   │   ├── output_driver.h           # 输出驱动抽象接口（供宿主机 mock）
│   │   │   │   ├── config_store.h            # 持久化抽象接口（供宿主机 mock）
│   │   │   │   ├── controller.h              # 多区独立互锁、计时、看门狗、单路测试、传感器预留
│   │   │   │   └── protocol.h                # 同构单行 JSON 解析 + 文本简写兼容 + 序列化（支持单播/广播）
│   │   │   └── src/
│   │   │       ├── controller.cpp
│   │   │       └── protocol.cpp
│   │   └── pca9685/                          # 纯 ESP-IDF `driver/i2c_master` PCA9685 驱动（~150 行）
│   │       ├── CMakeLists.txt
│   │       ├── include/pca9685_driver.h
│   │       └── src/pca9685_driver.cpp        # 上电单字节 FULL-OFF -> 25MHz EXTCLK -> 50Hz PWM / FULL-ON/OFF
│   ├── main/
│   │   ├── CMakeLists.txt
│   │   ├── Kconfig.projbuild                 # 统一板级引脚、PCA9685、UART1、BOOT 键、Wi-Fi 默认项配置
│   │   ├── idf_component.yml                 # 官方托管组件依赖（espressif/mdns）
│   │   ├── app_main.cpp                      # 上电第一行关 PCA9685 -> 启动 Control Task / USB / UART / Net
│   │   ├── board.h / board.cpp               # 板级初始化（含 C6 RF 天线开关、BOOT 键 3s 长按检测、状态 LED）
│   │   ├── nvs_store.h / nvs_store.cpp       # ESP-IDF `nvs_flash` 持久化（参数 + Wi-Fi 凭证，写前脏检查）
│   │   ├── serial_io.h / serial_io.cpp       # USB Serial/JTAG + UART1（D6/D7 上拉）双串口收发任务
│   │   ├── net_manager.h / net_manager.cpp   # STA/AP/APSTA 非阻塞状态机 + mDNS + 空闲重连防踢线
│   │   ├── captive_dns.h / captive_dns.cpp   # 轻量 UDP:53 DNS 劫持（仅 AP 配网态运行，退出即销毁）
│   │   └── http_server.h / http_server.cpp   # 原生 `esp_http_server`：/api/v1/* + /ws + AP 态极简 1KB 配网页
│   └── host_test/                            # 宿主机 CMake + CTest 单元测试（直接测试 sucker_core）
│       ├── CMakeLists.txt
│       └── test_controller.cpp
│
├── host/                                     # 极简 Python 研发/装机 CLI（彻底移除 host/bridge/ 与 host/web/）
│   ├── __init__.py
│   └── cli.py                                # `uv run sucker`: build / flash / monitor / ports / wifi / status / pick / drop / stop / jog
│
├── tests/
│   ├── unit/
│   │   └── test_cli.py                       # CLI 单测（移除旧 test_bridge.py）
│   └── hil/
│       └── device_test.py                    # 硬件在环测试：USB 串口 + Wi-Fi HTTP/WS 40 轮看门狗压测
│
└── docs/
    ├── architecture.md                       # 唯一现状架构文档（随落地同步更新，不带日期）
    ├── protocol.md                           # [新增] 独立、可直接发给上下游对接的《通信协议规范 v1》
    └── plans/
        └── 2026-12-01-v3-espidf-refactor.md  # 本文（设计提案与实施进展记录）
```

---

## 4. XIAO 全系板级硬件映射（纯 ESP-IDF 核对）

| 硬件资源 | `XIAO ESP32C3` | `XIAO ESP32S3`（**主力推荐**） | `XIAO ESP32C6` | 关键说明 |
|---|---|---|---|---|
| **核心 / RAM** | 单核 RISC-V / 400 KB | **双核 Xtensa / 512 KB (+PSRAM)** | 单核 RISC-V / 512 KB | 跑 Wi-Fi + HTTP + WS 优先选 S3 |
| **I2C (Grove)** | `SDA=GPIO6`, `SCL=GPIO7` | `SDA=GPIO5`, `SCL=GPIO6` | `SDA=GPIO22`, `SCL=GPIO23` | 接 Grove PCA9685 (`0x7F`, 25 MHz `EXTCLK`) |
| **UART1 (`D6/D7`)** | `TX=GPIO21`, `RX=GPIO20` | `TX=GPIO43`, `RX=GPIO44` | `TX=GPIO16`, `RX=GPIO17` | `RX` 强制开 `GPIO_PULLUP_ONLY` 防悬空杂波 |
| **USB 通信** | 原生 USB Serial/JTAG | 原生 USB Serial/JTAG | 原生 USB Serial/JTAG | 10 ms 写超时；日志不得污染协议流 |
| **重置按键 (`BOOT`)** | `GPIO9`（低有效） | `GPIO0`（低有效） | `GPIO9`（低有效） | XIAO 无独立 User Button，启动后复用 `BOOT` 键 |
| **用户 LED** | **无**（仅充电红灯） | `GPIO21`（低电平亮） | `GPIO15`（低电平亮） | C3 无 LED 时靠串口事件与 AP 热点提示 |
| **Wi-Fi 天线** | **必须接外置 U.FL 天线** | **必须接外置 U.FL 天线** | 板载陶瓷（`GPIO3=LOW, GPIO14=LOW`） | C6 在纯 ESP-IDF 下必须显式初始化 RF 开关引脚 |

> **硬件供电与物理提醒**：独立供电盒中，Wi-Fi TX 峰值电流（300~500 mA）与气泵/电磁阀感性启动浪涌叠加可能触发 ESP32 欠压复位（Brownout）；5V 外部电源须留足电流余量并在 XIAO 供电端加装退耦电容（建议 ≥ 470 uF 电解 + 0.1 uF 陶瓷），且气泵电源与 XIAO 必须共地但不要从 XIAO 5V 引脚反拉大电流。

---

## 5. 统一通信协议规范（v1 草案）

### 5.1 接入通道定位与保活规则

| 通道 | 端点 / 参数 | 定位 | 喂看门狗规则 |
|---|---|---|---|
| **USB-CDC（USB Serial/JTAG）** | 单行 JSON / 文本，`\n` 结尾 | **有线机械臂 / 工控机首选**、配网、装机调试 | 仅合法控制/保活命令喂狗 |
| **板载 UART (`UART1`)** | `D6(TX)/D7(RX)`，`115200 8N1` | **嵌入式主控（如 `reCamera`）三线直连首选** | 仅合法控制/保活命令喂狗（杂波/错误行绝不喂狗） |
| **Wi-Fi WebSocket** | `ws://<ip 或 sucker-xxxx.local>/ws` | 无线实时联控、第三方监控界面订阅实时推送 | 仅发送 `pick`/`drop`/`test`/`ping` 时喂狗；只连不发不喂狗 |
| **Wi-Fi HTTP REST** | `http://<ip 或 sucker-xxxx.local>/api/v1/*` | 外部脚本 / `curl` / 第三方网页查状态与单次触发（带 `CORS: *`） | **`GET /api/v1/status` 绝不喂狗**；持续吸取需显式 `POST /api/v1/ping` 续租 |

> **核心安全铁律（防伪喂狗）**：任何只读状态查询（`GET /api/v1/status`、串口 `STATUS`、WebSocket 被动订阅）**永远不刷新 `lastCmdAt`**。这样用户自建任何监控看板每秒轮询状态，都不会掩盖真正控制机械臂的上位机宕机。

### 5.2 指令契约（四端同构）

- **串口 / WebSocket**：单行 JSON，如 `{"id":1,"cmd":"pick","ch":1}`；若带 `"id"`，**回包定向单播给发起通道**并原样回传 `"id"`。
- **HTTP REST**：`POST /api/v1/<cmd>`，Body 为去掉 `"cmd"` 后的同一份 JSON（空 Body 取默认值）；`GET /api/v1/status` 查状态。
- **串口纯文本简写兼容**：保留 `PICK [ms]`、`DROP [ms]`、`STOP`、`TEST P1 800`、`STATUS`、`PING`、`SET ...`、`MODE ...`，新增 `PICK1`/`PICK2`、`DROP1`/`DROP2`、`WIFI <ssid> [password]`、`WIFI RESET`。

| `cmd` | HTTP 路径 | 参数 Schema | 行为与边界说明 |
|---|---|---|---|
| `pick` | `POST /api/v1/pick` | `{"ch": "all"\|1\|2, "ms"?: uint}` | 先关对应区电磁阀，再开对应区气泵。**省略 `ms` 使用 NVS 默认 `pick_ms`；显式传 `"ms": 0` 强制持续保持到 `drop`** |
| `drop` | `POST /api/v1/drop` | `{"ch": "all"\|1\|2, "ms"?: uint}` | 先关对应区气泵，再开对应区电磁阀脉冲（省略 `ms` 用默认 `drop_ms`） |
| `stop` | `POST /api/v1/stop` | `{}` | 全部通道立刻急停并取消所有定时器 |
| `test` | `POST /api/v1/test` | `{"target": "P1"\|"P2"\|"V1"\|"V2", "ms"?: uint}` | 单路隔离点动（自动先停其余通道，上限 `10000 ms`；期间 `pump`/`valve` 数组保持 `0`，由 `"test":"P1"` 标明） |
| `status` | `GET /api/v1/status` | — | 立即返回全量 `state` JSON（**不喂看门狗**） |
| `ping` | `POST /api/v1/ping` | `{}` | 刷新固件看门狗计时，返回 `{"ok":"ping","up":12345}` |
| `config` | `POST /api/v1/config` | `{"pick_ms"?, "drop_ms"?, "watchdog_ms"?, "mode"?: "servo"\|"digital"}` | 局部更新参数并脏检查写 NVS（`watchdog_ms` 非 0 值强制钳位 `>= 6000`） |
| `wifi` | `POST /api/v1/wifi` | `{"action"?: "set"\|"reset", "ssid"?, "password"?, "hostname"?}` | 写入 NVS 并异步切网（或 `reset` 清空凭证切入 AP 配网态），绝不阻塞控制循环 |

### 5.3 回包（单播）与事件（广播）

1. **指令回包（仅回给发起方通道）**：
   ```json
   {"id": 1, "ok": "pick", "ch": "all"}
   {"id": 2, "err": "invalid_channel", "detail": "ch must be 'all', 1, or 2"}
   ```
2. **全量状态报文（`GET /api/v1/status` 返回，或状态变化时向 USB / UART1 / 所有已连 WS 广播）**：
   ```json
   {
     "ev": "state",
     "device_id": "sucker-a1b2",
     "fw": "sucker-3.0",
     "board": "XIAO-ESP32S3",
     "driver_ready": true,
     "pump": [1, 0],
     "valve": [0, 0],
     "test": "-",
     "sensor": {
       "present": false,
       "vacuum_kpa": null,
       "gripped": null
     },
     "config": {
       "pick_ms": 0,
       "drop_ms": 800,
       "watchdog_ms": 15000,
       "mode": "servo"
     },
     "net": {
       "mode": "sta",
       "ssid": "Factory-Cell-01",
       "ip": "192.168.10.25",
       "rssi": -54,
       "mdns": "sucker-a1b2.local",
       "ws_clients": 1
     },
     "up": 54216
   }
   ```
3. **系统事件（广播，保留唯一标识兼容测试断言）**：
   ```json
   {"ev": "watchdog"}
   {"ev": "wifi_reset"}
   ```

---

## 6. 纯 ESP-IDF 并发与安全架构

### 6.1 FreeRTOS 任务与单线程 I2C 模型

```text
  [USB Serial/JTAG Task] ──┐
  [UART1 Reader Task]    ──┼──▶  cmdQueue (FreeRTOS Queue)
  [esp_http_server Task] ──┘         │  HTTP 请求附带 replySem 同步等待真实结果 (典型 <2ms, 超时 500ms)
                                     ▼
                    ┌────────────────────────────────────────┐
                    │   Control Task (高优先级 prio=10)       │
                    │   唯一允许访问 Controller 与 PCA9685    │
                    │   1. 排空 cmdQueue，执行并单播回包       │
                    │   2. 采样 now = esp_timer_ms() (必须在 1 后!)│
                    │   3. ctrl.tick(now) (int32_t 有符号差)  │
                    │   4. 轮询 BOOT 键 3s 长按防抖状态机     │
                    │   5. 若状态变化 -> 广播 state/watchdog  │
                    └────────────────────────────────────────┘
```

### 6.2 六条硬安全防线
1. **上电第一行硬件清零**：`app_main()` 第一条有效逻辑先初始化 I2C 并将 PCA9685 16 路全部单字节写入硬件 `FULL-OFF`（不依赖 `MODE1.AI`），之后再初始化 NVS、串口、Wi-Fi。
2. **I2C 总线单任务独占 + HTTP 同步真确认**：`esp_http_server` 运行在独立 `httpd` 任务中，收到请求后通过 `cmdQueue` + 信号量同步等待 Control Task 执行完毕再返回 HTTP 响应——既绝对防止多线程撞坏 I2C，又绝不返回未执行的“假 200”。
3. **看门狗防下溢 + 严禁只读喂狗**：沿用「先消费命令 → 后取 `now` → `int32_t` 有符号差值比较」防线；仅合法控制/保活命令刷新 `lastCmdAt`，`status` 与解析错误绝不喂狗。
4. **USB-CDC 防阻塞 & 日志零污染**：`usb_serial_jtag_write_bytes()` 固定 10 ms 超时防拔线拖死任务；生产配置关闭 `ESP_LOG` 向 USB Serial/JTAG 的输出，防止系统日志打断 JSON 行协议。
5. **Wi-Fi 低抖动 & AP 救援防踢线**：
   - STA 连上后强制 `esp_wifi_set_ps(WIFI_PS_NONE)` 消除 Modem-sleep 延迟尖峰；
   - NVS 无凭证 → 直接进 `AP` 热点（`192.168.4.1` + Captive Portal DNS + ~1 KB 配网表单）；
   - NVS 有凭证但 10s 连不上 → 进 `AP+STA` 救援模式；**仅当 `ap_clients == 0` 且所有泵阀均为关闭态时**，后台每 30s 尝试重连原路由器，连上后收敛回纯 STA 并销毁 DNS 任务，绝不在工作中踢线；
   - 长按 `BOOT` 键 3s → 先 `stopAll()` 再清 NVS Wi-Fi 凭证并切入 AP 配网态。
6. **并发限流与 Flash 保护**：WS 并发数按板型 Kconfig 限流（S3=4、C3=2，超限拒绝或踢最旧连接）；NVS 写入前比对旧值，未变化不写 Flash。

---

## 7. 分阶段实施路线

### Milestone 1：纯 C++17 `sucker_core` 升级 + 宿主机 CMake 单测（0 硬件依赖）
- 将 `sucker_core` 迁至 `firmware/components/sucker_core/`，支持多区独立互锁/脉冲、同构 JSON + 文本兼容解析（256 B）、`ms` 省略 vs `0` 区分、单播 ACK / 广播 Event 抽象、`status` 不喂狗、`ConfigStore` 抽象；
- 建立 `firmware/host_test/`（CMake + CTest + Unity），补齐分区互锁、JSON 边界、`status` 不喂狗、看门狗下溢/回绕、NVS 脏检查全套单测并全部通过。

### Milestone 2：纯 ESP-IDF 基础固件（PCA9685 + NVS + USB-CDC + UART1 + `BOOT` 键）
- 搭建 `firmware/` 原生 ESP-IDF v5.5 工程（`CMakeLists.txt`、`Kconfig.projbuild`、`sdkconfig.defaults` 及 `c3/s3/c6` 三份预设）；
- 实现原生 `pca9685`（`driver/i2c_master`）、`nvs_store`、`board`（含 C6 RF 开关与 `BOOT` 3s 长按）、`serial_io`（USB Serial/JTAG + UART1 上拉）与 `Control Task`；
- 验证 `esp32c3` / `esp32s3` / `esp32c6` 三目标全部编译通过，实机通过 USB 串口 40 轮压测（`"ev":"watchdog"` 次数为 0）。

### Milestone 3：Wi-Fi 配网三板斧 + `esp_http_server` (HTTP REST + WebSocket)
- 实现 `net_manager`（STA / AP / APSTA + `WIFI_PS_NONE` + mDNS + 防踢线空闲重连）、`captive_dns`（AP 态按需启停）；
- 实现 `http_server`（`/api/v1/*` 同步 RPC + `/ws` 双向协议 + AP 态内联 ~1 KB 配网表单）；
- 实机验证三种配网路径（AP `192.168.4.1`、长按 `BOOT` 3s 重置、USB `WIFI` 指令）+ Wi-Fi HTTP/WS 40 轮看门狗压测 + 拔网线/停心跳安全停泵实测。

### Milestone 4：宿主机清理与协议文档成册
- 删除旧 `firmware/platformio.ini`、`host/bridge/`、`host/web/`、`tests/unit/test_bridge.py`、`tests/e2e/ui_test.py`；
- 瘦身 `host/cli.py`：对接 `idf.py`（自动探测 `$IDF_PATH` / `~/esp/esp-idf-v5.5.4`）提供 `sucker build / flash / monitor / ports / wifi / status / pick / drop / stop / jog`；
- 编写独立对外文档 `docs/protocol.md`，同步更新 `docs/architecture.md`、`AGENTS.md`、`README.md`、`README_zh.md`。

---

## 8. 远期演进储备池（Backlog —— 暂不实施）

- **Backlog A：真空负压传感器闭环**（优先推荐作为 v3.1）：`XGZP6847D`（I2C `0x6D` 单主路）或 `XGZP6847A` × 2（ADC 双路独立），接入已预留的 `sensor` 字段，实现 5 态抓取闭环（`IDLE -> GRIPPING -> HOLDING -> LOST/MISS -> RELEASING`）与 `{"ev":"grip_lost","ch":1}` 告警。
- **Backlog B：末端结构件归档**：法兰转接件与快插气嘴安装座 `STEP / STL` 归档至 `hardware/`。

---

## 9. 已拍板决策

1. **本地默认 Wi-Fi / AP 凭证隔离（绝不明文入 GitHub）**：
   - 公开仓库中的 `Kconfig.projbuild` / `sdkconfig.defaults` 绝不包含任何私有 SSID 或明文密码，仅提交占位符模板 `firmware/sdkconfig.local.defaults.example`；
   - 本地私有默认凭证写在 `firmware/sdkconfig.local.defaults`（与生成的 `firmware/sdkconfig`、`firmware/sdkconfig.old`、`firmware/build*/` 一并纳入 `.gitignore`）；
   - 构建命令（`sucker build` / `idf.py`）自动检测本地 `sdkconfig.local.defaults` 并作为最后一层 `SDKCONFIG_DEFAULTS` 注入固件编译，零泄漏风险。
2. **旧版 `host/bridge/` 与 `host/web/` 清理时机**：保留至 Milestone 4，待新 ESP-IDF 固件全链路实机跑通后再统一删除。
