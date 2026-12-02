#!/usr/bin/env python3
"""
电子吸盘控制器 —— 串口桥接服务

   浏览器网页  <--HTTP/SSE-->  本服务  <--串口 115200-->  XIAO ESP32 (+ PCA9685)

只依赖 Python 标准库 + pyserial，不需要 npm、不需要编译。

用法:
    uv run host/bridge/bridge.py                  # 自动找串口，监听 127.0.0.1:8787
    uv run host/bridge/bridge.py --lan            # 开放局域网访问，横幅与网页列出所有可达地址
    uv run host/bridge/bridge.py --list           # 只列出候选串口
    uv run host/bridge/bridge.py --port /dev/ttyACM0
    uv run host/bridge/bridge.py --http-port 8787 --open

HTTP 接口（默认只绑定 127.0.0.1；--lan / --host 0.0.0.0 时开放局域网，接口无认证）:
    GET  /                      控制网页
    GET  /api/status            串口 + 设备实时状态
    GET  /api/events            SSE 实时事件流
    POST /api/pick              {"pick_ms": 0}      吸盘开，0 = 吸到点「放下」为止
    POST /api/drop              {"drop_ms": 800}    吸盘关 + 电磁阀脉冲放料
    POST /api/stop              四路全关（急停）
    POST /api/settings          {"pick_ms":0,"drop_ms":800,"watchdog":15000,"mode":"servo"}
"""

from __future__ import annotations

import argparse
import glob
import json
import os
import queue
import signal
import socket
import socketserver
import struct
import sys
import threading
import time
import webbrowser
from collections import deque
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

try:
    import serial
    from serial.tools import list_ports
except ImportError:  # pragma: no cover
    print("缺少 pyserial，请通过 uv 运行（会自动同步依赖）: uv run host/bridge/bridge.py", file=sys.stderr)
    raise SystemExit(2)

HOST_DIR = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
WEB_DIR = os.path.join(HOST_DIR, "web")


def default_settings_path() -> str:
    """默认把运行时配置写到用户配置目录，避免污染源码树。"""
    if sys.platform == "win32":
        base = os.environ.get("APPDATA") or os.path.expanduser("~")
    else:
        base = os.environ.get("XDG_CONFIG_HOME") or os.path.join(os.path.expanduser("~"), ".config")
    return os.path.join(base, "electronic-sucker", "settings.json")


SETTINGS_FILE = default_settings_path()


class QuietHTTPServer(ThreadingHTTPServer):
    """浏览器关闭页面或 SSE 断开时，客户端会直接 reset 连接。

    socketserver 默认把这类异常打成整段堆栈，属于纯噪音，这里静音处理。
    同时覆盖 server_bind() 跳过 HTTPServer 默认的 socket.getfqdn(host)：
    绑定 0.0.0.0（--lan）或局域网/NetBird IP 时，getfqdn 会触发反向 DNS（PTR）查询，
    在无 PTR 记录的网络环境下会阻塞 5 秒（glibc 默认 RES_TIMEOUT）。
    """

    def server_bind(self):
        socketserver.TCPServer.server_bind(self)
        host, port = self.server_address[:2]
        self.server_name = host or "0.0.0.0"
        self.server_port = port

    def handle_error(self, request, client_address):
        exc = sys.exc_info()[1]
        if isinstance(exc, (ConnectionResetError, BrokenPipeError, ConnectionAbortedError)):
            return
        super().handle_error(request, client_address)

BAUD = 115200
HEARTBEAT_SEC = 1.5        # 心跳间隔；必须远小于看门狗超时，否则会误触发
MIN_WATCHDOG_MS = 6000     # 看门狗安全下限：至少是心跳间隔的 4 倍，留足余量
READY_TIMEOUT_SEC = 4.0
RECONNECT_DELAY_SEC = 2.0
MAX_LOG = 60

DEFAULT_SETTINGS = {
    "pick_ms": 0,       # 0 = 一直吸到点「放下」
    "drop_ms": 800,     # 与厂家参考代码一致
    "watchdog": 15000,  # 毫秒；0 = 关闭
    "mode": "servo",    # servo | digital
}


