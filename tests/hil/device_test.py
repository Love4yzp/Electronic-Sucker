#!/usr/bin/env python3
"""Electronic-Sucker v3.1 硬件在环（HIL）全链路验证脚本。"""

from __future__ import annotations

import argparse, json, sys, time, urllib.error, urllib.request
from pathlib import Path
from typing import Any

import serial

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
from host.cli import BAUD, find_port

try:
    import websocket  # type: ignore[import-untyped]
except ImportError:
    websocket = None

WATCHDOG_MARK = '"ev":"watchdog"'


def drain_serial(ser: serial.Serial, seconds: float) -> list[str]:
    lines, deadline = [], time.monotonic() + seconds
    while time.monotonic() < deadline:
        if (raw := ser.readline()) and (text := raw.decode("utf-8", "replace").strip()):
            lines.append(text)
    return lines


def send_serial_json(ser: serial.Serial, payload: dict[str, Any], wait: float = 0.25) -> list[str]:
    ser.write((json.dumps(payload, separators=(",", ":")) + "\n").encode("utf-8"))
    ser.flush()
    return drain_serial(ser, wait)


def parse_json_lines(lines: list[str]) -> list[dict[str, Any]]:
    out = []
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
    for obj in reversed(parse_json_lines(lines)):
        if obj.get("ev") == "state":
            return obj
    raise AssertionError(f"未收到 state JSON，收到: {lines}")


def http_call(host: str, method: str, path: str, body: dict[str, Any] | None = None, timeout: float = 2.0) -> tuple[int, dict[str, str], str]:
    data = json.dumps(body).encode("utf-8") if body is not None else None
    req = urllib.request.Request(f"http://{host}{path}", data=data, headers={"Content-Type": "application/json"} if data else {}, method=method)
    try:
        with urllib.request.urlopen(req, timeout=timeout) as r:
            return r.status, {k.lower(): v for k, v in r.headers.items()}, r.read().decode("utf-8", "replace")
    except urllib.error.HTTPError as e:
        return e.code, {k.lower(): v for k, v in e.headers.items()}, e.read().decode("utf-8", "replace")


def _ws_recv_until(ws: Any, predicate: Any, timeout: float = 1.5) -> dict[str, Any]:
    deadline, seen = time.monotonic() + timeout, []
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


def _open_ws(host: str, query: str, expect_role: str, opened: list[Any]) -> tuple[Any, dict[str, Any]]:
    ws = websocket.create_connection(f"ws://{host}/ws{query}", timeout=3.0)
    opened.append(ws)
    assert json.loads(ws.recv()) == {"ev": "welcome", "role": expect_role}
    state = json.loads(ws.recv())
    assert state.get("ev") == "state", state
    return ws, state


def test_serial_seq(ser: serial.Serial) -> None:
    print("== [1/6] USB 串口功能序列测试 ==")
    st = fetch_serial_state(ser)
    assert st["fw"].startswith("sucker-3.") and len(st["pump"]) == 2 and len(st["valve"]) == 2, st
    assert st["sensor"] == {"present": False, "vacuum_kpa": None, "gripped": None}

    objs = parse_json_lines(send_serial_json(ser, {"id": 101, "cmd": "pick", "ch": 1, "ms": 0}, wait=0.25))
    assert any(o.get("id") == 101 and o.get("ok") == "pick" and o.get("ch") == 1 for o in objs), objs
    st = fetch_serial_state(ser)
    assert st["pump"] == [1, 0] and st["valve"] == [0, 0], st

    objs = parse_json_lines(send_serial_json(ser, {"id": 102, "cmd": "drop", "ch": 2, "ms": 600}, wait=0.15))
    assert any(o.get("id") == 102 and o.get("ok") == "drop" and o.get("ch") == 2 for o in objs), objs
    assert any(o.get("ev") == "state" and o.get("pump") == [1, 0] and o.get("valve") == [0, 1] for o in objs), objs
    time.sleep(0.55)
    st = fetch_serial_state(ser)
    assert st["pump"] == [1, 0] and st["valve"] == [0, 0], st

    objs = parse_json_lines(send_serial_json(ser, {"id": 103, "cmd": "config", "watchdog_ms": 1500}, wait=0.25))
    assert any(o.get("id") == 103 and o.get("watchdog_ms") == 6000 for o in objs), objs

    ser.write(b"PING\n"); ser.flush()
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
        ch = 1 if i % 2 == 0 else "all"
        hits += sum(WATCHDOG_MARK in l for l in send_serial_json(ser, {"id": i * 2 + 1, "cmd": "pick", "ch": ch, "ms": 0}, wait=0.10))
        hits += sum(WATCHDOG_MARK in l for l in send_serial_json(ser, {"id": i * 2 + 2, "cmd": "drop", "ch": ch, "ms": 200}, wait=0.30))
        if (i + 1) % 10 == 0:
            print(f"  ...USB {i + 1}/{rounds} 轮，累计看门狗误触发 {hits} 次")
    send_serial_json(ser, {"cmd": "stop"}, wait=0.2)
    assert hits == 0, f"USB 压测看门狗误触发 {hits} 次"
    print(f"✅ USB 串口 {rounds} 轮压测通过（0 次误触发）")


