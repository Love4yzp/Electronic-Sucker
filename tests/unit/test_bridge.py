#!/usr/bin/env python3
"""
Unit tests for host/bridge/bridge.py (no hardware required).

Run:
    uv run -m unittest discover -s tests/unit -v
"""

from __future__ import annotations

import http.client
import json
import os
import sys
import tempfile
import threading
import unittest
import unittest.mock
import urllib.error
import urllib.request

ROOT_DIR = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
BRIDGE_DIR = os.path.join(ROOT_DIR, "host", "bridge")
if BRIDGE_DIR not in sys.path:
    sys.path.insert(0, BRIDGE_DIR)

import bridge as bridge_mod  # noqa: E402


class FakeSerial:
    """In-memory serial stub recording outgoing command lines."""

    def __init__(self, is_open: bool = True):
        self.is_open = is_open
        self.written: list[str] = []

    def write(self, data: bytes) -> int:
        self.written.append(data.decode("ascii"))
        return len(data)

    def flush(self) -> None:
        pass

    def close(self) -> None:
        self.is_open = False


class TestWatchdogClamp(unittest.TestCase):
    def test_zero_disables_watchdog(self):
        self.assertEqual(bridge_mod.clamp_watchdog(0), 0)

    def test_negative_clamps_to_zero(self):
        self.assertEqual(bridge_mod.clamp_watchdog(-500), 0)

    def test_nonzero_below_min_clamps_to_min(self):
        for val in (1, 1000, 4000, bridge_mod.MIN_WATCHDOG_MS - 1):
            with self.subTest(val=val):
                self.assertEqual(bridge_mod.clamp_watchdog(val), bridge_mod.MIN_WATCHDOG_MS)

    def test_at_or_above_min_preserved(self):
        self.assertEqual(bridge_mod.clamp_watchdog(bridge_mod.MIN_WATCHDOG_MS), bridge_mod.MIN_WATCHDOG_MS)
        self.assertEqual(bridge_mod.clamp_watchdog(15000), 15000)


class TestSerialBridgeCore(unittest.TestCase):
    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.settings_path = os.path.join(self._tmp.name, "settings.json")

    def tearDown(self):
        self._tmp.cleanup()

    def test_load_settings_clamps_unsafe_watchdog(self):
        with open(self.settings_path, "w", encoding="utf-8") as f:
            json.dump({"pick_ms": 500, "drop_ms": 900, "watchdog": 4000, "mode": "digital"}, f)

        b = bridge_mod.SerialBridge(None, settings_file=self.settings_path)
        self.assertEqual(b.settings["pick_ms"], 500)
        self.assertEqual(b.settings["drop_ms"], 900)
        self.assertEqual(b.settings["watchdog"], bridge_mod.MIN_WATCHDOG_MS)
        self.assertEqual(b.settings["mode"], "digital")

    def test_handle_line_state_updates_and_broadcasts(self):
        b = bridge_mod.SerialBridge(None, settings_file=self.settings_path)
        q = b.subscribe()
        try:
            b._handle_line(
                '{"ev":"state","pump":1,"valve":0,"pick_ms":1200,"drop_ms":650,"watchdog":12000,"mode":"digital"}'
            )
            snap = b.snapshot()
            self.assertEqual(snap["pump"], 1)
            self.assertEqual(snap["valve"], 0)
            self.assertEqual(snap["pick_ms"], 1200)
            self.assertEqual(snap["drop_ms"], 650)
            self.assertEqual(snap["watchdog"], 12000)
            self.assertEqual(snap["mode"], "digital")

            event = json.loads(q.get(timeout=1.0))
            self.assertEqual(event["type"], "state")
            self.assertEqual(event["state"]["pump"], 1)
        finally:
            b.unsubscribe(q)

    def test_handle_line_watchdog_and_boot_and_ready(self):
        b = bridge_mod.SerialBridge(None, settings_file=self.settings_path)
        b._handle_line("READY")
        self.assertTrue(b.state["ready"])

        b._handle_line('{"ev":"watchdog","pump":0,"valve":0}')
        self.assertEqual(b.log[-1]["level"], "warn")
        self.assertIn("看门狗", b.log[-1]["text"])

        b._handle_line('{"ev":"boot","fw":"sucker-2.0","board":"XIAO-ESP32C3","driver":"PCA9685@0x7F","pump_pin":"CH0,CH1","valve_pin":"CH2,CH3"}')
        self.assertIn("sucker-2.0", b.log[-1]["text"])
        self.assertIn("XIAO-ESP32C3", b.log[-1]["text"])

        b._handle_line('{"err":"bad arg"}')
        self.assertEqual(b.log[-1]["level"], "error")
        self.assertIn("bad arg", b.log[-1]["text"])

        b._handle_line("{not valid json")
        self.assertEqual(b.log[-1]["text"], "{not valid json")