def clamp_watchdog(value) -> int:
    """把看门狗限制在安全区间：0 表示关闭，否则不得低于 MIN_WATCHDOG_MS。

    看门狗必须显著大于心跳间隔，否则桥接服务正常工作时也会被误判为失联，
    导致气泵被莫名其妙地关掉。
    """
    v = max(0, int(value))
    if v == 0:
        return 0
    return max(MIN_WATCHDOG_MS, v)

PORT_PATTERNS = [
    "/dev/ttyACM*",            # Linux: XIAO ESP32 原生 USB-CDC
    "/dev/cu.usbmodem*",       # macOS: XIAO ESP32 原生 USB-CDC
    "/dev/ttyUSB*",            # Linux: USB-UART 桥接芯片
    "/dev/cu.wchusbserial*",   # macOS: CH340
    "/dev/cu.usbserial*",      # macOS: FTDI / CP210x
]
PORT_BLOCKLIST = ("Bluetooth", "debug-console", "wlan-debug")


# ============================== 局域网地址探测 ==============================

# Linux ioctl 请求码：读取网卡 IPv4（只读操作，无需特权）
SIOCGIFADDR = 0x8915
# 明显不会是「手机/其他电脑所在局域网」的虚拟网卡前缀
# （lo 回环 / docker 容器网桥 / veth 容器对端 / virbr 虚拟机网桥 / tun·tap·wg 隧道）
IFACE_BLOCKLIST = ("lo", "docker", "br-", "veth", "virbr", "tun", "tap", "wg")


def _is_lan_ipv4(ip: str) -> bool:
    """过滤回环 / 链路本地 / 通配地址，保留可被局域网设备访问的 IPv4。"""
    parts = ip.split(".")
    if len(parts) != 4 or not all(p.isdigit() and 0 <= int(p) <= 255 for p in parts):
        return False
    first, second = int(parts[0]), int(parts[1])
    if first in (0, 127):               # 通配 / 回环
        return False
    if first == 169 and second == 254:  # 链路本地
        return False
    return True


def _probe_default_route_ip() -> str | None:
    """UDP connect 探测默认路由出口 IP（UDP connect 不实际发包）。失败返回 None。"""
    for probe in ("8.8.8.8", "223.5.5.5", "1.1.1.1"):
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        try:
            s.connect((probe, 80))
            ip = s.getsockname()[0]
            if ip and not ip.startswith("127."):
                return ip
        except OSError:
            continue
        finally:
            s.close()
    return None


def _iface_ipv4_addresses() -> list[str]:
    """Linux：逐网卡 ioctl 读取 IPv4。其他平台或枚举失败时返回空列表。"""
    if sys.platform != "linux":
        return []
    try:
        import fcntl
        names = [name for _, name in socket.if_nameindex()]
    except (ImportError, OSError):
        return []
    found: list[str] = []
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    try:
        for name in names:
            if name.startswith(IFACE_BLOCKLIST):
                continue
            try:
                packed = struct.pack("256s", name.encode("utf-8")[:255])
                ip = socket.inet_ntoa(fcntl.ioctl(s.fileno(), SIOCGIFADDR, packed)[20:24])
                found.append(ip)
            except (OSError, struct.error):
                continue
    finally:
        s.close()
    return found


def _system_ipv4_candidates() -> list[str]:
    """尽力枚举本机 IPv4 候选。

    优先网卡 ioctl 枚举（带虚拟网卡屏蔽，最可靠）；枚举不可用时回退到
    默认路由探测 + 主机名解析（macOS / Windows 路径）。
    """
    cands = _iface_ipv4_addresses()
    if cands:
        return cands
    primary = _probe_default_route_ip()
    if primary:
        cands.append(primary)
    try:
        for info in socket.getaddrinfo(socket.gethostname(), None, socket.AF_INET):
            cands.append(info[4][0])
    except OSError:
        pass
    return cands


def local_ipv4_addresses() -> list[str]:
    """本机可被局域网访问的 IPv4，按展示顺序去重（网卡枚举结果优先）。"""
    try:
        candidates = _system_ipv4_candidates()
    except OSError:
        candidates = []
    ordered: list[str] = []
    for ip in candidates:
        if _is_lan_ipv4(ip) and ip not in ordered:
            ordered.append(ip)
    return ordered