def test_http_seq(host: str) -> None:
    print(f"== [3/6] Wi-Fi HTTP REST 接口测试 ({host}) ==")
    code, hdrs, _ = http_call(host, "OPTIONS", "/api/v1/pick")
    assert code == 204 and hdrs.get("access-control-allow-origin") == "*", (code, hdrs)

    code, _, body = http_call(host, "GET", "/")
    root = json.loads(body)
    assert code == 200 and root["fw"].startswith("sucker-3.") and root.get("ws_control") == "/ws?role=control", root

    code, _, body = http_call(host, "GET", "/api/v1/status")
    assert code == 200 and json.loads(body)["ev"] == "state", (code, body)

    code, _, body = http_call(host, "POST", "/api/v1/pick", {"ch": 2, "ms": 0})
    assert code == 200 and json.loads(body) == {"ok": "pick", "ch": 2}, (code, body)
    st = json.loads(http_call(host, "GET", "/api/v1/status")[2])
    assert st["pump"] == [0, 1] and st["valve"] == [0, 0], st

    code, _, body = http_call(host, "POST", "/api/v1/pick", {"ch": 9})
    assert code == 400 and json.loads(body)["err"] == "invalid_channel", (code, body)

    code, _, body = http_call(host, "POST", "/api/v1/stop", {})
    assert code == 200 and json.loads(body)["ok"] == "stop", (code, body)

    for idx in range(15):  # 连续 15 次短连接回归，防 close_fn 漏调 close 导致 socket 泄漏
        code, _, body = http_call(host, "GET", "/api/v1/status")
        assert code == 200 and json.loads(body)["ev"] == "state", (idx, code, body)
    print("✅ Wi-Fi HTTP REST 接口测试通过（含 15 次连续短连接无泄漏回归）")


def test_ws_stress(host: str, rounds: int) -> None:
    print(f"== [4/6] Wi-Fi WebSocket control 双向压测 ({host}, {rounds} 轮) ==")
    if websocket is None:
        raise RuntimeError("缺少 websocket-client，请使用 uv run 运行")
    opened: list[Any] = []
    try:
        ws, _ = _open_ws(host, "?role=control", "control", opened)
        hits = 0
        ws.settimeout(0.5)

        def send_step(req_id: int, payload: dict[str, Any], expect_ok: str) -> None:
            nonlocal hits
            ws.send(json.dumps({"id": req_id, **payload}))
            deadline = time.monotonic() + 0.35
            while time.monotonic() < deadline:
                try:
                    raw = ws.recv()
                except websocket.WebSocketTimeoutException:
                    break
                if WATCHDOG_MARK in raw:
                    hits += 1
                msg = json.loads(raw)
                if msg.get("id") == req_id and msg.get("ok") == expect_ok:
                    return
            raise AssertionError(f"WS {expect_ok} 未收到 id={req_id} 确认")

        for i in range(rounds):
            send_step(500 + i * 2, {"cmd": "pick", "ch": "all", "ms": 0}, "pick")
            send_step(501 + i * 2, {"cmd": "drop", "ch": "all", "ms": 150}, "drop")
            time.sleep(0.18)
            if (i + 1) % 10 == 0:
                print(f"  ...WS {i + 1}/{rounds} 轮，累计看门狗误触发 {hits} 次")
        ws.send(json.dumps({"id": 9999, "cmd": "stop"}))
        assert hits == 0, f"WS 压测看门狗误触发 {hits} 次"
    finally:
        for s in opened:
            s.close()
        time.sleep(0.25)
    print(f"✅ Wi-Fi WebSocket {rounds} 轮压测通过（0 次误触发）")


