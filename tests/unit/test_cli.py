"""host/cli.py 单元测试（纯 ESP-IDF v3.1，零硬件依赖）。"""

from __future__ import annotations

import json, os, tempfile, unittest
from pathlib import Path
from typing import Any
from unittest import mock

import typer
from typer.testing import CliRunner

from host import cli

runner = CliRunner()


class FakeSerial:
    def __init__(self, responses: list[str]) -> None:
        self._responses = [line.encode("utf-8") + b"\n" for line in responses]
        self.writes: list[str] = []
        self.baudrate = cli.BAUD

    def __enter__(self) -> "FakeSerial": return self
    def __exit__(self, *args: object) -> None: return None
    def reset_input_buffer(self) -> None: return None
    def flush(self) -> None: return None
    def write(self, data: bytes) -> int: self.writes.append(data.decode("utf-8")); return len(data)
    def readline(self) -> bytes: return self._responses.pop(0) if self._responses else b""


SAMPLE_STATE = {
    "ev": "state", "device_id": "sucker-d6a8", "fw": "sucker-3.0", "board": "XIAO-ESP32C3",
    "driver_ready": True, "pump": [1, 0], "valve": [0, 0], "test": "-",
    "sensor": {"present": False, "vacuum_kpa": None, "gripped": None},
    "config": {"pick_ms": 0, "drop_ms": 800, "watchdog_ms": 15000, "mode": "servo"},
    "net": {"mode": "sta", "ssid": "TestNet", "ip": "192.168.1.50", "rssi": -42,
            "mdns": "sucker-d6a8.local", "ws_control": True, "ws_views": 2, "ws_clients": 3},
    "up": 12345,
}


def _make_fw(root: Path) -> Path:
    fw = root / "firmware"
    fw.mkdir(parents=True, exist_ok=True)
    (fw / "CMakeLists.txt").write_text("", encoding="utf-8")
    (fw / "sdkconfig.defaults").write_text("", encoding="utf-8")
    return fw


def _run_http(argv: list[str], resp: tuple[int, dict[str, Any]]) -> tuple[Any, mock.MagicMock]:
    with mock.patch.object(cli, "_http_request", return_value=resp) as m:
        return runner.invoke(cli.app, argv), m


def _run_serial(argv: list[str], responses: list[str]) -> tuple[Any, FakeSerial]:
    fake = FakeSerial(responses)
    with mock.patch.object(cli, "_open_serial", return_value=("/dev/ttyACM0", fake)):
        return runner.invoke(cli.app, argv), fake