def service_urls(host: str, http_port: int, lan_ips: list[str] | None = None) -> list[str]:
    """网页地址展示顺序：本机回环在前，局域网地址随后。

    只有通配（0.0.0.0）或绑定到具体非回环地址时才列出局域网地址；
    只绑 127.0.0.1 时局域网本来就不可达，列出来反而误导。
    """
    port = int(http_port)
    loopback = f"http://127.0.0.1:{port}/"
    if host in ("127.0.0.1", "localhost"):
        return [loopback]
    if host in ("0.0.0.0", "::"):  # IPv4/IPv6 通配绑定：所有网卡地址均可达
        ips = local_ipv4_addresses() if lan_ips is None else lan_ips
        urls = [loopback] + [f"http://{ip}:{port}/" for ip in ips]
    else:  # 绑定到具体地址：只有该地址与回环可达
        urls = [f"http://{host}:{port}/", loopback]
    ordered: list[str] = []
    for u in urls:
        if u not in ordered:
            ordered.append(u)
    return ordered


# ============================== 串口桥 ==============================

class SerialBridge:
    """串口连接 + 状态管理 + 事件广播。线程安全。"""

    def __init__(self, port: str | None, settings_file: str | None = None):
        self.forced_port = port
        self.settings_file = settings_file or SETTINGS_FILE
        self.ser: serial.Serial | None = None
        self.lock = threading.Lock()
        self.subscribers: set[queue.Queue] = set()
        self.subscribers_lock = threading.Lock()
        self.log: deque = deque(maxlen=MAX_LOG)
        self.settings = dict(DEFAULT_SETTINGS)
        self._load_settings()

        self.state = {
            "port": port,
            "connected": False,
            "ready": False,
            "pump": 0,
            "valve": 0,
            "last_error": None,
            "last_seen": 0.0,
            "server_time": time.time(),
        }
        self.state.update(self.settings)
        self.http_urls: list[str] = []  # 由 main() 启动时填充；/api/status 与网页展示用
        self.lan_open = False           # 是否绑定了非回环地址（局域网开放）
        self._stop = threading.Event()

    # ---------------- 事件广播 ----------------

    def emit(self, kind: str, text: str, level: str = "info"):
        ev = {"t": time.time(), "kind": kind, "level": level, "text": text}
        self.log.append(ev)
        payload = json.dumps({"type": "log", "event": ev}, ensure_ascii=False)
        with self.subscribers_lock:
            subs = list(self.subscribers)
        for q in subs:
            try:
                q.put_nowait(payload)
            except queue.Full:
                pass

    def broadcast_state(self):
        payload = json.dumps({"type": "state", "state": self.snapshot()}, ensure_ascii=False)
        with self.subscribers_lock:
            subs = list(self.subscribers)
        for q in subs:
            try:
                q.put_nowait(payload)
            except queue.Full:
                pass

    def subscribe(self) -> queue.Queue:
        q: queue.Queue = queue.Queue(maxsize=256)
        with self.subscribers_lock:
            self.subscribers.add(q)
        return q

    def unsubscribe(self, q: queue.Queue):
        with self.subscribers_lock:
            self.subscribers.discard(q)

    # ---------------- 设置持久化 ----------------

    def _load_settings(self):
        try:
            with open(self.settings_file, "r", encoding="utf-8") as f:
                saved = json.load(f)
            for k in DEFAULT_SETTINGS:
                if k in saved:
                    self.settings[k] = saved[k]
        except (OSError, ValueError):
            pass
        self.settings["watchdog"] = clamp_watchdog(self.settings["watchdog"])

    def _save_settings(self):
        try:
            parent = os.path.dirname(os.path.abspath(self.settings_file))
            os.makedirs(parent, exist_ok=True)
            with open(self.settings_file, "w", encoding="utf-8") as f:
                json.dump(self.settings, f, ensure_ascii=False, indent=2)
        except OSError as e:
            self.emit("settings", f"设置保存失败: {e}", "warn")

    def snapshot(self) -> dict:
        s = dict(self.state)
        s.update(self.settings)
        s["server_time"] = time.time()
        s["stale"] = bool(
            s["connected"] and s["last_seen"] and (time.time() - s["last_seen"] > 5)
        )
        s["urls"] = list(self.http_urls)
        s["lan_open"] = bool(self.lan_open)
        return s

    # ---------------- 串口收发 ----------------

    def _send(self, line: str) -> bool:
        with self.lock:
            if not self.ser or not self.ser.is_open:
                return False
            try:
                self.ser.write((line + "\n").encode("ascii", "ignore"))
                self.ser.flush()
                return True
            except (serial.SerialException, OSError) as e:
                self.state["last_error"] = f"写入失败: {e}"
                self.emit("serial", f"写入失败: {e}", "error")
                return False

    def command(self, line: str) -> bool:
        ok = self._send(line)
        if not ok:
            self.emit("cmd", f"设备未连接，命令未发出: {line}", "warn")
        return ok

    def _push_settings(self):
        for k in ("pick_ms", "drop_ms", "watchdog"):
            self._send(f"SET {k} {int(self.settings[k])}")
            time.sleep(0.05)
        self._send(f"MODE {self.settings['mode']}")

    def _close(self, reason: str):
        with self.lock:
            if self.ser:
                try:
                    self.ser.close()
                except Exception:
                    pass
                self.ser = None
        if self.state["connected"]:
            self.emit("serial", f"串口已断开: {reason}", "warn")
        self.state.update(connected=False, ready=False, pump=0, valve=0)
        self.broadcast_state()

    def run(self):
        """串口主循环：连接 -> 读行 -> 心跳 -> 断线重连。"""
        while not self._stop.is_set():
            port = self.forced_port or find_port()

            if not port:
                msg = "没有找到可用的串口（请确认开发板已插好）"
                if self.state["last_error"] != msg:
                    self.emit("serial", msg, "error")
                self.state.update(connected=False, ready=False, last_error=msg, port=None)
                self.broadcast_state()
                self._stop.wait(RECONNECT_DELAY_SEC)
                continue

            try:
                ser = serial.Serial(port, BAUD, timeout=0.2, write_timeout=2)
            except (serial.SerialException, OSError) as e:
                hint = ""
                if "busy" in str(e).lower() or "permission" in str(e).lower():
                    hint = "（检查串口监视器 / pio device monitor 是否正占用端口，或当前用户是否在 uucp/dialout 组）"
                msg = f"打开 {port} 失败: {e}{hint}"
                if self.state["last_error"] != msg:
                    self.emit("serial", msg, "error")
                self.state.update(connected=False, ready=False, last_error=msg, port=port)
                self.broadcast_state()
                self._stop.wait(RECONNECT_DELAY_SEC)
                continue

            with self.lock:
                self.ser = ser
            self.state.update(port=port, connected=True, ready=False, last_error=None)
            self.emit("serial", f"已打开串口 {port} @ {BAUD}")
            self.broadcast_state()

            # 握手：部分开发板（如原生 USB-CDC）打开串口不会复位打印 READY，
            # 因此补发 PING，收到 READY 或 PONG 任一即视为就绪。
            deadline = time.time() + READY_TIMEOUT_SEC
            try:
                ser.write(b"PING\n")
                ser.flush()
            except (serial.SerialException, OSError):
                pass
            while time.time() < deadline and not self._stop.is_set():
                try:
                    raw = ser.readline()
                except (serial.SerialException, OSError):
                    raw = b""
                if raw:
                    text = raw.decode("utf-8", "replace").strip()
                    self.state["last_seen"] = time.time()
                    if text in ("READY", "PONG"):
                        self.state["ready"] = True
                        self.emit("serial", f"开发板就绪（握手 {text}）")
                        self.broadcast_state()
                        break
                    if text:
                        self._handle_line(text)
                time.sleep(0.05)

            if not self.state["ready"]:
                self.emit("serial", "握手超时：未收到 READY/PONG，仍继续尝试通信", "warn")

            # 把界面上保存的参数同步给固件
            self._push_settings()
            self._send("STATUS")

            last_hb = time.time()
            while not self._stop.is_set():
                try:
                    raw = ser.readline()
                except (serial.SerialException, OSError) as e:
                    self._close(f"读取异常: {e}")
                    break

                if raw:
                    self.state["last_seen"] = time.time()
                    self._handle_line(raw.decode("utf-8", "replace").strip())

                if time.time() - last_hb >= HEARTBEAT_SEC:
                    if not self._send("PING"):
                        self._close("心跳失败")
                        break
                    last_hb = time.time()

                if not ser.is_open:
                    self._close("端口被关闭")
                    break

            self._stop.wait(RECONNECT_DELAY_SEC)

        # 退出前断电
        self._send("STOP")
        self._close("服务退出")

    def _handle_line(self, text: str):
        if not text:
            return
        if text == "PONG":
            return
        if text == "READY":
            self.state["ready"] = True
            self.broadcast_state()
            return
        if not text.startswith("{"):
            self.emit("device", text)
            return

        try:
            msg = json.loads(text)
        except ValueError:
            self.emit("device", text)
            return

        if msg.get("ev") == "state":
            self.state.update(
                pump=int(msg.get("pump", 0)),
                valve=int(msg.get("valve", 0)),
                pick_ms=msg.get("pick_ms", self.settings["pick_ms"]),
                drop_ms=msg.get("drop_ms", self.settings["drop_ms"]),
                watchdog=msg.get("watchdog", self.settings["watchdog"]),
                mode=msg.get("mode", self.settings["mode"]),
            )
            self.settings.update(
                pick_ms=self.state["pick_ms"],
                drop_ms=self.state["drop_ms"],
                watchdog=self.state["watchdog"],
                mode=self.state["mode"],
            )
            self.broadcast_state()
        elif msg.get("ev") == "watchdog":
            self.emit("device", "看门狗触发：长时间无命令，已自动关闭全部输出", "warn")
        elif msg.get("ev") == "boot":
            board = msg.get("board")
            driver = msg.get("driver")
            extra = f" · {board} / {driver}" if (board or driver) else ""
            self.emit("device", f"固件启动 {msg.get('fw')}{extra}（吸盘 {msg.get('pump_pin')} / 电磁阀 {msg.get('valve_pin')}）")
        elif "ok" in msg:
            self.emit("device", f"设备确认 {msg['ok']}")
        elif "err" in msg:
            self.emit("device", f"设备报错: {msg['err']}", "error")


