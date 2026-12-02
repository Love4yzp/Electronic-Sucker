# Electronic-Sucker 通信协议规范（v1.1 / 固件 v3.1）

本文面向需要直接控制或监控 Electronic-Sucker（XIAO ESP32 智能真空末端执行器）的上游系统——包括机械臂工控机、`reCamera`、PLC、Python/C++ 脚本或自建 Web 监控界面。

**零私有 SDK、零宿主机桥接进程**：四条传输通道共享同一套命令与状态 JSON 契约，HTTP 与 WebSocket 共用默认 **80 端口**。

---

## 1. 传输通道总览

| 通道 | 地址 / 参数 | 推荐场景 | 喂看门狗规则 |
|---|---|---|---|
| **USB-CDC** | USB Serial/JTAG，单行 `\n` 结尾 | **有线机械臂 / 工控机首选**、首次配网、调试 | 仅合法控制/保活命令喂狗 |
| **板载 UART (`UART1`)** | `D6(TX)` / `D7(RX)`，`115200 8N1`，`\n` 结尾 | **嵌入式主控（如 `reCamera`）三线直连首选** | 仅合法控制/保活命令喂狗 |
| **Wi-Fi WebSocket** | `ws://<ip>/ws?role=control\|view`（默认 `view`） | 无线实时联控（唯一 `control`）与多人状态订阅（最多 3 路 `view`） | 仅 `control` 发送控制/`ping` 时喂狗；`view` 绝不喂狗 |
| **Wi-Fi HTTP REST** | `http://<ip>/api/v1/*`（含 `CORS: *`） | `curl` / 脚本 / 第三方状态监控页 | **`GET /api/v1/status` 绝不喂狗** |

> **安全铁律（防伪喂狗）**：任何只读状态查询（`GET /api/v1/status`、`{"cmd":"status"}`、`STATUS`）、被角色拦截的写请求、以及解析失败的畸形输入，**均不会刷新固件看门狗**。外部监控页可以任意频率轮询或订阅，不会掩盖主控程序宕机。
>
> **物理边界提示**：当前未接负压传感器，`pump: [1, 0]` 表示控制器已输出吸气 PWM 信号（开环状态），不代表物理上已确认吸牢工件。

---

## 2. WebSocket 角色隔离与 HTTP 互斥规则

为避免多人/多端同时操控一台吸盘时互相打架，网络层采用 **「1 路独占 `control` + 最多 3 路只读 `view`」** 角色模型（无需认证配置）：

| 连接 / 接口 | 角色 | 允许的操作 | 并发与冲突行为 |
|---|---|---|---|
| `ws://<ip>/ws?role=control` | **唯一控制端** | 全部指令（`pick / drop / stop / test / config / wifi / ping / status`） | **严格 1 路**。已被占用时新连接收到 `{"err":"control_busy",...}` 并断开；追加 **`&force=1`** 可强行接管（旧连接收到 `{"ev":"control_preempted"}` 后关闭） |
| `ws://<ip>/ws` 或 `ws://<ip>/ws?role=view` | **只读观察端（默认）** | 被动接收全部广播 + `status` + **`stop`（急停永远放行）** | **最多 3 路**。满 3 路时仅淘汰最旧 `view`（发 `{"ev":"view_evicted"}` 后关闭），**绝不淘汰 `control`**；发 `pick / drop / test / ping / config / wifi` 返回 `{"err":"readonly_role"}` 且不喂狗 |
| HTTP `GET /` | 设备发现 | 返回 `device_id / fw / board / status / ws / ws_control / ws_view`（AP 态返回配网表单） | 永远放行 |
| HTTP `GET /api/v1/status` | 只读查询 | 返回全量 `state` JSON，绝不喂狗 | 永远放行 |
| HTTP `POST /api/v1/stop` | 全局急停 | 立即全停泵阀 | **永远放行**（即使 WS `control` 在线） |
| HTTP `POST /api/v1/{pick,drop,test,config,wifi,ping}` | HTTP 操控 | 无 WS `control` 在线时正常执行 | 当有 WS `control` 在线时返回 **`409 Conflict` `{"err":"control_busy"}`** |

- **连接首帧**：任何合法 WS 连接建立后会立即收到两帧：
  1. `{"ev":"welcome","role":"control"}` 或 `{"ev":"welcome","role":"view"}`
  2. 一帧完整 `{"ev":"state",...}`
- **死连接自动回收**：服务端开启 TCP Keepalive（约 14 秒无响应自动释放断网僵尸 `control` 槽位），必要时也可直接用 `?role=control&force=1` 立即接管。

---

## 3. 指令契约（四端同构）

- **USB / UART1 / WebSocket**：发送单行 JSON（最大 255 字节，串口以 `\n` 结尾；WS 发单帧 Text）。可选携带 `"id"`（整数或字符串），固件**单播**回传原样 `"id"`。
- **HTTP REST**：`POST /api/v1/<cmd>`，Body 为去掉 `"cmd"` 后的同一份 JSON（空 Body 或 `{}` 取默认值），返回精简确认 JSON（查询完整状态请调 `GET /api/v1/status`）。
- **串口纯文本简写**：USB 与 UART1 同步兼容人工盲敲简写命令（不区分大小写）。