class TestCliHelpers(unittest.TestCase):
    def test_normalize_target_supports_aliases_and_rejects_unknown(self) -> None:
        self.assertEqual(cli.normalize_target("esp32c3"), "esp32c3")
        self.assertEqual(cli.normalize_target("xiao_esp32s3"), "esp32s3")
        self.assertEqual(cli.normalize_target("C6"), "esp32c6")
        res = runner.invoke(cli.app, ["build", "-t", "esp8266"])
        self.assertEqual(res.exit_code, 2)
        self.assertIn("不支持的目标板型", res.output)

    def test_build_sdkconfig_defaults_appends_local_when_present(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            fw = Path(td)
            self.assertEqual(cli.build_sdkconfig_defaults_arg(fw, "esp32s3"), "sdkconfig.defaults;sdkconfig.defaults.esp32s3")
            (fw / "sdkconfig.local.defaults").write_text("# local\n", encoding="utf-8")
            self.assertEqual(cli.build_sdkconfig_defaults_arg(fw, "esp32s3"),
                             "sdkconfig.defaults;sdkconfig.defaults.esp32s3;sdkconfig.local.defaults")

    def test_resolve_firmware_dir_explicit_autodiscover_and_errors(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            fw = _make_fw(root)
            nested = root / "a" / "b"
            nested.mkdir(parents=True)
            self.assertEqual(cli.resolve_firmware_dir(fw), fw.resolve())

            bad = root / "bad_fw"
            bad.mkdir()
            (bad / "CMakeLists.txt").write_text("", encoding="utf-8")
            with self.assertRaises(typer.Exit) as ctx:
                cli.resolve_firmware_dir(bad)
            self.assertEqual(ctx.exception.exit_code, 2)

            with mock.patch("pathlib.Path.cwd", return_value=nested):
                self.assertEqual(cli.resolve_firmware_dir(None), fw.resolve())

            with tempfile.TemporaryDirectory() as td2:
                empty = Path(td2)
                with mock.patch("pathlib.Path.cwd", return_value=empty), \
                     mock.patch.object(cli, "__file__", str(empty / "host" / "cli.py")):
                    with self.assertRaises(typer.Exit) as ctx2:
                        cli.resolve_firmware_dir(None)
                self.assertEqual(ctx2.exception.exit_code, 2)

    def test_resolve_idf_export_paths_env_and_missing(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            idf_ok, idf_bad, fake_home = root / "idf-ok", root / "idf-bad", root / "no-home"
            for d in (idf_ok, idf_bad, fake_home):
                d.mkdir()
            exp = idf_ok / "export.sh"
            exp.write_text("#!/bin/sh\n", encoding="utf-8")

            self.assertEqual(cli.resolve_idf_export(idf_ok), exp.resolve())
            with self.assertRaises(typer.Exit) as ctx:
                cli.resolve_idf_export(idf_bad)
            self.assertEqual(ctx.exception.exit_code, 2)

            with mock.patch("shutil.which", return_value="/usr/local/bin/idf.py"):
                self.assertIsNone(cli.resolve_idf_export(None))
            with mock.patch("shutil.which", return_value=None), mock.patch.dict(os.environ, {"IDF_PATH": str(idf_ok)}, clear=False):
                self.assertEqual(cli.resolve_idf_export(None), exp)
            with mock.patch("shutil.which", return_value=None), mock.patch.dict(os.environ, {}, clear=True), \
                 mock.patch("pathlib.Path.home", return_value=fake_home):
                with self.assertRaises(typer.Exit) as ctx2:
                    cli.resolve_idf_export(None)
            self.assertEqual(ctx2.exception.exit_code, 127)


class TestCliCommands(unittest.TestCase):
    def test_help_lists_v3_commands_and_excludes_legacy_web(self) -> None:
        res = runner.invoke(cli.app, ["--help"])
        self.assertEqual(res.exit_code, 0)
        for cmd in ("build", "flash", "test-core", "monitor", "ports", "status", "pick", "drop", "stop", "jog", "config", "wifi"):
            self.assertIn(cmd, res.output)
        self.assertNotIn(" web ", res.output)

    def test_build_multi_target_invokes_idf(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            fw, calls = _make_fw(Path(td)), []
            with mock.patch.object(cli, "_run_idf", side_effect=lambda _f, a, **_: (calls.append(a), 0)[1]):
                res = runner.invoke(cli.app, ["build", "--firmware-dir", str(fw), "-t", "xiao_esp32c3", "-t", "esp32s3"])
            self.assertEqual(res.exit_code, 0, res.output)
            self.assertEqual(len(calls), 2)
            self.assertTrue({"-DIDF_TARGET=esp32c3", "build-esp32c3"} <= set(calls[0]))
            self.assertTrue({"-DIDF_TARGET=esp32s3", "build-esp32s3"} <= set(calls[1]))

    def test_flash_passes_port_and_target(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            fw, cap = _make_fw(Path(td)), []
            with mock.patch.object(cli, "_run_idf", side_effect=lambda _f, a, **_: (cap.append(a), 0)[1]):
                res = runner.invoke(cli.app, ["flash", "--firmware-dir", str(fw), "-t", "esp32c3", "-p", "/dev/ttyACM0"])
            self.assertEqual(res.exit_code, 0, res.output)
            self.assertTrue(len(cap) == 1 and "-p" in cap[0] and "/dev/ttyACM0" in cap[0] and cap[0][-1] == "flash")

    def test_status_over_http_and_serial(self) -> None:
        res, m = _run_http(["status", "--host", "10.8.0.137", "--json"], (200, SAMPLE_STATE))
        self.assertEqual(res.exit_code, 0, res.output)
        m.assert_called_once_with("10.8.0.137", "/api/v1/status")
        self.assertEqual(json.loads(res.output)["device_id"], "sucker-d6a8")

        res2, fake = _run_serial(["status"], [json.dumps(SAMPLE_STATE)])
        self.assertEqual(res2.exit_code, 0, res2.output)
        self.assertIn("sucker-d6a8", res2.output)
        self.assertEqual(json.loads(fake.writes[0]), {"cmd": "status"})

    def test_pick_distinguishes_omitted_ms_vs_explicit_zero(self) -> None:
        res1, m1 = _run_http(["pick", "--ch", "1", "--host", "10.8.0.137"], (200, {"ok": "pick", "ch": 1}))
        self.assertEqual(res1.exit_code, 0)
        m1.assert_called_once_with("10.8.0.137", "/api/v1/pick", {"ch": 1})

        res2, m2 = _run_http(["pick", "0", "--ch", "1", "--host", "10.8.0.137"], (200, {"ok": "pick", "ch": 1}))
        self.assertEqual(res2.exit_code, 0)
        m2.assert_called_once_with("10.8.0.137", "/api/v1/pick", {"ch": 1, "ms": 0})

    def test_drop_stop_jog_and_config_commands(self) -> None:
        for argv, resp, path, body in (
            (["drop", "600", "--ch", "2", "--host", "10.8.0.137"], (200, {"ok": "drop", "ch": 2}), "/api/v1/drop", {"ch": 2, "ms": 600}),
            (["stop", "--host", "10.8.0.137"], (200, {"ok": "stop"}), "/api/v1/stop", {}),
            (["jog", "p2", "1200", "--host", "10.8.0.137"], (200, {"ok": "test"}), "/api/v1/test", {"target": "P2", "ms": 1200}),
            (["config", "--watchdog-ms", "8000", "--mode", "digital", "--host", "10.8.0.137"],
             (200, {"ok": "config"}), "/api/v1/config", {"watchdog_ms": 8000, "mode": "digital"}),
        ):
            res, m = _run_http(argv, resp)
            self.assertEqual(res.exit_code, 0)
            m.assert_called_once_with("10.8.0.137", path, body)
        self.assertEqual(runner.invoke(cli.app, ["jog", "X1", "500"]).exit_code, 2)

    def test_wifi_set_and_reset_over_serial(self) -> None:
        res, fake = _run_serial(["wifi", "LabWiFi", "secret123", "--hostname", "sucker-01"], ['{"ok":"wifi","action":"set"}'])
        self.assertEqual(res.exit_code, 0, res.output)
        self.assertEqual(json.loads(fake.writes[0]),
                         {"cmd": "wifi", "action": "set", "ssid": "LabWiFi", "password": "secret123", "hostname": "sucker-01"})

        res2, fake2 = _run_serial(["wifi", "--reset"], ['{"ok":"wifi","action":"reset"}'])
        self.assertEqual(res2.exit_code, 0, res2.output)
        self.assertEqual(json.loads(fake2.writes[0]), {"cmd": "wifi", "action": "reset"})

    def test_ports_marks_preferred(self) -> None:
        with mock.patch.object(cli, "candidate_ports", return_value=["/dev/ttyUSB0", "/dev/ttyACM0"]):
            res = runner.invoke(cli.app, ["ports"])
        self.assertEqual(res.exit_code, 0)
        self.assertIn("/dev/ttyACM0  <-- 将使用", res.output)

    def test_test_core_invokes_cmake_build_and_ctest(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            fw, cmds, cmds2 = _make_fw(Path(td)), [], []
            with mock.patch("shutil.which", return_value="/usr/bin/ninja"), \
                 mock.patch.object(cli, "_run_subprocess", side_effect=lambda c, **_: (cmds.append(c), 0)[1]):
                res = runner.invoke(cli.app, ["test-core", "--firmware-dir", str(fw)])
            self.assertEqual(res.exit_code, 0, res.output)
            self.assertEqual(cmds, [
                ["cmake", "-S", str(fw / "host_test"), "-B", str(fw / "build-host-test"), "-G", "Ninja"],
                ["cmake", "--build", str(fw / "build-host-test")],
                ["ctest", "--test-dir", str(fw / "build-host-test"), "--output-on-failure", "-V"],
            ])

            with mock.patch("shutil.which", return_value=None), \
                 mock.patch.object(cli, "_run_subprocess", side_effect=lambda c, **_: (cmds2.append(c), 1 if "--build" in c else 0)[1]):
                res2 = runner.invoke(cli.app, ["test-core", "--firmware-dir", str(fw)])
            self.assertEqual(res2.exit_code, 1)
            self.assertTrue(len(cmds2) == 2 and "-G" not in cmds2[0])

    def test_status_json_and_formatted_with_active_test_and_sensor(self) -> None:
        rich = {**SAMPLE_STATE, "test": "P2", "sensor": {"present": True, "vacuum_kpa": -62.5, "gripped": True}}
        res_j, _ = _run_http(["status", "--host", "sucker-d6a8.local", "--json"], (200, rich))
        self.assertEqual(res_j.exit_code, 0, res_j.output)
        self.assertEqual(json.loads(res_j.output)["test"], "P2")
        self.assertEqual(json.loads(res_j.output)["sensor"], {"present": True, "vacuum_kpa": -62.5, "gripped": True})

        res_f, _ = _run_http(["status", "--host", "sucker-d6a8.local"], (200, rich))
        self.assertIn("单路点动 : P2", res_f.output)
        self.assertIn("负压传感 : vacuum_kpa=-62.5, gripped=True", res_f.output)

        res_p, _ = _run_http(["status", "--host", "sucker-d6a8.local"], (200, SAMPLE_STATE))
        self.assertNotIn("单路点动", res_p.output)
        self.assertNotIn("负压传感", res_p.output)

    def test_error_exit_codes_for_invalid_arguments(self) -> None:
        cases = [
            (["pick", "--", "-1"], "时长不能为负数"), (["drop", "--", "-5"], "时长不能为负数"),
            (["pick", "--ch", "0"], "无效通道"), (["drop", "--ch", "abc"], "无效通道"),
            (["jog", "P1", "0"], "1..10000"), (["jog", "P1", "10001"], "1..10000"),
            (["config"], "请至少提供一个要修改的参数"), (["config", "--pick-ms", "-1"], "pick-ms 不能为负数"),
            (["config", "--drop-ms", "-1"], "drop-ms 不能为负数"), (["config", "--watchdog-ms", "-1"], "watchdog-ms 不能为负数"),
            (["config", "--mode", "pwm"], "servo 或 digital"), (["wifi"], "请提供 SSID"),
        ]
        for argv, msg in cases:
            with self.subTest(argv=argv):
                res = runner.invoke(cli.app, argv)
                self.assertEqual(res.exit_code, 2, f"argv={argv}, out={res.output!r}")
                self.assertIn(msg, res.output)

    def test_http_non_200_returns_exit_code_1(self) -> None:
        for argv, resp in (
            (["status", "--host", "10.0.0.2"], (503, {"err": "timeout"})),
            (["pick", "--host", "10.0.0.2"], (400, {"err": "invalid_channel"})),
            (["drop", "--host", "10.0.0.2"], (400, {"err": "invalid_channel"})),
            (["stop", "--host", "10.0.0.2"], (503, {"err": "queue_full"})),
            (["jog", "P1", "500", "--host", "10.0.0.2"], (400, {"err": "invalid_target"})),
            (["config", "--drop-ms", "500", "--host", "10.0.0.2"], (400, {"err": "invalid_param"})),
            (["wifi", "LabNet", "pass1234", "--host", "10.0.0.2"], (503, {"err": "wifi_unavailable"})),
        ):
            with self.subTest(argv=argv):
                res, _ = _run_http(argv, resp)
                self.assertEqual(res.exit_code, 1, f"argv={argv}, out={res.output!r}")

    def test_missing_serial_port_returns_exit_code_2(self) -> None:
        for argv in (["status"], ["pick"], ["drop"], ["stop"], ["jog", "P1"], ["config", "--drop-ms", "800"], ["wifi", "--reset"], ["monitor"]):
            with self.subTest(argv=argv), mock.patch.object(cli, "find_port", return_value=None):
                res = runner.invoke(cli.app, argv)
                self.assertEqual(res.exit_code, 2, f"argv={argv}, out={res.output!r}")
                self.assertIn("未发现可用串口设备", res.output)

    def test_serial_error_reply_returns_exit_code_1(self) -> None:
        for argv in (["pick", "--ch", "9"], ["drop", "--ch", "9"], ["stop"], ["jog", "P1", "500"], ["config", "--drop-ms", "800"], ["wifi", "LabNet", "pass1234"]):
            with self.subTest(argv=argv):
                res, _ = _run_serial(argv, ['{"err":"invalid_channel","detail":"ch out of range"}'])
                self.assertEqual(res.exit_code, 1, f"argv={argv}, out={res.output!r}")
        res_st, _ = _run_serial(["status"], ["READY"])
        self.assertEqual(res_st.exit_code, 1)
        self.assertIn("未收到状态 JSON", res_st.output)

    def test_status_displays_ws_control_and_ws_views_and_handles_legacy_missing_fields(self) -> None:
        res, _ = _run_http(["status", "--host", "10.8.0.137"], (200, SAMPLE_STATE))
        self.assertTrue(res.exit_code == 0 and "ws_control=True" in res.output and "ws_views=2" in res.output)

        legacy = json.loads(json.dumps(SAMPLE_STATE))
        legacy["net"].pop("ws_control")
        legacy["net"].pop("ws_views")
        res2, _ = _run_http(["status", "--host", "10.8.0.137"], (200, legacy))
        self.assertTrue(res2.exit_code == 0 and "ws_control=False" in res2.output and "ws_views=0" in res2.output)

    def test_http_409_control_busy_returns_exit_code_1_while_stop_and_status_succeed(self) -> None:
        busy = (409, {"err": "control_busy", "detail": "a WebSocket control client is active"})
        for argv in (
            ["pick", "--ch", "1", "--host", "10.8.0.137"], ["drop", "800", "--ch", "1", "--host", "10.8.0.137"],
            ["jog", "P1", "500", "--host", "10.8.0.137"], ["config", "--drop-ms", "600", "--host", "10.8.0.137"],
            ["wifi", "--reset", "--host", "10.8.0.137"],
        ):
            with self.subTest(argv=argv):
                res, _ = _run_http(argv, busy)
                self.assertTrue(res.exit_code == 1 and "control_busy" in res.output)
        res_stop, _ = _run_http(["stop", "--host", "10.8.0.137"], (200, {"ok": "stop"}))
        self.assertEqual(res_stop.exit_code, 0, res_stop.output)

    def test_monitor_streams_lines_and_exits_cleanly_on_keyboard_interrupt(self) -> None:
        class InterruptSerial(FakeSerial):
            def readline(self) -> bytes:
                if self._responses:
                    return self._responses.pop(0)
                raise KeyboardInterrupt()
        with mock.patch.object(cli, "_open_serial", return_value=("/dev/ttyACM0", InterruptSerial(['{"ev":"state","pump":[0,0]}']))):
            res = runner.invoke(cli.app, ["monitor", "-b", "115200"])
        self.assertTrue(res.exit_code == 0 and '{"ev":"state","pump":[0,0]}' in res.output)

    def test_build_and_flash_propagate_idf_failure_exit_code(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            fw = _make_fw(Path(td))
            with mock.patch.object(cli, "_run_idf", return_value=2):
                self.assertEqual(runner.invoke(cli.app, ["build", "--firmware-dir", str(fw), "-t", "esp32c3"]).exit_code, 2)
                self.assertEqual(runner.invoke(cli.app, ["flash", "--firmware-dir", str(fw), "-t", "esp32c3", "-p", "/dev/ttyACM0"]).exit_code, 2)


if __name__ == "__main__":
    unittest.main()