class TestLanIPsAndServiceUrls(unittest.TestCase):
    """局域网开放与多 IP 展示（--lan / --host 0.0.0.0）。"""

    def test_is_lan_ipv4_filters_loopback_linklocal_and_garbage(self):
        f = bridge_mod._is_lan_ipv4
        self.assertTrue(f("192.168.1.23"))
        self.assertTrue(f("10.0.0.5"))
        self.assertTrue(f("172.16.3.9"))
        self.assertFalse(f("127.0.0.1"))       # 回环
        self.assertFalse(f("127.0.1.1"))       # /etc/hosts 别名回环
        self.assertFalse(f("169.254.9.9"))     # 链路本地
        self.assertFalse(f("0.0.0.0"))         # 通配
        self.assertFalse(f("not-an-ip"))
        self.assertFalse(f(""))
        self.assertFalse(f("192.168.1"))       # 段数不足

    def test_local_ipv4_addresses_dedupes_keeps_order_and_filters(self):
        fake = ["192.168.1.23", "127.0.1.1", "192.168.1.23", "169.254.9.9", "10.0.0.5"]
        with unittest.mock.patch.object(bridge_mod, "_system_ipv4_candidates", return_value=fake):
            self.assertEqual(bridge_mod.local_ipv4_addresses(), ["192.168.1.23", "10.0.0.5"])

    def test_local_ipv4_addresses_swallows_probe_failure(self):
        def boom():
            raise OSError("no network")
        with unittest.mock.patch.object(bridge_mod, "_system_ipv4_candidates", side_effect=boom):
            self.assertEqual(bridge_mod.local_ipv4_addresses(), [])

    def test_service_urls_loopback_bind_shows_only_local(self):
        urls = bridge_mod.service_urls("127.0.0.1", 8787, ["192.168.1.23"])
        self.assertEqual(urls, ["http://127.0.0.1:8787/"])

    def test_service_urls_wildcard_bind_lists_loopback_then_lan_ips(self):
        urls = bridge_mod.service_urls("0.0.0.0", 8787, ["192.168.1.23", "10.0.0.5"])
        self.assertEqual(
            urls,
            ["http://127.0.0.1:8787/", "http://192.168.1.23:8787/", "http://10.0.0.5:8787/"],
        )

    def test_service_urls_specific_bind_keeps_host_first(self):
        urls = bridge_mod.service_urls("192.168.1.23", 8787, ["192.168.1.23", "10.0.0.5"])
        self.assertEqual(urls, ["http://192.168.1.23:8787/", "http://127.0.0.1:8787/"])

    def test_service_urls_ipv6_wildcard_treated_as_wildcard(self):
        urls = bridge_mod.service_urls("::", 8787, ["192.168.1.23"])
        self.assertEqual(urls, ["http://127.0.0.1:8787/", "http://192.168.1.23:8787/"])

    def test_snapshot_includes_urls_and_lan_open(self):
        b = bridge_mod.SerialBridge(None, settings_file=self._settings_path())
        self.assertEqual(b.snapshot()["urls"], [])
        self.assertFalse(b.snapshot()["lan_open"])

        b.http_urls = ["http://127.0.0.1:8787/", "http://192.168.1.23:8787/"]
        b.lan_open = True
        snap = b.snapshot()
        self.assertEqual(snap["urls"], ["http://127.0.0.1:8787/", "http://192.168.1.23:8787/"])
        self.assertTrue(snap["lan_open"])

    def test_quiet_http_server_bind_skips_blocking_dns_getfqdn(self):
        """绑定 0.0.0.0 / 局域网地址时不得调用 socket.getfqdn，避免无 PTR 记录时阻塞 5 秒。"""
        b = bridge_mod.SerialBridge(None, settings_file=self._settings_path())
        with unittest.mock.patch(
            "socket.getfqdn",
            side_effect=AssertionError("server_bind must not trigger DNS via socket.getfqdn"),
        ):
            server = bridge_mod.QuietHTTPServer(("0.0.0.0", 0), bridge_mod.make_handler(b))
            try:
                self.assertEqual(server.server_name, "0.0.0.0")
                self.assertGreater(server.server_port, 0)
            finally:
                server.server_close()

    def _settings_path(self) -> str:
        if not hasattr(self, "_tmp"):
            self._tmp = tempfile.TemporaryDirectory()
            self.addCleanup(self._tmp.cleanup)
        return os.path.join(self._tmp.name, "settings.json")