| `cmd` | HTTP 路径 | JSON 参数 | 文本简写 | 行为说明 |
|---|---|---|---|---|
| `pick` | `POST /api/v1/pick` | `{"ch"?: "all"\|1\|2, "ms"?: uint}` | `PICK[1\|2] [ms]` | **先关对应区电磁阀，再开气泵**。省略 `ms` 用默认 `pick_ms`；显式 `"ms":0` 强制持续保持到 `drop` |
| `drop` | `POST /api/v1/drop` | `{"ch"?: "all"\|1\|2, "ms"?: uint}` | `DROP[1\|2] [ms]` | **先停对应区气泵，再开电磁阀脉冲**。省略 `ms` 用默认 `drop_ms`（最小 1 ms） |
| `stop` | `POST /api/v1/stop` | `{}` | `STOP` / `OFF` | 全部通道立刻急停并取消全部定时器（**所有角色永远放行**） |
| `test` | `POST /api/v1/test` | `{"target": "P1"\|"P2"\|"V1"\|"V2", "ms"?: uint}` | `TEST P1 800` | 单路隔离点动（先全停其余通道，默认 `800 ms`，上限 `10000 ms`） |
| `status` | `GET /api/v1/status` | `{}` | `STATUS` | 立即单播返回完整 `state` JSON（**不喂看门狗**） |
| `ping` | `POST /api/v1/ping` | `{}` | `PING` | 刷新看门狗计时（JSON 返回 `{"ok":"ping","up":...}`，文本返回 `PONG`） |
| `config` | `POST /api/v1/config` | `{"pick_ms"?, "drop_ms"?, "watchdog_ms"?, "mode"?: "servo"\|"digital"}` | `SET <k> <v>` / `MODE <m>` | 局部更新配置并脏检查写入 NVS；`watchdog_ms` 非 0 值强制钳位 `>= 6000` |
| `wifi` | `POST /api/v1/wifi` | `{"action"?: "set"\|"reset", "ssid"?, "password"?, "hostname"?}` | `WIFI <ssid> [pass]` / `WIFI RESET` | 写入 NVS 并异步切网，或清空凭证切入 AP 配网态（`Sucker-XXXX` / `192.168.4.1`） |

---

## 4. 回包、状态码与广播事件

### 4.1 HTTP 状态码与错误码

| HTTP 状态码 | 典型 `err` 值 | 含义 |
|---|---|---|
| `200` | — | 执行成功（`{"ok":...}` 或完整 `state` JSON） |
| `204` | — | CORS `OPTIONS` 预检成功 |
| `400` | `invalid_json` / `missing_cmd` / `invalid_channel` / `invalid_target` / `invalid_param` / `body_too_large` | 请求格式或参数非法 |
| `403` | `readonly_role` | WS `view` 角色尝试执行写命令或 `ping`（允许 `status` 与 `stop`） |
| `404` | `unknown_command` / `not_found` | 未知指令或路径 |
| `409` | `control_busy` | 已有 WS `control` 客户端在线（HTTP 写操作被拦截，或第二个 WS `control` 未带 `force=1`） |
| `503` | `queue_full` / `timeout` / `wifi_unavailable` | 控制队列满或内部超时 |

### 4.2 全量状态报文（`status` 单播返回，状态或 WS 角色变化时全局广播）

```json
{
  "ev": "state",
  "device_id": "sucker-d6a8",
  "fw": "sucker-3.1",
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
    "ip": "10.8.0.137",
    "rssi": -35,
    "mdns": "sucker-d6a8.local",
    "ws_control": true,
    "ws_views": 2,
    "ws_clients": 3
  },
  "up": 54216
}
```

### 4.3 系统事件

```json
{"ev": "welcome", "role": "control"}
{"ev": "watchdog"}
{"ev": "wifi_reset"}
{"ev": "control_preempted"}
{"ev": "view_evicted"}
```

---

## 5. Wi-Fi 配网与重置（三种方式）

1. **AP 热点配网（`192.168.4.1`）**：未配置 Wi-Fi 或开机 10 秒连不上已存路由器时，设备自动开启热点 `Sucker-<MAC后4位>`，连上后访问 `http://192.168.4.1`（支持 Captive Portal 弹窗）填写 SSID 与密码即可保存连接。
2. **长按板载 `BOOT` 键 3 秒**：立即急停全部泵阀、清空 NVS Wi-Fi 凭证并切入 AP 配网热点（同时广播 `{"ev":"wifi_reset"}`）。
3. **有线串口直配**：通过 USB 或 UART1 发送 `WIFI <ssid> <password>` 或 `{"cmd":"wifi","ssid":"...","password":"..."}`。

---

## 6. 快速接入示例

### 6.1 WebSocket（区分 `control` 与 `view`）

```js
// 操控端（唯一控制权；若旧连接异常占坑可追加 &force=1 抢占）
const ctrl = new WebSocket("ws://10.8.0.137/ws?role=control");
ctrl.onopen = () => ctrl.send(JSON.stringify({ id: 1, cmd: "pick", ch: 1, ms: 2000 }));

// 监控端（默认即 view，最多 3 路；只读收推送，紧急时仍可发 stop）
const view = new WebSocket("ws://10.8.0.137/ws");
view.onmessage = (e) => console.log(JSON.parse(e.data));
```

### 6.2 `curl`（HTTP REST，端口 80）

```bash
# 查状态（不喂看门狗；同时可确认 ws_control 是否被占用）
curl -s http://10.8.0.137/api/v1/status

# 无 WS control 在线时直接操控（否则返回 409 control_busy）
curl -s -X POST http://10.8.0.137/api/v1/pick -d '{"ch":1,"ms":2000}'
curl -s -X POST http://10.8.0.137/api/v1/drop -d '{"ch":1,"ms":800}'

# 急停（永远放行）
curl -s -X POST http://10.8.0.137/api/v1/stop
```

### 6.3 看门狗续租建议

- 定时吸取（`ms > 0` 且 `< watchdog_ms`）：无需额外心跳；
- 持续吸取（`ms = 0`）且 `watchdog_ms > 0`（默认 `15000 ms`，非 0 下限 `6000 ms`）：控制端每 `1.5s ~ 3s` 发一次 `ping` 保活；`view` 客户端不要发 `ping`（会被拒绝）。
