# Electronic-Sucker 通信协议规范（v1 / 固件 v3.0）

本文面向需要直接控制或监控 Electronic-Sucker（XIAO ESP32 智能真空末端执行器）的上游系统——包括机械臂工控机、`reCamera`、PLC、Python/C++ 脚本或自建 Web 监控界面。

**零私有 SDK、零宿主机桥接进程**：四条传输通道共享同一套命令与状态 JSON 契约。

---

## 1. 传输通道总览

| 通道 | 地址 / 参数 | 推荐场景 | 喂看门狗规则 |
|---|---|---|---|
| **USB-CDC** | USB Serial/JTAG，单行 `\n` 结尾 | **有线机械臂 / 工控机首选**、首次配网、调试 | 仅合法控制/保活命令喂狗 |
| **板载 UART (`UART1`)** | `D6(TX)` / `D7(RX)`，`115200 8N1`，`\n` 结尾 | **嵌入式主控（如 `reCamera`）三线直连首选** | 仅合法控制/保活命令喂狗 |
| **Wi-Fi WebSocket** | `ws://<ip 或 <hostname>.local>/ws` | 无线实时联控、实时状态订阅 | 仅发送控制/`ping` 时喂狗；只连不发不喂狗 |
| **Wi-Fi HTTP REST** | `http://<ip 或 <hostname>.local>/api/v1/*`（含 `CORS: *`） | `curl` / 脚本 / 第三方状态监控页 | **`GET /api/v1/status` 绝不喂狗** |

> **安全铁律（防伪喂狗）**：任何只读状态查询（`GET /api/v1/status`、`{"cmd":"status"}`、`STATUS`）以及解析失败的畸形输入，**均不会刷新固件看门狗**。外部监控页可以任意频率轮询状态，不会掩盖主控程序宕机。

---

## 2. 指令契约（四端同构）

- **USB / UART1 / WebSocket**：发送单行 JSON（最大 255 字节，以 `\n` 结尾；WebSocket 发单帧 Text）。请求可选携带 `"id"`（整数或字符串），固件**单播**回传原样 `"id"` 便于异步对齐。
- **HTTP REST**：`POST /api/v1/<cmd>`，Body 为去掉 `"cmd"` 后的同一份 JSON（空 Body 或 `{}` 取默认值）；查询状态用 `GET /api/v1/status`。
- **串口纯文本简写**：USB 与 UART1 同步兼容人工盲敲简写命令（不区分大小写）。

| `cmd` | HTTP 路径 | JSON 参数 | 文本简写 | 行为说明 |
|---|---|---|---|---|
| `pick` | `POST /api/v1/pick` | `{"ch"?: "all"\|1\|2, "ms"?: uint}` | `PICK[1\|2] [ms]` | **先关对应区电磁阀，再开气泵**。省略 `ms` 用默认 `pick_ms`；显式 `"ms":0` 强制持续保持到 `drop` |
| `drop` | `POST /api/v1/drop` | `{"ch"?: "all"\|1\|2, "ms"?: uint}` | `DROP[1\|2] [ms]` | **先停对应区气泵，再开电磁阀脉冲**。省略 `ms` 用默认 `drop_ms`（最小 1 ms） |
| `stop` | `POST /api/v1/stop` | `{}` | `STOP` / `OFF` | 全部通道立刻急停并取消全部定时器 |
| `test` | `POST /api/v1/test` | `{"target": "P1"\|"P2"\|"V1"\|"V2", "ms"?: uint}` | `TEST P1 800` | 单路隔离点动（先全停其余通道，默认 `800 ms`，上限 `10000 ms`） |
| `status` | `GET /api/v1/status` | `{}` | `STATUS` | 立即单播返回完整 `state` JSON（**不喂看门狗**） |
| `ping` | `POST /api/v1/ping` | `{}` | `PING` | 刷新看门狗计时（JSON 返回 `{"ok":"ping","up":...}`，文本返回 `PONG`） |
| `config` | `POST /api/v1/config` | `{"pick_ms"?, "drop_ms"?, "watchdog_ms"?, "mode"?: "servo"\|"digital"}` | `SET <k> <v>` / `MODE <m>` | 局部更新配置并自动脏检查写入 NVS；`watchdog_ms` 非 0 值强制钳位 `>= 6000` |
| `wifi` | `POST /api/v1/wifi` | `{"action"?: "set"\|"reset", "ssid"?, "password"?, "hostname"?}` | `WIFI <ssid> [pass]` / `WIFI RESET` | 写入 NVS 并异步切网，或清空凭证切入 AP 配网态（`Sucker-XXXX` / `192.168.4.1`） |