# ============================== 串口发现 ==============================

def candidate_ports() -> list[str]:
    found: list[str] = []
    for pat in PORT_PATTERNS:
        for p in sorted(glob.glob(pat)):
            if any(b in p for b in PORT_BLOCKLIST):
                continue
            if p not in found:
                found.append(p)
    # 再拿 pyserial 的枚举结果补一遍（仅纳入带 USB VID 或非板载虚拟 ttyS* 的端口）
    for info in list_ports.comports():
        p = info.device
        if any(b in p for b in PORT_BLOCKLIST):
            continue
        if p.startswith("/dev/ttyS") and info.vid is None:
            continue
        if p not in found:
            found.append(p)
    return found


def find_port() -> str | None:
    ports = candidate_ports()
    for p in ports:
        if "ttyACM" in p or "usbmodem" in p or "wchusbserial" in p:
            return p
    return ports[0] if ports else None


# ============================== HTTP 服务 ==============================

CONTENT_TYPES = {
    ".html": "text/html; charset=utf-8",
    ".css": "text/css; charset=utf-8",
    ".js": "application/javascript; charset=utf-8",
    ".json": "application/json; charset=utf-8",
    ".svg": "image/svg+xml",
    ".png": "image/png",
    ".ico": "image/x-icon",
    ".woff2": "font/woff2",
}


