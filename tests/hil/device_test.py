#!/usr/bin/env python3
"""Electronic-Sucker v3.0 硬件在环（HIL）全链路验证脚本。

直接面向 XIAO ESP32 纯 ESP-IDF 固件（零宿主机桥接）：
- USB-CDC 串口 JSON & 文本兼容序列 + 40 轮看门狗压测
- Wi-Fi HTTP REST 接口序列 + CORS + 错误码校验
- Wi-Fi WebSocket 双向单播对齐 + 40 轮看门狗压测
- 真机看门狗安全实测（验证只读 status 轮询绝不喂狗，超时自动停泵且 MCU 未复位）

用法:
    uv run tests/hil/device_test.py --all
    uv run tests/hil/device_test.py --serial-seq --serial-stress 40
    uv run tests/hil/device_test.py --host 10.8.0.137 --http-seq --ws-stress 40
    uv run tests/hil/device_test.py --watchdog-safety
"""

from __future__ import annotations

import argparse
import glob
import json
import sys
import time
import urllib.error
import urllib.request
from typing import Any

import serial

try:
    import websocket  # type: ignore[import-untyped]
except ImportError:
    websocket = None

BAUD = 115200
BLOCKLIST = ("Bluetooth", "debug-console", "wlan-debug")
WATCHDOG_MARK = '"ev":"watchdog"'


def find_port() -> str | None:
    found: list[str] = []
    for pat in (
        "/dev/ttyACM*",
        "/dev/cu.usbmodem*",
        "/dev/ttyUSB*",
        "/dev/cu.wchusbserial*",
        "/dev/cu.usbserial*",
    ):
        for p in sorted(glob.glob(pat)):
            if not any(b in p for b in BLOCKLIST) and p not in found:
                found.append(p)
    for p in found:
        if "ttyACM" in p or "usbmodem" in p or "wchusbserial" in p:
            return p
    return found[0] if found else None


def drain_serial(ser: serial.Serial, seconds: float) -> list[str]:
    lines: list[str] = []
    deadline = time.monotonic() + seconds
    while time.monotonic() < deadline:
        raw = ser.readline()
        if not raw:
            continue
        text = raw.decode("utf-8", "replace").strip()
        if text:
            lines.append(text)
    return lines


def send_serial_json(ser: serial.Serial, payload: dict[str, Any], wait: float = 0.25) -> list[str]:
    line = json.dumps(payload, separators=(",", ":")) + "\n"
    ser.write(line.encode("utf-8"))
    ser.flush()
    return drain_serial(ser, wait)


def parse_json_lines(lines: list[str]) -> list[dict[str, Any]]:
    out: list[dict[str, Any]] = []
    for line in lines:
        if not line.startswith("{"):
            continue
        try:
            obj = json.loads(line)
        except json.JSONDecodeError as exc:
            raise AssertionError(f"串口输出了非法 JSON: {line!r} ({exc})") from exc
        if isinstance(obj, dict):
            out.append(obj)
    return out


def fetch_serial_state(ser: serial.Serial) -> dict[str, Any]:
    ser.reset_input_buffer()
    lines = send_serial_json(ser, {"cmd": "status"}, wait=0.35)
    objs = parse_json_lines(lines)
    for obj in reversed(objs):
        if obj.get("ev") == "state":
            return obj
    raise AssertionError(f"未收到 state JSON，收到: {lines}")


def http_call(
    host: str,
    method: str,
    path: str,
    body: dict[str, Any] | None = None,
    timeout: float = 2.0,
) -> tuple[int, dict[str, str], str]:
    url = f"http://{host}{path}"
    data = json.dumps(body).encode("utf-8") if body is not None else None
    headers = {"Content-Type": "application/json"} if data is not None else {}
    req = urllib.request.Request(url, data=data, headers=headers, method=method)
    try:
        with urllib.request.urlopen(req, timeout=timeout) as resp:
            hdrs = {k.lower(): v for k, v in resp.headers.items()}
            return resp.status, hdrs, resp.read().decode("utf-8", "replace")
    except urllib.error.HTTPError as err:
        hdrs = {k.lower(): v for k, v in err.headers.items()}
        return err.code, hdrs, err.read().decode("utf-8", "replace")