---

## 3. 回包（单播）与事件（广播）

### 3.1 指令确认与错误回包（仅返回给发起方通道）

```json
{"id": 1, "ok": "pick", "ch": 1}
{"id": 2, "ok": "ping", "up": 54216}
{"id": 3, "err": "invalid_channel", "detail": "ch must be 'all' or 1..N"}
```

常见错误码：`invalid_json`、`missing_cmd`、`unknown_command`、`invalid_channel`、`invalid_target`、`invalid_param`、`line_too_long`、`queue_full`、`timeout`。

### 3.2 全量状态报文（`status` 单播返回，状态变化时全局广播）

```json
{
  "ev": "state",
  "device_id": "sucker-d6a8",
  "fw": "sucker-3.0",
  "board": "XIAO-ESP32C3",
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
    "ssid": "Factory-WiFi",
    "ip": "192.168.10.25",
    "rssi": -54,
    "mdns": "sucker-d6a8.local",
    "ws_clients": 1
  },
  "up": 54216
}
```

> **字段说明**：
> - `pump` / `valve`：`0` 关、`1` 开，下标 `0` 对应 Zone 1（`P1`/`V1`），下标 `1` 对应 Zone 2（`P2`/`V2`）。
> - `test`：正常态为 `"-"`；单路点动测试期间为 `"P1"` / `"P2"` / `"V1"` / `"V2"`，此时 `pump`/`valve` 数组保持 `[0, 0]`。
> - `sensor`：远期负压传感器预留字段，未接传感器时固定为 `present: false, vacuum_kpa: null, gripped: null`。

### 3.3 系统广播事件

```json
{"ev": "watchdog"}
{"ev": "wifi_reset"}
```

---

## 4. Wi-Fi 配网与重置（三种方式）

1. **AP 热点配网（`192.168.4.1`）**：未配置 Wi-Fi 或开机 10 秒连不上已存路由器时，设备自动开启热点 `Sucker-<MAC后4位>`，手机/电脑连上后访问 `http://192.168.4.1`（支持 Captive Portal 自动弹出）填写 SSID 与密码即可保存连接。
2. **长按板载 `BOOT` 键 3 秒**：立即急停全部泵阀、清空 NVS Wi-Fi 凭证并切入 AP 配网热点（同时广播 `{"ev":"wifi_reset"}`）。
3. **有线串口直配**：通过 USB 或 UART1 发送 `WIFI <ssid> <password>` 或 `{"cmd":"wifi","ssid":"...","password":"..."}`。

---

## 5. 快速接入示例

### 5.1 `curl`（HTTP REST）

```bash
# 查状态（不喂看门狗）
curl -s http://sucker-d6a8.local/api/v1/status

# 仅吸取 Zone 1（持续保持），并定时续租
curl -s -X POST http://sucker-d6a8.local/api/v1/pick -d '{"ch":1,"ms":0}'
curl -s -X POST http://sucker-d6a8.local/api/v1/ping

# 仅释放 Zone 1（放气 800 ms）
curl -s -X POST http://sucker-d6a8.local/api/v1/drop -d '{"ch":1,"ms":800}'

# 急停
curl -s -X POST http://sucker-d6a8.local/api/v1/stop
```

### 5.2 Python（有线串口 5 行接入）

```python
import json, serial

with serial.Serial("/dev/ttyACM0", 115200, timeout=1) as ser:
    ser.write((json.dumps({"id": 1, "cmd": "pick", "ch": "all", "ms": 2000}) + "\n").encode())
    print(ser.readline().decode().strip())
```

### 5.3 看门狗续租建议

- 启用定时吸取（`ms > 0` 且 `< watchdog_ms`）时，无需额外心跳；
- 启用持续吸取（`ms = 0`）且 `watchdog_ms > 0`（默认 `15000 ms`，安全下限 `6000 ms`）时，控制端应每 `1.5s ~ 3s` 发送一次 `ping` 保活；控制端异常退出后，固件在超时后自动急停保护气泵。