def make_handler(bridge: SerialBridge):
    class Handler(BaseHTTPRequestHandler):
        server_version = "SuckerBridge/1.0"
        protocol_version = "HTTP/1.1"

        # ---------- 工具 ----------
        def _json(self, obj, code=200):
            body = json.dumps(obj, ensure_ascii=False).encode("utf-8")
            self.send_response(code)
            self.send_header("Content-Type", "application/json; charset=utf-8")
            self.send_header("Content-Length", str(len(body)))
            self.send_header("Cache-Control", "no-store")
            self.end_headers()
            self.wfile.write(body)

        def _read_json(self) -> dict:
            length = int(self.headers.get("Content-Length") or 0)
            if length <= 0:
                return {}
            try:
                return json.loads(self.rfile.read(length).decode("utf-8"))
            except (ValueError, UnicodeDecodeError):
                return {}

        def log_message(self, fmt, *args):
            pass  # 静音，避免刷屏

        # ---------- GET ----------
        def do_GET(self):
            path = self.path.split("?", 1)[0]

            if path == "/api/status":
                return self._json(bridge.snapshot())

            if path == "/api/log":
                return self._json({"events": list(bridge.log)})

            if path == "/api/events":
                return self._sse()

            return self._static(path)

        def _sse(self):
            q = bridge.subscribe()
            self.send_response(200)
            self.send_header("Content-Type", "text/event-stream; charset=utf-8")
            self.send_header("Cache-Control", "no-store")
            self.send_header("Connection", "keep-alive")
            self.end_headers()
            try:
                hello = json.dumps(
                    {"type": "state", "state": bridge.snapshot()}, ensure_ascii=False
                )
                self.wfile.write(f"data: {hello}\n\n".encode("utf-8"))
                self.wfile.flush()
                while True:
                    try:
                        payload = q.get(timeout=15)
                    except queue.Empty:
                        self.wfile.write(b": keepalive\n\n")
                        self.wfile.flush()
                        continue
                    self.wfile.write(f"data: {payload}\n\n".encode("utf-8"))
                    self.wfile.flush()
            except (BrokenPipeError, ConnectionResetError, OSError):
                pass
            finally:
                bridge.unsubscribe(q)

        def _static(self, path):
            if path in ("/", ""):
                path = "/index.html"
            if path == "/favicon.ico":
                self.send_response(204)
                self.send_header("Content-Length", "0")
                self.end_headers()
                return
            rel = os.path.normpath(path.lstrip("/"))
            if rel.startswith("..") or os.path.isabs(rel):
                return self._json({"error": "bad path"}, 400)
            full = os.path.join(WEB_DIR, rel)
            if not os.path.isfile(full):
                return self._json({"error": "not found", "path": rel}, 404)
            ctype = CONTENT_TYPES.get(os.path.splitext(full)[1].lower(), "application/octet-stream")
            with open(full, "rb") as f:
                body = f.read()
            self.send_response(200)
            self.send_header("Content-Type", ctype)
            self.send_header("Content-Length", str(len(body)))
            self.send_header("Cache-Control", "no-store")
            self.end_headers()
            self.wfile.write(body)

        # ---------- POST ----------
        def do_POST(self):
            path = self.path.split("?", 1)[0]
            body = self._read_json()

            if path == "/api/pick":
                ms = int(body.get("pick_ms", bridge.settings["pick_ms"]))
                ok = bridge.command(f"PICK {ms}")
                bridge.settings["pick_ms"] = ms
                bridge._save_settings()
                bridge.emit("cmd", "点击「吸取」" + ("（保持到放下）" if ms == 0 else f"（{ms} ms）"))
                return self._json({"ok": ok, "pick_ms": ms})

            if path == "/api/drop":
                ms = int(body.get("drop_ms", bridge.settings["drop_ms"]))
                ok = bridge.command(f"DROP {ms}")
                bridge.settings["drop_ms"] = ms
                bridge._save_settings()
                bridge.emit("cmd", f"点击「放下」（放气脉冲 {ms} ms）")
                return self._json({"ok": ok, "drop_ms": ms})

            if path == "/api/stop":
                ok = bridge.command("STOP")
                bridge.emit("cmd", "急停：四路全关", "warn")
                return self._json({"ok": ok})

            if path == "/api/settings":
                changed = []
                for key in ("pick_ms", "drop_ms", "watchdog"):
                    if key in body:
                        v = max(0, int(body[key]))
                        if key == "watchdog":
                            safe = clamp_watchdog(v)
                            if safe != v:
                                bridge.emit(
                                    "cmd",
                                    f"看门狗 {v} ms 太短（心跳间隔 {int(HEARTBEAT_SEC*1000)} ms），"
                                    f"已自动抬到安全下限 {safe} ms",
                                    "warn",
                                )
                                v = safe
                        bridge.settings[key] = v
                        bridge.command(f"SET {key} {v}")
                        changed.append(f"{key}={v}")
                if "mode" in body and body["mode"] in ("servo", "digital"):
                    bridge.settings["mode"] = body["mode"]
                    bridge.command(f"MODE {body['mode']}")
                    changed.append(f"mode={body['mode']}")
                bridge._save_settings()
                if changed:
                    bridge.emit("cmd", "更新参数：" + ", ".join(changed))
                return self._json({"ok": True, "settings": bridge.settings})

            return self._json({"error": "not found"}, 404)

    return Handler