def test_serial_seq(ser: serial.Serial) -> None:
    print("== [1/6] USB 串口功能序列测试 ==")
    st = fetch_serial_state(ser)
    assert st["fw"].startswith("sucker-3."), f"固件版本异常: {st}"
    assert isinstance(st["pump"], list) and len(st["pump"]) == 2
    assert isinstance(st["valve"], list) and len(st["valve"]) == 2
    assert st["sensor"] == {"present": False, "vacuum_kpa": None, "gripped": None}

    # 验证单播 id 回传与分区独立控制
    lines = send_serial_json(ser, {"id": 101, "cmd": "pick", "ch": 1, "ms": 0}, wait=0.25)
    objs = parse_json_lines(lines)
    assert any(o.get("id") == 101 and o.get("ok") == "pick" and o.get("ch") == 1 for o in objs), objs
    st = fetch_serial_state(ser)
    assert st["pump"] == [1, 0] and st["valve"] == [0, 0], st

    # 独立放气 Zone 2 不得影响 Zone 1 吸取（脉冲 600 ms，立刻检查 valve=[0,1]，700 ms 后自动归 [0,0]）
    lines = send_serial_json(ser, {"id": 102, "cmd": "drop", "ch": 2, "ms": 600}, wait=0.15)
    objs = parse_json_lines(lines)
    assert any(o.get("id") == 102 and o.get("ok") == "drop" and o.get("ch") == 2 for o in objs), objs
    assert any(o.get("ev") == "state" and o.get("pump") == [1, 0] and o.get("valve") == [0, 1] for o in objs), objs
    time.sleep(0.55)
    st = fetch_serial_state(ser)
    assert st["pump"] == [1, 0] and st["valve"] == [0, 0], st

    # 看门狗安全下限钳位
    lines = send_serial_json(ser, {"id": 103, "cmd": "config", "watchdog_ms": 1500}, wait=0.25)
    objs = parse_json_lines(lines)
    assert any(o.get("id") == 103 and o.get("watchdog_ms") == 6000 for o in objs), objs

    # 文本兼容与急停
    ser.write(b"PING\n")
    ser.flush()
    assert "PONG" in drain_serial(ser, 0.25)
    send_serial_json(ser, {"cmd": "stop"}, wait=0.2)
    st = fetch_serial_state(ser)
    assert st["pump"] == [0, 0] and st["valve"] == [0, 0], st
    print("✅ USB 串口功能序列通过")


def test_serial_stress(ser: serial.Serial, rounds: int) -> None:
    print(f"== [2/6] USB 串口看门狗回归压测 ({rounds} 轮) ==")
    send_serial_json(ser, {"cmd": "config", "watchdog_ms": 6000, "drop_ms": 200}, wait=0.25)
    hits = 0
    for i in range(rounds):
        ch = 1 if (i % 2 == 0) else "all"
        lines = send_serial_json(ser, {"id": i * 2 + 1, "cmd": "pick", "ch": ch, "ms": 0}, wait=0.10)
        hits += sum(WATCHDOG_MARK in line for line in lines)
        lines = send_serial_json(ser, {"id": i * 2 + 2, "cmd": "drop", "ch": ch, "ms": 200}, wait=0.30)
        hits += sum(WATCHDOG_MARK in line for line in lines)
        if (i + 1) % 10 == 0:
            print(f"  ...USB {i + 1}/{rounds} 轮，累计看门狗误触发 {hits} 次")
    send_serial_json(ser, {"cmd": "stop"}, wait=0.2)
    assert hits == 0, f"USB 压测看门狗误触发 {hits} 次"
    print(f"✅ USB 串口 {rounds} 轮压测通过（0 次误触发）")