def test_ws_roles(host: str) -> None:
    print(f"== [5/6] WS control/view 角色隔离、3 路 view 上限与 HTTP 互斥测试 ({host}) ==")
    if websocket is None:
        raise RuntimeError("缺少 websocket-client，请使用 uv run 运行")
    opened: list[Any] = []
    try:
        bad = websocket.create_connection(f"ws://{host}/ws?role=admin", timeout=3.0)
        opened.append(bad)
        assert json.loads(bad.recv()).get("err") == "invalid_role"
        bad.close(); time.sleep(0.15)
        st0 = json.loads(http_call(host, "GET", "/api/v1/status")[2])
        assert not st0["net"]["ws_control"] and st0["net"]["ws_views"] == 0, st0

        v1, _ = _open_ws(host, "", "view", opened)
        for req_id, payload, expect_key, expect_val in (
            (1, {"cmd": "pick", "ch": 1}, "err", "readonly_role"),
            (2, {"cmd": "ping"}, "err", "readonly_role"),
            (3, {"cmd": "stop"}, "ok", "stop"),
        ):
            v1.send(json.dumps({"id": req_id, **payload}))
            assert _ws_recv_until(v1, lambda m, rid=req_id: m.get("id") == rid).get(expect_key) == expect_val

        ctrl, st_ctrl = _open_ws(host, "?role=CONTROL", "control", opened)
        assert st_ctrl["net"]["ws_control"] is True and st_ctrl["net"]["ws_views"] == 1, st_ctrl

        dup = websocket.create_connection(f"ws://{host}/ws?role=control", timeout=3.0)
        opened.append(dup)
        assert json.loads(dup.recv()).get("err") == "control_busy"
        dup.close()

        ctrl.send(json.dumps({"id": 10, "cmd": "pick", "ch": 1, "ms": 0}))
        assert _ws_recv_until(ctrl, lambda m: m.get("id") == 10).get("ok") == "pick"
        assert _ws_recv_until(v1, lambda m: m.get("ev") == "state" and m.get("pump") == [1, 0]).get("id") is None

        for path, body in (("/api/v1/pick", {"ch": 2}), ("/api/v1/drop", {"ch": 1, "ms": 500}),
                           ("/api/v1/test", {"target": "P1", "ms": 500}), ("/api/v1/config", {"drop_ms": 600}), ("/api/v1/ping", {})):
            code, _, resp = http_call(host, "POST", path, body)
            assert code == 409 and json.loads(resp).get("err") == "control_busy", (path, code, resp)

        code, _, resp = http_call(host, "GET", "/api/v1/status")
        assert code == 200 and json.loads(resp)["pump"] == [1, 0] and json.loads(resp)["net"]["ws_control"] is True

        v1.send(json.dumps({"id": 12, "cmd": "stop"}))
        assert _ws_recv_until(v1, lambda m: m.get("id") == 12).get("ok") == "stop"
        assert _ws_recv_until(ctrl, lambda m: m.get("ev") == "state" and m.get("pump") == [0, 0])["pump"] == [0, 0]

        ctrl.send(json.dumps({"id": 13, "cmd": "pick", "ch": 2, "ms": 0}))
        _ws_recv_until(ctrl, lambda m: m.get("id") == 13 and m.get("ok") == "pick")
        code, _, resp = http_call(host, "POST", "/api/v1/stop", {})
        assert code == 200 and json.loads(resp).get("ok") == "stop"

        _open_ws(host, "?role=View", "view", opened)
        _, st_v3 = _open_ws(host, "?role=view", "view", opened)
        assert st_v3["net"]["ws_views"] == 3 and st_v3["net"]["ws_control"] is True
        v4, st_v4 = _open_ws(host, "?role=view", "view", opened)
        assert st_v4["net"]["ws_views"] == 3 and st_v4["net"]["ws_control"] is True
        assert _ws_recv_until(v1, lambda m: m.get("ev") == "view_evicted") == {"ev": "view_evicted"}

        ctrl.send(json.dumps({"id": 11, "cmd": "ping"}))
        assert _ws_recv_until(ctrl, lambda m: m.get("id") == 11).get("ok") == "ping"

        ctrl2, _ = _open_ws(host, "?role=control&force=true", "control", opened)
        assert _ws_recv_until(ctrl, lambda m: m.get("ev") == "control_preempted") == {"ev": "control_preempted"}

        v4.send("{" + "a" * 280 + "}")
        assert _ws_recv_until(v4, lambda m: m.get("err") == "line_too_long") == {"err": "line_too_long"}

        ctrl2.close(); time.sleep(0.3)
        code, _, resp = http_call(host, "POST", "/api/v1/pick", {"ch": 1, "ms": 300})
        assert code == 200 and json.loads(resp).get("ok") == "pick"
        assert http_call(host, "POST", "/api/v1/stop", {})[0] == 200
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
    up_before = int(fetch_serial_state(ser)["up"])
    send_serial_json(ser, {"cmd": "pick", "ch": 1, "ms": 0}, wait=0.2)
    assert fetch_serial_state(ser)["pump"] == [1, 0]

    watchdog_seen, deadline = False, time.monotonic() + 7.2
    while time.monotonic() < deadline:
        if any(WATCHDOG_MARK in l for l in send_serial_json(ser, {"cmd": "status"}, wait=0.45)):
            watchdog_seen = True
        if host:
            http_call(host, "GET", "/api/v1/status")
        time.sleep(0.35)

    after = fetch_serial_state(ser)
    assert after["pump"] == [0, 0] and after["valve"] == [0, 0], f"看门狗未关断输出: {after}"
    assert int(after["up"]) > up_before, f"MCU 异常复位: before={up_before}, after={after['up']}"
    assert watchdog_seen, '未捕获到 {"ev":"watchdog"} 广播事件'

    send_serial_json(ser, {"cmd": "config", "pick_ms": 0, "drop_ms": 800, "watchdog_ms": 15000}, wait=0.25)
    send_serial_json(ser, {"cmd": "stop"}, wait=0.2)
    print("✅ 真机看门狗安全实测通过（只读轮询未喂狗、6s 自动停泵、MCU 连续运行无复位）")


