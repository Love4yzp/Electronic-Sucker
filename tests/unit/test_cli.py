#!/usr/bin/env python3
"""Unit tests for the Typer CLI (host/cli.py, no hardware required)."""

from __future__ import annotations

import json
import unittest
from pathlib import Path
from unittest import mock

from typer.testing import CliRunner

from host import cli as cli_mod

runner = CliRunner()


class FakeSerialSession:
    """In-memory serial stub supporting context manager and canned reply lines."""

    def __init__(self, replies: list[bytes]):
        self._replies = list(replies)
        self.written: list[str] = []

    def __enter__(self):
        return self

    def __exit__(self, exc_type, exc, tb):
        return False

    def write(self, data: bytes) -> int:
        self.written.append(data.decode("ascii"))
        return len(data)

    def flush(self) -> None:
        pass

    def readline(self) -> bytes:
        if self._replies:
            return self._replies.pop(0)
        return b""


class TestCliCommands(unittest.TestCase):
    def test_help_lists_expected_commands_and_excludes_test(self):
        res = runner.invoke(cli_mod.app, ["--help"])
        self.assertEqual(res.exit_code, 0, res.output)
        for name in ("web", "build", "flash", "monitor", "ports", "status", "pick", "drop", "stop", "jog"):
            self.assertIn(name, res.output)
        self.assertNotRegex(res.output, r"\btest\s")

    def test_build_default_and_multi_env(self):
        fw_dir = Path("/tmp/fake-fw")
        with (
            mock.patch.object(cli_mod, "_resolve_pio", return_value=["pio"]),
            mock.patch.object(cli_mod, "_resolve_firmware_dir", return_value=fw_dir),
            mock.patch.object(cli_mod, "_run_subprocess", return_value=0) as run_mock,
        ):
            res = runner.invoke(cli_mod.app, ["build"])
            self.assertEqual(res.exit_code, 0, res.output)
            run_mock.assert_called_once_with(["pio", "run", "-d", str(fw_dir), "-e", "xiao_esp32c3"])

            run_mock.reset_mock()
            res2 = runner.invoke(cli_mod.app, ["build", "-e", "xiao_esp32c3", "-e", "xiao_esp32s3"])
            self.assertEqual(res2.exit_code, 0, res2.output)
            run_mock.assert_called_once_with(
                ["pio", "run", "-d", str(fw_dir), "-e", "xiao_esp32c3", "-e", "xiao_esp32s3"]
            )

    def test_flash_with_env_and_port(self):
        fw_dir = Path("/tmp/fake-fw")
        with (
            mock.patch.object(cli_mod, "_resolve_pio", return_value=["uvx", "--from", "platformio", "pio"]),
            mock.patch.object(cli_mod, "_resolve_firmware_dir", return_value=fw_dir),
            mock.patch.object(cli_mod, "_run_subprocess", return_value=0) as run_mock,
        ):
            res = runner.invoke(cli_mod.app, ["flash", "-e", "xiao_esp32s3", "-p", "/dev/ttyACM0"])
            self.assertEqual(res.exit_code, 0, res.output)
            run_mock.assert_called_once_with(
                [
                    "uvx",
                    "--from",
                    "platformio",
                    "pio",
                    "run",
                    "-d",
                    str(fw_dir),
                    "-e",
                    "xiao_esp32s3",
                    "-t",
                    "upload",
                    "--upload-port",
                    "/dev/ttyACM0",
                ]
            )

    def test_monitor_passes_baud_and_port_and_allows_ctrl_c(self):
        fw_dir = Path("/tmp/fake-fw")
        with (
            mock.patch.object(cli_mod, "_resolve_pio", return_value=["pio"]),
            mock.patch.object(cli_mod, "_resolve_firmware_dir", return_value=fw_dir),
            mock.patch.object(cli_mod.bridge_mod, "find_port", return_value="/dev/ttyACM1"),
            mock.patch.object(cli_mod, "_run_subprocess", return_value=0) as run_mock,
        ):
            res = runner.invoke(cli_mod.app, ["monitor"])
            self.assertEqual(res.exit_code, 0, res.output)
            run_mock.assert_called_once_with(
                ["pio", "device", "monitor", "-d", str(fw_dir), "-e", "xiao_esp32c3", "-b", "115200", "-p", "/dev/ttyACM1"],
                allow_ctrl_c=True,
            )

    def test_web_delegates_to_bridge_serve_with_lan_default_and_no_lan_override(self):
        with mock.patch.object(cli_mod.bridge_mod, "serve", return_value=0) as serve_mock:
            res = runner.invoke(cli_mod.app, ["web"])
            self.assertEqual(res.exit_code, 0, res.output)
            serve_mock.assert_called_once_with(
                port=None,
                http_port=8787,
                host="127.0.0.1",
                lan=True,
                config=None,
                open_browser=False,
            )

            serve_mock.reset_mock()
            res2 = runner.invoke(cli_mod.app, ["web", "--no-lan", "--open", "-p", "/dev/ttyACM0", "--http-port", "9000"])
            self.assertEqual(res2.exit_code, 0, res2.output)
            serve_mock.assert_called_once_with(
                port="/dev/ttyACM0",
                http_port=9000,
                host="127.0.0.1",
                lan=False,
                config=None,
                open_browser=True,
            )

            serve_mock.reset_mock()
            res3 = runner.invoke(cli_mod.app, ["web", "--host", "100.155.52.30"])
            self.assertEqual(res3.exit_code, 0, res3.output)
            serve_mock.assert_called_once_with(
                port=None,
                http_port=8787,
                host="100.155.52.30",
                lan=True,
                config=None,
                open_browser=False,
            )

    def test_ports_lists_candidates_and_marks_preferred(self):
        with (
            mock.patch.object(cli_mod.bridge_mod, "candidate_ports", return_value=["/dev/ttyACM0", "/dev/ttyUSB0"]),
            mock.patch.object(cli_mod.bridge_mod, "find_port", return_value="/dev/ttyACM0"),
        ):
            res = runner.invoke(cli_mod.app, ["ports"])
            self.assertEqual(res.exit_code, 0, res.output)
            self.assertIn("/dev/ttyACM0  <-- 将使用", res.output)
            self.assertIn("/dev/ttyUSB0", res.output)

    def test_status_prefers_web_api_and_supports_json(self):
        fake_snap = {
            "port": "/dev/ttyACM0",
            "connected": True,
            "ready": True,
            "pump": 1,
            "valve": 0,
            "mode": "servo",
            "pick_ms": 0,
            "drop_ms": 800,
            "watchdog": 15000,
        }
        with (
            mock.patch.object(cli_mod, "_http_request", return_value=fake_snap) as http_mock,
            mock.patch.object(cli_mod, "_open_serial") as serial_mock,
        ):
            res = runner.invoke(cli_mod.app, ["status"])
            self.assertEqual(res.exit_code, 0, res.output)
            self.assertIn("吸取中 (pump=1)", res.output)
            self.assertIn("via" if "via" in res.output else "web (", res.output)
            serial_mock.assert_not_called()
            http_mock.assert_called_once()

            res_json = runner.invoke(cli_mod.app, ["status", "--json"])
            self.assertEqual(res_json.exit_code, 0, res_json.output)
            parsed = json.loads(res_json.output)
            self.assertEqual(parsed["pump"], 1)

    def test_status_falls_back_to_serial_when_web_unreachable(self):
        fake_ser = FakeSerialSession(
            [
                b"PONG\n",
                b'{"ev":"state","pump":0,"valve":1,"pick_ms":0,"drop_ms":800,"watchdog":15000,"mode":"servo","test":"-","up":100}\n',
            ]
        )
        with (
            mock.patch.object(cli_mod, "_http_request", return_value=None),
            mock.patch.object(cli_mod, "_open_serial", return_value=("/dev/ttyACM0", fake_ser)),
        ):
            res = runner.invoke(cli_mod.app, ["status"])
            self.assertEqual(res.exit_code, 0, res.output)
            self.assertIn("serial (/dev/ttyACM0)", res.output)
            self.assertIn("放气中 (valve=1)", res.output)
            self.assertEqual(fake_ser.written, ["PING\n", "STATUS\n"])

    def test_pick_drop_stop_use_web_api_when_available(self):
        with mock.patch.object(cli_mod, "_http_request", return_value={"ok": True, "drop_ms": 800}) as http_mock:
            r1 = runner.invoke(cli_mod.app, ["pick", "500"])
            r2 = runner.invoke(cli_mod.app, ["drop", "600"])
            r3 = runner.invoke(cli_mod.app, ["stop"])
            self.assertEqual(r1.exit_code, 0, r1.output)
            self.assertEqual(r2.exit_code, 0, r2.output)
            self.assertEqual(r3.exit_code, 0, r3.output)
            self.assertEqual(
                http_mock.call_args_list,
                [
                    mock.call(cli_mod.DEFAULT_HTTP_URL, "/api/pick", {"pick_ms": 500}),
                    mock.call(cli_mod.DEFAULT_HTTP_URL, "/api/drop", {"drop_ms": 600}),
                    mock.call(cli_mod.DEFAULT_HTTP_URL, "/api/stop", {}),
                ],
            )

    def test_jog_validates_target_and_sends_test_command(self):
        bad = runner.invoke(cli_mod.app, ["jog", "X9", "500"])
        self.assertEqual(bad.exit_code, 2)

        bad_ms = runner.invoke(cli_mod.app, ["jog", "P1", "20000"])
        self.assertEqual(bad_ms.exit_code, 2)

        fake_ser = FakeSerialSession(
            [
                b"PONG\n",
                b'{"ok":"TEST"}\n',
                b'{"ev":"state","pump":0,"valve":0,"pick_ms":0,"drop_ms":800,"watchdog":15000,"mode":"servo","test":"P1","up":200}\n',
            ]
        )
        with mock.patch.object(cli_mod, "_open_serial", return_value=("/dev/ttyACM0", fake_ser)):
            ok = runner.invoke(cli_mod.app, ["jog", "p1", "1500"])
            self.assertEqual(ok.exit_code, 0, ok.output)
            self.assertEqual(fake_ser.written, ["PING\n", "TEST P1 1500\n"])


if __name__ == "__main__":
    unittest.main()