def test_http_seq(host: str) -> None:
    print(f"== [3/6] Wi-Fi HTTP REST 接口测试 ({host}) ==")
    code, hdrs, body = http_call(host, "OPTIONS", "/api/v1/pick")
    assert code == 204 and hdrs.get("access-control-allow-origin") == "*", (code, hdrs)

    code, _, body = http_call(host, "GET", "/")
    root_info = json.loads(body)
    assert code == 200 and root_info["fw"].startswith("sucker-3."), (code, body)
    assert root_info.get("ws_control") == "/ws?role=control", root_info

    code, _, body = http_call(host, "GET", "/api/v1/status")
    assert code == 200 and json.loads(body)["ev"] == "state", (code, body)

    code, _, body = http_call(host, "POST", "/api/v1/pick", {"ch": 2, "ms": 0})
    assert code == 200 and json.loads(body) == {"ok": "pick", "ch": 2}, (code, body)

    code, _, body = http_call(host, "GET", "/api/v1/status")
    st = json.loads(body)
    assert st["pump"] == [0, 1] and st["valve"] == [0, 0], st

    # 校验非法通道返回真实 400 错误（证明非假 200）
    code, _, body = http_call(host, "POST", "/api/v1/pick", {"ch": 9})
    assert code == 400 and json.loads(body)["err"] == "invalid_channel", (code, body)

    code, _, body = http_call(host, "POST", "/api/v1/stop", {})
    assert code == 200 and json.loads(body)["ok"] == "stop", (code, body)

    # 回归测试：连续 15 次 HTTP 短连接（> max_open_sockets=7），确保 close_fn 正确释放 socket 无泄漏
    for idx in range(15):
        code, _, body = http_call(host, "GET", "/api/v1/status")
        assert code == 200 and json.loads(body)["ev"] == "state", (idx, code, body)
    print("✅ Wi-Fi HTTP REST 接口测试通过（含 15 次连续短连接无泄漏回归）")


def _ws_recv_until(ws: Any, predicate: Any, timeout: float = 1.5) -> dict[str, Any]:
    deadline = time.monotonic() + timeout
    seen: list[dict[str, Any]] = []
    ws.settimeout(0.35)
    while time.monotonic() < deadline:
        try:
            raw = ws.recv()
        except websocket.WebSocketTimeoutException:
            continue
        if not raw:
            break
        msg = json.loads(raw)
        seen.append(msg)
        if predicate(msg):
            return msg
    raise AssertionError(f"等待预期 WS 消息超时，已收到: {seen}")


def test_ws_stress(host: str, rounds: int) -> None:
    print(f"== [4/6] Wi-Fi WebSocket control 双向压测 ({host}, {rounds} 轮) ==")
    if websocket is None:
        raise RuntimeError("缺少 websocket-client，请使用 uv run 运行")

    ws = websocket.create_connection(f"ws://{host}/ws?role=control", timeout=3.0)
    try:
        # 刚建连应先收到 welcome(role=control) 与初始 state
        welcome = json.loads(ws.recv())
        assert welcome == {"ev": "welcome", "role": "control"}, welcome
        init_msg = json.loads(ws.recv())
        assert init_msg.get("ev") == "state", init_msg

        hits = 0
        ws.settimeout(0.5)
        for i in range(rounds):
            req_id = 500 + i * 2
            ws.send(json.dumps({"id": req_id, "cmd": "pick", "ch": "all", "ms": 0}))
            ack_ok = False
            deadline = time.monotonic() + 0.35
            while time.monotonic() < deadline:
                try:
                    raw = ws.recv()
                except websocket.WebSocketTimeoutException:
                    break
                if WATCHDOG_MARK in raw:
                    hits += 1
                msg = json.loads(raw)
                if msg.get("id") == req_id and msg.get("ok") == "pick":
                    ack_ok = True
                    break
            assert ack_ok, f"第 {i + 1} 轮 WS pick 未收到 id={req_id} 确认"

            req_id2 = req_id + 1
            ws.send(json.dumps({"id": req_id2, "cmd": "drop", "ch": "all", "ms": 150}))
            ack2 = False
            deadline = time.monotonic() + 0.35
            while time.monotonic() < deadline:
                try:
                    raw = ws.recv()
                except websocket.WebSocketTimeoutException:
                    break
                if WATCHDOG_MARK in raw:
                    hits += 1
                msg = json.loads(raw)
                if msg.get("id") == req_id2 and msg.get("ok") == "drop":
                    ack2 = True
                    break
            assert ack2, f"第 {i + 1} 轮 WS drop 未收到 id={req_id2} 确认"
            time.sleep(0.18)

            if (i + 1) % 10 == 0:
                print(f"  ...WS {i + 1}/{rounds} 轮，累计看门狗误触发 {hits} 次")

        ws.send(json.dumps({"id": 9999, "cmd": "stop"}))
        assert hits == 0, f"WS 压测看门狗误触发 {hits} 次"
    finally:
        ws.close()
        time.sleep(0.25)
    print(f"✅ Wi-Fi WebSocket {rounds} 轮压测通过（0 次误触发）")