class TestBridgeHTTPAPI(unittest.TestCase):
    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.settings_path = os.path.join(self._tmp.name, "settings.json")
        self.bridge = bridge_mod.SerialBridge(None, settings_file=self.settings_path)
        self.fake_ser = FakeSerial()
        self.bridge.ser = self.fake_ser
        self.bridge.state["connected"] = True
        self.bridge.state["ready"] = True

        self.server = bridge_mod.QuietHTTPServer(
            ("127.0.0.1", 0), bridge_mod.make_handler(self.bridge)
        )
        self.port = self.server.server_address[1]
        self.thread = threading.Thread(target=self.server.serve_forever, daemon=True)
        self.thread.start()

    def tearDown(self):
        self.server.shutdown()
        self.server.server_close()
        self.thread.join(timeout=2)
        self._tmp.cleanup()

    def _url(self, path: str) -> str:
        return f"http://127.0.0.1:{self.port}{path}"

    def _post_json(self, path: str, payload: dict) -> tuple[int, dict]:
        data = json.dumps(payload).encode("utf-8")
        req = urllib.request.Request(
            self._url(path),
            data=data,
            headers={"Content-Type": "application/json"},
            method="POST",
        )
        with urllib.request.urlopen(req, timeout=3) as resp:
            return resp.status, json.loads(resp.read().decode("utf-8"))

    def test_get_index_and_path_traversal_blocked(self):
        with urllib.request.urlopen(self._url("/"), timeout=3) as resp:
            self.assertEqual(resp.status, 200)
            body = resp.read().decode("utf-8")
            self.assertIn("<html", body.lower())

        conn = http.client.HTTPConnection("127.0.0.1", self.port, timeout=3)
        try:
            conn.request("GET", "/../bridge/bridge.py")
            resp = conn.getresponse()
            self.assertEqual(resp.status, 400)
            resp.read()
        finally:
            conn.close()

    def test_status_and_pick_drop_stop_commands(self):
        with urllib.request.urlopen(self._url("/api/status"), timeout=3) as resp:
            status = json.loads(resp.read().decode("utf-8"))
        self.assertTrue(status["connected"])
        self.assertEqual(status["watchdog"], 15000)

        code, res = self._post_json("/api/pick", {"pick_ms": 0})
        self.assertEqual(code, 200)
        self.assertTrue(res["ok"])
        self.assertEqual(self.fake_ser.written[-1], "PICK 0\n")

        code, res = self._post_json("/api/drop", {"drop_ms": 750})
        self.assertEqual(code, 200)
        self.assertTrue(res["ok"])
        self.assertEqual(self.fake_ser.written[-1], "DROP 750\n")

        code, res = self._post_json("/api/stop", {})
        self.assertEqual(code, 200)
        self.assertTrue(res["ok"])
        self.assertEqual(self.fake_ser.written[-1], "STOP\n")

    def test_settings_clamps_watchdog_and_persists(self):
        code, res = self._post_json(
            "/api/settings",
            {"pick_ms": 2000, "drop_ms": 600, "watchdog": 3000, "mode": "digital"},
        )
        self.assertEqual(code, 200)
        self.assertTrue(res["ok"])
        self.assertEqual(res["settings"]["watchdog"], bridge_mod.MIN_WATCHDOG_MS)
        self.assertEqual(res["settings"]["mode"], "digital")
        self.assertIn("SET watchdog 6000\n", self.fake_ser.written)
        self.assertIn("MODE digital\n", self.fake_ser.written)

        with open(self.settings_path, "r", encoding="utf-8") as f:
            saved = json.load(f)
        self.assertEqual(saved["watchdog"], bridge_mod.MIN_WATCHDOG_MS)
        self.assertEqual(saved["mode"], "digital")

    def test_sse_streams_initial_state(self):
        conn = http.client.HTTPConnection("127.0.0.1", self.port, timeout=3)
        try:
            conn.request("GET", "/api/events")
            resp = conn.getresponse()
            self.assertEqual(resp.status, 200)
            self.assertIn("text/event-stream", resp.getheader("Content-Type", ""))
            first_line = resp.readline().decode("utf-8").strip()
            self.assertTrue(first_line.startswith("data: "))
            payload = json.loads(first_line[len("data: "):])
            self.assertEqual(payload["type"], "state")
            self.assertTrue(payload["state"]["ready"])
        finally:
            conn.close()


if __name__ == "__main__":
    unittest.main()