def serve(
    *,
    port: str | None = None,
    http_port: int = 8787,
    host: str = "127.0.0.1",
    lan: bool = False,
    config: str | None = None,
    open_browser: bool = False,
) -> int:
    """前台启动串口桥接与浏览器控制服务，收到 SIGINT/SIGTERM 时下发 STOP 安全退出。"""
    if lan and host == "127.0.0.1":
        host = "0.0.0.0"

    if not os.path.isdir(WEB_DIR):
        print(f"找不到网页目录: {WEB_DIR}", file=sys.stderr)
        return 2

    bridge = SerialBridge(port, settings_file=config)

    httpd = QuietHTTPServer((host, http_port), make_handler(bridge))
    httpd.daemon_threads = True

    lan_open = host not in ("127.0.0.1", "localhost")
    bridge.lan_open = lan_open
    bridge.http_urls = service_urls(host, http_port)

    threading.Thread(target=bridge.run, name="serial", daemon=True).start()

    print("=" * 62)
    print("  电子吸盘控制器")
    print(f"  网页地址 : {bridge.http_urls[0]}")
    for extra in bridge.http_urls[1:]:
        note = "" if "127.0.0.1" in extra else "   ← 局域网设备（手机/平板）用这个"
        print(f"             {extra}{note}")
    if lan_open:
        print("  ⚠ 已开放局域网：HTTP 接口无认证，局域网内任何设备都能控制气泵/电磁阀")
    print(f"  串口     : {port or '自动探测'}")
    print("  停止服务 : Ctrl+C")
    print("=" * 62, flush=True)  # 重定向到文件/日志收集时也能立刻看到横幅

    if open_browser:
        threading.Timer(0.15, lambda: webbrowser.open(bridge.http_urls[0])).start()

    def shutdown(signum, frame):
        print("\n正在停止，并发送 STOP 关闭全部四路输出 ...")
        bridge._stop.set()
        bridge.command("STOP")
        threading.Thread(target=httpd.shutdown, daemon=True).start()

    signal.signal(signal.SIGINT, shutdown)
    signal.signal(signal.SIGTERM, shutdown)

    try:
        httpd.serve_forever()
    except KeyboardInterrupt:
        shutdown(None, None)
    finally:
        time.sleep(0.2)
        bridge._send("STOP")
        print("已停止。")
    return 0