def test_ws_roles(host: str) -> None:
    print(f"== [5/6] WS control/view 角色隔离、3 路 view 上限与 HTTP 互斥测试 ({host}) ==")
    if websocket is None:
        raise RuntimeError("缺少 websocket-client，请使用 uv run 运行")

    opened: list[Any] = []
    try:
        # 0. 非法 role 值必须返回 invalid_role 且不占用任何槽位
        bad_role = websocket.create_connection(f"ws://{host}/ws?role=admin", timeout=3.0)
        opened.append(bad_role)
        bad_msg = json.loads(bad_role.recv())
        assert bad_msg.get("err") == "invalid_role", bad_msg
        bad_role.close()
        time.sleep(0.15)
        code, _, body = http_call(host, "GET", "/api/v1/status")
        st0 = json.loads(body)
        assert code == 200 and st0["net"]["ws_control"] is False and st0["net"]["ws_views"] == 0, st0

        # 1. 默认 /ws（不带 role）必须是 view；禁止 pick/ping，但允许 status 与急停 stop
        v1 = websocket.create_connection(f"ws://{host}/ws", timeout=3.0)
        opened.append(v1)
        assert json.loads(v1.recv()) == {"ev": "welcome", "role": "view"}
        assert json.loads(v1.recv()).get("ev") == "state"

        v1.send(json.dumps({"id": 1, "cmd": "pick", "ch": 1}))
        err_pick = _ws_recv_until(v1, lambda m: m.get("id") == 1)
        assert err_pick.get("err") == "readonly_role", err_pick

        v1.send(json.dumps({"id": 2, "cmd": "ping"}))
        err_ping = _ws_recv_until(v1, lambda m: m.get("id") == 2)
        assert err_ping.get("err") == "readonly_role", err_ping

        v1.send(json.dumps({"id": 3, "cmd": "stop"}))
        ok_stop = _ws_recv_until(v1, lambda m: m.get("id") == 3)
        assert ok_stop.get("ok") == "stop", ok_stop

        # 2. 建立唯一 control 连接（同时验证 role 大小写不敏感）
        ctrl = websocket.create_connection(f"ws://{host}/ws?role=CONTROL", timeout=3.0)
        opened.append(ctrl)
        assert json.loads(ctrl.recv()) == {"ev": "welcome", "role": "control"}
        st_ctrl = json.loads(ctrl.recv())
        assert st_ctrl["net"]["ws_control"] is True and st_ctrl["net"]["ws_views"] == 1, st_ctrl

        # 3. 第二个 control（无 force=1）必须收到 control_busy 被拒绝
        ctrl_dup = websocket.create_connection(f"ws://{host}/ws?role=control", timeout=3.0)
        opened.append(ctrl_dup)
        busy_msg = json.loads(ctrl_dup.recv())
        assert busy_msg.get("err") == "control_busy", busy_msg
        ctrl_dup.close()

        # 4. control 执行 pick -> view 必须收到 state 广播且不收到 control 的单播 ACK；
        #    control 在线时 HTTP 写接口全矩阵（pick/drop/test/config/ping）均返回 409，status 与 stop 返回 200
        ctrl.send(json.dumps({"id": 10, "cmd": "pick", "ch": 1, "ms": 0}))
        ack10 = _ws_recv_until(ctrl, lambda m: m.get("id") == 10)
        assert ack10.get("ok") == "pick", ack10

        v1_state = _ws_recv_until(v1, lambda m: m.get("ev") == "state" and m.get("pump") == [1, 0])
        assert v1_state.get("id") is None, v1_state

        for path, body_obj in (
            ("/api/v1/pick", {"ch": 2}),
            ("/api/v1/drop", {"ch": 1, "ms": 500}),
            ("/api/v1/test", {"target": "P1", "ms": 500}),
            ("/api/v1/config", {"drop_ms": 600}),
            ("/api/v1/ping", {}),
        ):
            code, _, body = http_call(host, "POST", path, body_obj)
            assert code == 409 and json.loads(body).get("err") == "control_busy", (path, code, body)

        code, _, body = http_call(host, "GET", "/api/v1/status")
        st_http = json.loads(body)
        assert code == 200 and st_http["pump"] == [1, 0] and st_http["net"]["ws_control"] is True, st_http

        # view 拍急停 stop -> control 必须同步收到 pump:[0,0] 广播
        v1.send(json.dumps({"id": 12, "cmd": "stop"}))
        ok12 = _ws_recv_until(v1, lambda m: m.get("id") == 12)
        assert ok12.get("ok") == "stop", ok12
        ctrl_stopped = _ws_recv_until(ctrl, lambda m: m.get("ev") == "state" and m.get("pump") == [0, 0])
        assert ctrl_stopped["pump"] == [0, 0], ctrl_stopped

        # HTTP 急停同样永远放行
        ctrl.send(json.dumps({"id": 13, "cmd": "pick", "ch": 2, "ms": 0}))
        _ws_recv_until(ctrl, lambda m: m.get("id") == 13 and m.get("ok") == "pick")
        code, _, body = http_call(host, "POST", "/api/v1/stop", {})
        assert code == 200 and json.loads(body).get("ok") == "stop", (code, body)

        # 5. 验证最多 3 路 view：再开 v2、v3（达 3 路上限），再开 v4 时必须只淘汰最旧 v1，control 完好无损
        v2 = websocket.create_connection(f"ws://{host}/ws?role=View", timeout=3.0)
        opened.append(v2)
        assert json.loads(v2.recv()) == {"ev": "welcome", "role": "view"}
        json.loads(v2.recv())

        v3 = websocket.create_connection(f"ws://{host}/ws?role=view", timeout=3.0)
        opened.append(v3)
        assert json.loads(v3.recv()) == {"ev": "welcome", "role": "view"}
        st_v3 = json.loads(v3.recv())
        assert st_v3["net"]["ws_views"] == 3 and st_v3["net"]["ws_control"] is True, st_v3

        v4 = websocket.create_connection(f"ws://{host}/ws?role=view", timeout=3.0)
        opened.append(v4)
        assert json.loads(v4.recv()) == {"ev": "welcome", "role": "view"}
        st_v4 = json.loads(v4.recv())
        assert st_v4["net"]["ws_views"] == 3 and st_v4["net"]["ws_control"] is True, st_v4

        # 旧 v1 应收到 view_evicted 通知
        evicted = _ws_recv_until(v1, lambda m: m.get("ev") == "view_evicted", timeout=1.5)
        assert evicted == {"ev": "view_evicted"}, evicted

        # 确认原 control 未受影响，仍可正常发 ping
        ctrl.send(json.dumps({"id": 11, "cmd": "ping"}))
        ack11 = _ws_recv_until(ctrl, lambda m: m.get("id") == 11)
        assert ack11.get("ok") == "ping", ack11

        # 6. force=true 强行接管 control，旧 control 应收到 control_preempted
        ctrl2 = websocket.create_connection(f"ws://{host}/ws?role=control&force=true", timeout=3.0)
        opened.append(ctrl2)
        assert json.loads(ctrl2.recv()) == {"ev": "welcome", "role": "control"}
        json.loads(ctrl2.recv())
        preempted = _ws_recv_until(ctrl, lambda m: m.get("ev") == "control_preempted", timeout=1.5)
        assert preempted == {"ev": "control_preempted"}, preempted

        # 7. WS 超长帧 (>= 256B) 必须返回 line_too_long 并主动断开，不影响其他连接
        v4.send("{" + "a" * 280 + "}")
        too_long = _ws_recv_until(v4, lambda m: m.get("err") == "line_too_long", timeout=1.5)
        assert too_long == {"err": "line_too_long"}, too_long

        # 8. 关闭 ctrl2 后，HTTP 写控制必须立即恢复 200 OK
        ctrl2.close()
        time.sleep(0.3)
        code, _, body = http_call(host, "POST", "/api/v1/pick", {"ch": 1, "ms": 300})
        assert code == 200 and json.loads(body).get("ok") == "pick", (code, body)
        code, _, body = http_call(host, "POST", "/api/v1/stop", {})
        assert code == 200, (code, body)
    finally:
        for sock in opened:
            try:
                sock.close()
            except Exception:
                pass
        time.sleep(0.25)
    print("✅ WS control/view 角色隔离、3 路 view 淘汰与 HTTP 409 互斥测试全部通过")