def main() -> int:
    ap = argparse.ArgumentParser(description="Electronic-Sucker v3.1 硬件在环测试")
    ap.add_argument("--port"); ap.add_argument("--host")
    ap.add_argument("--all", action="store_true")
    ap.add_argument("--serial-seq", action="store_true")
    ap.add_argument("--serial-stress", type=int, default=0, metavar="N")
    ap.add_argument("--http-seq", action="store_true")
    ap.add_argument("--ws-stress", type=int, default=0, metavar="N")
    ap.add_argument("--ws-roles", action="store_true")
    ap.add_argument("--watchdog-safety", action="store_true")
    args = ap.parse_args()
    if args.all:
        args.serial_seq = args.http_seq = args.ws_roles = args.watchdog_safety = True
        args.serial_stress = args.ws_stress = 40

    need_serial = args.serial_seq or args.serial_stress > 0 or args.watchdog_safety or not args.host
    ser, host = None, args.host
    try:
        if need_serial:
            port = args.port or find_port()
            if not port:
                print("❌ 未找到可用 USB 串口设备", file=sys.stderr)
                return 2
            print(f"连接串口: {port} @ {BAUD}")
            ser = serial.Serial(port, BAUD, timeout=0.25, write_timeout=2)
            if not host and (ip := fetch_serial_state(ser).get("net", {}).get("ip") or "") and ip != "192.168.4.1":
                host = ip
                print(f"自动探测设备 Wi-Fi IP: {host}")

        if args.serial_seq:        assert ser; test_serial_seq(ser)
        if args.serial_stress > 0: assert ser; test_serial_stress(ser, args.serial_stress)
        if args.http_seq:          assert host, "请传 --host"; test_http_seq(host)
        if args.ws_stress > 0:     assert host, "请传 --host"; test_ws_stress(host, args.ws_stress)
        if args.ws_roles:          assert host, "请传 --host"; test_ws_roles(host)
        if args.watchdog_safety:   assert ser; test_watchdog_safety(ser, host)
    finally:
        if ser is not None:
            ser.close()
    print("\n🎉 全部 HIL 测试项通过！")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