def main():
    ap = argparse.ArgumentParser(description="电子吸盘串口桥接服务")
    ap.add_argument("--port", help="指定串口设备，例如 /dev/ttyACM0 或 /dev/cu.usbmodem14101")
    ap.add_argument("--http-port", type=int, default=8787, help="网页端口，默认 8787")
    ap.add_argument("--host", default="127.0.0.1", help="绑定地址，默认仅本机 127.0.0.1")
    ap.add_argument("--lan", action="store_true",
                    help="开放局域网访问（等价 --host 0.0.0.0）；HTTP 接口无认证，请确认网络环境可信")
    ap.add_argument("--config", default=None, help="参数配置文件路径，默认 ~/.config/electronic-sucker/settings.json")
    ap.add_argument("--list", action="store_true", help="列出候选串口后退出")
    ap.add_argument("--open", action="store_true", help="启动后自动打开浏览器")
    args = ap.parse_args()

    if args.list:
        ports = candidate_ports()
        if not ports:
            print("没有发现串口设备")
        for p in ports:
            mark = "  <-- 将使用" if p == (args.port or find_port()) else ""
            print(f"  {p}{mark}")
        return 0

    return serve(
        port=args.port,
        http_port=args.http_port,
        host=args.host,
        lan=args.lan,
        config=args.config,
        open_browser=args.open,
    )


if __name__ == "__main__":
    raise SystemExit(main())