def test_watchdog_safety(ser: serial.Serial, host: str | None) -> None:
    print("== [6/6] 真机看门狗安全与防伪喂狗实测 ==")
    send_serial_json(ser, {"cmd": "config", "watchdog_ms": 6000}, wait=0.25)
    before = fetch_serial_state(ser)
    up_before = int(before["up"])

    # 启动 Zone 1 持续吸取，随后 7 秒内每秒只做只读 status 轮询（串口 + HTTP）
    send_serial_json(ser, {"cmd": "pick", "ch": 1, "ms": 0}, wait=0.2)
    st = fetch_serial_state(ser)
    assert st["pump"] == [1, 0], st

    watchdog_seen = False
    deadline = time.monotonic() + 7.2
    while time.monotonic() < deadline:
        # 故意高频发只读 status，验证绝不能掩盖控制端失联
        lines = send_serial_json(ser, {"cmd": "status"}, wait=0.45)
        if any(WATCHDOG_MARK in line for line in lines):
            watchdog_seen = True
        if host:
            http_call(host, "GET", "/api/v1/status")
        time.sleep(0.35)

    after = fetch_serial_state(ser)
    assert after["pump"] == [0, 0] and after["valve"] == [0, 0], f"看门狗未关断输出: {after}"
    assert int(after["up"]) > up_before, f"MCU 发生了异常复位: before={up_before}, after={after['up']}"
    assert watchdog_seen, "未捕获到 {\"ev\":\"watchdog\"} 广播事件"

    # 恢复默认配置
    send_serial_json(ser, {"cmd": "config", "pick_ms": 0, "drop_ms": 800, "watchdog_ms": 15000}, wait=0.25)
    send_serial_json(ser, {"cmd": "stop"}, wait=0.2)
    print("✅ 真机看门狗安全实测通过（只读轮询未喂狗、6s 自动停泵、MCU 连续运行无复位）")


def main() -> int:
    ap = argparse.ArgumentParser(description="Electronic-Sucker v3.1 硬件在环测试")
    ap.add_argument("--port", help="USB 串口路径（默认自动探测）")
    ap.add_argument("--host", help="设备 Wi-Fi IP 或 mDNS（默认从串口状态自动获取）")
    ap.add_argument("--all", action="store_true", help="执行全套 USB + HTTP + WS + 角色互斥 + 看门狗安全实测")
    ap.add_argument("--serial-seq", action="store_true")
    ap.add_argument("--serial-stress", type=int, default=0, metavar="N")
    ap.add_argument("--http-seq", action="store_true")
    ap.add_argument("--ws-stress", type=int, default=0, metavar="N")
    ap.add_argument("--ws-roles", action="store_true")
    ap.add_argument("--watchdog-safety", action="store_true")
    args = ap.parse_args()

    if args.all:
        args.serial_seq = True
        args.serial_stress = 40
        args.http_seq = True
        args.ws_stress = 40
        args.ws_roles = True
        args.watchdog_safety = True

    need_serial = args.serial_seq or args.serial_stress > 0 or args.watchdog_safety or not args.host
    ser: serial.Serial | None = None
    host = args.host

    try:
        if need_serial:
            port = args.port or find_port()
            if not port:
                print("❌ 未找到可用 USB 串口设备", file=sys.stderr)
                return 2
            print(f"连接串口: {port} @ {BAUD}")
            ser = serial.Serial(port, BAUD, timeout=0.25, write_timeout=2)
            st = fetch_serial_state(ser)
            if not host:
                ip = st.get("net", {}).get("ip") or ""
                if ip and ip != "192.168.4.1":
                    host = ip
                    print(f"自动探测设备 Wi-Fi IP: {host}")

        if args.serial_seq:
            assert ser is not None
            test_serial_seq(ser)
        if args.serial_stress > 0:
            assert ser is not None
            test_serial_stress(ser, args.serial_stress)
        if args.http_seq:
            if not host:
                raise RuntimeError("设备未连入 STA Wi-Fi，请传 --host")
            test_http_seq(host)
        if args.ws_stress > 0:
            if not host:
                raise RuntimeError("设备未连入 STA Wi-Fi，请传 --host")
            test_ws_stress(host, args.ws_stress)
        if args.ws_roles:
            if not host:
                raise RuntimeError("设备未连入 STA Wi-Fi，请传 --host")
            test_ws_roles(host)
        if args.watchdog_safety:
            assert ser is not None
            test_watchdog_safety(ser, host)
    finally:
        if ser is not None:
            ser.close()

    print("\n🎉 全部 HIL 测试项通过！")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
