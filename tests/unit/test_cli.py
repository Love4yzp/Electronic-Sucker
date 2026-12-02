"""host/cli.py 单元测试（纯 ESP-IDF v3.0，零硬件依赖）。"""

from __future__ import annotations

import json
import os
import tempfile
import unittest
from pathlib import Path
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

    def __enter__(self) -> "FakeSerial":
        return self

    def __exit__(self, *args: object) -> None:
        return None

    def reset_input_buffer(self) -> None:
        return None

    def write(self, data: bytes) -> int:
        self.writes.append(data.decode("utf-8"))
        return len(data)

    def flush(self) -> None:
        return None

    def readline(self) -> bytes:
        if self._responses:
            return self._responses.pop(0)
        return b""


SAMPLE_STATE = {
    "ev": "state",
    "device_id": "sucker-d6a8",
    "fw": "sucker-3.0",
    "board": "XIAO-ESP32C3",
    "driver_ready": True,
    "pump": [1, 0],
    "valve": [0, 0],
    "test": "-",
    "sensor": {"present": False, "vacuum_kpa": None, "gripped": None},
    "config": {"pick_ms": 0, "drop_ms": 800, "watchdog_ms": 15000, "mode": "servo"},
    "net": {
        "mode": "sta",
        "ssid": "TestNet",
        "ip": "192.168.1.50",
        "rssi": -42,
        "mdns": "sucker-d6a8.local",
        "ws_control": True,
        "ws_views": 2,
        "ws_clients": 3,
    },
    "up": 12345,
}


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
            self.assertEqual(
                cli.build_sdkconfig_defaults_arg(fw, "esp32s3"),
                "sdkconfig.defaults;sdkconfig.defaults.esp32s3",
            )
            (fw / "sdkconfig.local.defaults").write_text("# local\n", encoding="utf-8")
            self.assertEqual(
                cli.build_sdkconfig_defaults_arg(fw, "esp32s3"),
                "sdkconfig.defaults;sdkconfig.defaults.esp32s3;sdkconfig.local.defaults",
            )

    def test_resolve_firmware_dir_explicit_autodiscover_and_errors(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            fw = root / "firmware"
            fw.mkdir()
            (fw / "CMakeLists.txt").write_text("", encoding="utf-8")
            (fw / "sdkconfig.defaults").write_text("", encoding="utf-8")
            nested = root / "a" / "b"
            nested.mkdir(parents=True)

            # 1) 显式合法目录
            self.assertEqual(cli.resolve_firmware_dir(fw), fw.resolve())

            # 2) 显式非法目录（缺 sdkconfig.defaults）-> Exit(2)
            bad = root / "bad_fw"
            bad.mkdir()
            (bad / "CMakeLists.txt").write_text("", encoding="utf-8")
            with self.assertRaises(typer.Exit) as ctx:
                cli.resolve_firmware_dir(bad)
            self.assertEqual(ctx.exception.exit_code, 2)

            # 3) 从嵌套子目录自动向上定位
            with mock.patch("pathlib.Path.cwd", return_value=nested):
                self.assertEqual(cli.resolve_firmware_dir(None), fw.resolve())

            # 4) 找不到固件目录 -> Exit(2)
            with tempfile.TemporaryDirectory() as td_empty:
                empty = Path(td_empty)
                fake_cli_file = empty / "host" / "cli.py"
                with (
                    mock.patch("pathlib.Path.cwd", return_value=empty),
                    mock.patch.object(cli, "__file__", str(fake_cli_file)),
                ):
                    with self.assertRaises(typer.Exit) as ctx2:
                        cli.resolve_firmware_dir(None)
                self.assertEqual(ctx2.exception.exit_code, 2)

    def test_resolve_idf_export_paths_env_and_missing(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            idf_ok = root / "idf-ok"
            idf_ok.mkdir()
            exp = idf_ok / "export.sh"
            exp.write_text("#!/bin/sh\n", encoding="utf-8")

            # 1) 显式合法 IDF 目录
            self.assertEqual(cli.resolve_idf_export(idf_ok), exp.resolve())

            # 2) 显式非法 IDF 目录 -> Exit(2)
            idf_bad = root / "idf-bad"
            idf_bad.mkdir()
            with self.assertRaises(typer.Exit) as ctx:
                cli.resolve_idf_export(idf_bad)
            self.assertEqual(ctx.exception.exit_code, 2)

            # 3) idf.py 已在 PATH 中 -> 返回 None
            with mock.patch("shutil.which", return_value="/usr/local/bin/idf.py"):
                self.assertIsNone(cli.resolve_idf_export(None))

            # 4) 通过 IDF_PATH 环境变量定位
            with (
                mock.patch("shutil.which", return_value=None),
                mock.patch.dict(os.environ, {"IDF_PATH": str(idf_ok)}, clear=False),
            ):
                self.assertEqual(cli.resolve_idf_export(None), exp)

            # 5) 全部候选路径不存在 -> Exit(127)
            fake_home = root / "no-home"
            fake_home.mkdir()
            with (
                mock.patch("shutil.which", return_value=None),
                mock.patch.dict(os.environ, {}, clear=True),
                mock.patch("pathlib.Path.home", return_value=fake_home),
            ):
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
            fw = Path(td)
            (fw / "CMakeLists.txt").write_text("", encoding="utf-8")
            (fw / "sdkconfig.defaults").write_text("", encoding="utf-8")

            calls: list[list[str]] = []

            def fake_run_idf(fw_dir: Path, idf_args: list[str], **kwargs: object) -> int:
                calls.append(idf_args)
                return 0

            with mock.patch.object(cli, "_run_idf", side_effect=fake_run_idf):
                res = runner.invoke(
                    cli.app,
                    ["build", "--firmware-dir", str(fw), "-t", "xiao_esp32c3", "-t", "esp32s3"],
                )

            self.assertEqual(res.exit_code, 0, res.output)
            self.assertEqual(len(calls), 2)
            self.assertIn("-DIDF_TARGET=esp32c3", calls[0])
            self.assertIn("build-esp32c3", calls[0])
            self.assertIn("-DIDF_TARGET=esp32s3", calls[1])
            self.assertIn("build-esp32s3", calls[1])

    def test_flash_passes_port_and_target(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            fw = Path(td)
            (fw / "CMakeLists.txt").write_text("", encoding="utf-8")
            (fw / "sdkconfig.defaults").write_text("", encoding="utf-8")

            captured: list[list[str]] = []

            def fake_run_idf(fw_dir: Path, idf_args: list[str], **kwargs: object) -> int:
                captured.append(idf_args)
                return 0

            with mock.patch.object(cli, "_run_idf", side_effect=fake_run_idf):
                res = runner.invoke(
                    cli.app,
                    ["flash", "--firmware-dir", str(fw), "-t", "esp32c3", "-p", "/dev/ttyACM0"],
                )

            self.assertEqual(res.exit_code, 0, res.output)
            self.assertEqual(len(captured), 1)
            self.assertIn("-p", captured[0])
            self.assertIn("/dev/ttyACM0", captured[0])
            self.assertEqual(captured[0][-1], "flash")

    def test_status_over_http_and_serial(self) -> None:
        with mock.patch.object(cli, "_http_request", return_value=(200, SAMPLE_STATE)) as m_http:
            res = runner.invoke(cli.app, ["status", "--host", "10.8.0.137", "--json"])
        self.assertEqual(res.exit_code, 0, res.output)
        m_http.assert_called_once_with("10.8.0.137", "/api/v1/status")
        self.assertEqual(json.loads(res.output)["device_id"], "sucker-d6a8")

        fake_ser = FakeSerial([json.dumps(SAMPLE_STATE)])
        with mock.patch.object(cli, "_open_serial", return_value=("/dev/ttyACM0", fake_ser)):
            res2 = runner.invoke(cli.app, ["status"])
        self.assertEqual(res2.exit_code, 0, res2.output)
        self.assertIn("sucker-d6a8", res2.output)
        self.assertEqual(json.loads(fake_ser.writes[0]), {"cmd": "status"})

    def test_pick_distinguishes_omitted_ms_vs_explicit_zero(self) -> None:
        with mock.patch.object(cli, "_http_request", return_value=(200, {"ok": "pick", "ch": 1})) as m_http:
            res1 = runner.invoke(cli.app, ["pick", "--ch", "1", "--host", "10.8.0.137"])
        self.assertEqual(res1.exit_code, 0)
        m_http.assert_called_once_with("10.8.0.137", "/api/v1/pick", {"ch": 1})

        with mock.patch.object(cli, "_http_request", return_value=(200, {"ok": "pick", "ch": 1})) as m_http2:
            res2 = runner.invoke(cli.app, ["pick", "0", "--ch", "1", "--host", "10.8.0.137"])
        self.assertEqual(res2.exit_code, 0)
        m_http2.assert_called_once_with("10.8.0.137", "/api/v1/pick", {"ch": 1, "ms": 0})

    def test_drop_stop_jog_and_config_commands(self) -> None:
        with mock.patch.object(cli, "_http_request", return_value=(200, {"ok": "drop", "ch": 2})) as m_drop:
            res = runner.invoke(cli.app, ["drop", "600", "--ch", "2", "--host", "10.8.0.137"])
        self.assertEqual(res.exit_code, 0)
        m_drop.assert_called_once_with("10.8.0.137", "/api/v1/drop", {"ch": 2, "ms": 600})

        with mock.patch.object(cli, "_http_request", return_value=(200, {"ok": "stop"})) as m_stop:
            res = runner.invoke(cli.app, ["stop", "--host", "10.8.0.137"])
        self.assertEqual(res.exit_code, 0)
        m_stop.assert_called_once_with("10.8.0.137", "/api/v1/stop", {})

        with mock.patch.object(cli, "_http_request", return_value=(200, {"ok": "test"})) as m_jog:
            res = runner.invoke(cli.app, ["jog", "p2", "1200", "--host", "10.8.0.137"])
        self.assertEqual(res.exit_code, 0)
        m_jog.assert_called_once_with("10.8.0.137", "/api/v1/test", {"target": "P2", "ms": 1200})

        bad_jog = runner.invoke(cli.app, ["jog", "X1", "500"])
        self.assertEqual(bad_jog.exit_code, 2)

        with mock.patch.object(cli, "_http_request", return_value=(200, {"ok": "config"})) as m_cfg:
            res = runner.invoke(
                cli.app,
                ["config", "--watchdog-ms", "8000", "--mode", "digital", "--host", "10.8.0.137"],
            )
        self.assertEqual(res.exit_code, 0)
        m_cfg.assert_called_once_with(
            "10.8.0.137", "/api/v1/config", {"watchdog_ms": 8000, "mode": "digital"}
        )

    def test_wifi_set_and_reset_over_serial(self) -> None:
        fake_ser = FakeSerial(['{"ok":"wifi","action":"set"}'])
        with mock.patch.object(cli, "_open_serial", return_value=("/dev/ttyACM0", fake_ser)):
            res = runner.invoke(cli.app, ["wifi", "LabWiFi", "secret123", "--hostname", "sucker-01"])
        self.assertEqual(res.exit_code, 0, res.output)
        sent = json.loads(fake_ser.writes[0])
        self.assertEqual(
            sent,
            {
                "cmd": "wifi",
                "action": "set",
                "ssid": "LabWiFi",
                "password": "secret123",
                "hostname": "sucker-01",
            },
        )

        fake_ser2 = FakeSerial(['{"ok":"wifi","action":"reset"}'])
        with mock.patch.object(cli, "_open_serial", return_value=("/dev/ttyACM0", fake_ser2)):
            res2 = runner.invoke(cli.app, ["wifi", "--reset"])
        self.assertEqual(res2.exit_code, 0, res2.output)
        self.assertEqual(json.loads(fake_ser2.writes[0]), {"cmd": "wifi", "action": "reset"})

    def test_ports_marks_preferred(self) -> None:
        with mock.patch.object(cli, "candidate_ports", return_value=["/dev/ttyUSB0", "/dev/ttyACM0"]):
            res = runner.invoke(cli.app, ["ports"])
        self.assertEqual(res.exit_code, 0)
        self.assertIn("/dev/ttyACM0  <-- 将使用", res.output)

    def test_test_core_invokes_cmake_build_and_ctest(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            fw = Path(td)
            (fw / "CMakeLists.txt").write_text("", encoding="utf-8")
            (fw / "sdkconfig.defaults").write_text("", encoding="utf-8")

            # 1) 有 Ninja 时使用 -G Ninja，依次跑 configure -> build -> ctest
            cmds: list[list[str]] = []

            def fake_subproc(cmd: list[str], **kwargs: object) -> int:
                cmds.append(cmd)
                return 0

            with (
                mock.patch("shutil.which", return_value="/usr/bin/ninja"),
                mock.patch.object(cli, "_run_subprocess", side_effect=fake_subproc),
            ):
                res = runner.invoke(cli.app, ["test-core", "--firmware-dir", str(fw)])

            self.assertEqual(res.exit_code, 0, res.output)
            self.assertEqual(len(cmds), 3)
            self.assertEqual(
                cmds[0],
                ["cmake", "-S", str(fw / "host_test"), "-B", str(fw / "build-host-test"), "-G", "Ninja"],
            )
            self.assertEqual(cmds[1], ["cmake", "--build", str(fw / "build-host-test")])
            self.assertEqual(cmds[2], ["ctest", "--test-dir", str(fw / "build-host-test"), "--output-on-failure", "-V"])

            # 2) 无 Ninja 时不传 -G Ninja；且若 build 失败则提前终止并透传退出码
            cmds_no_ninja: list[list[str]] = []

            def fake_fail_on_build(cmd: list[str], **kwargs: object) -> int:
                cmds_no_ninja.append(cmd)
                return 1 if "--build" in cmd else 0

            with (
                mock.patch("shutil.which", return_value=None),
                mock.patch.object(cli, "_run_subprocess", side_effect=fake_fail_on_build),
            ):
                res2 = runner.invoke(cli.app, ["test-core", "--firmware-dir", str(fw)])

            self.assertEqual(res2.exit_code, 1)
            self.assertEqual(len(cmds_no_ninja), 2)
            self.assertNotIn("-G", cmds_no_ninja[0])

    def test_status_json_and_formatted_with_active_test_and_sensor(self) -> None:
        rich_state = {
            **SAMPLE_STATE,
            "test": "P2",
            "sensor": {"present": True, "vacuum_kpa": -62.5, "gripped": True},
        }
        # 1) --json 模式输出原始 JSON
        with mock.patch.object(cli, "_http_request", return_value=(200, rich_state)):
            res_json = runner.invoke(cli.app, ["status", "--host", "sucker-d6a8.local", "--json"])
        self.assertEqual(res_json.exit_code, 0, res_json.output)
        parsed = json.loads(res_json.output)
        self.assertEqual(parsed["test"], "P2")
        self.assertEqual(parsed["sensor"], {"present": True, "vacuum_kpa": -62.5, "gripped": True})

        # 2) 格式化输出必须包含 单路点动 与 负压传感 两个条件分支
        with mock.patch.object(cli, "_http_request", return_value=(200, rich_state)):
            res_fmt = runner.invoke(cli.app, ["status", "--host", "sucker-d6a8.local"])
        self.assertEqual(res_fmt.exit_code, 0, res_fmt.output)
        self.assertIn("单路点动 : P2", res_fmt.output)
        self.assertIn("负压传感 : vacuum_kpa=-62.5, gripped=True", res_fmt.output)

        # 3) 正常态（test == "-" 且 sensor.present == False）不应显示这两行
        with mock.patch.object(cli, "_http_request", return_value=(200, SAMPLE_STATE)):
            res_plain = runner.invoke(cli.app, ["status", "--host", "sucker-d6a8.local"])
        self.assertEqual(res_plain.exit_code, 0, res_plain.output)
        self.assertNotIn("单路点动", res_plain.output)
        self.assertNotIn("负压传感", res_plain.output)

    def test_error_exit_codes_for_invalid_arguments(self) -> None:
        cases = [
            (["pick", "--", "-1"], "时长不能为负数"),
            (["drop", "--", "-5"], "时长不能为负数"),
            (["pick", "--ch", "0"], "无效通道"),
            (["drop", "--ch", "abc"], "无效通道"),
            (["jog", "P1", "0"], "1..10000"),
            (["jog", "P1", "10001"], "1..10000"),
            (["config"], "请至少提供一个要修改的参数"),
            (["config", "--pick-ms", "-1"], "pick-ms 不能为负数"),
            (["config", "--drop-ms", "-1"], "drop-ms 不能为负数"),
            (["config", "--watchdog-ms", "-1"], "watchdog-ms 不能为负数"),
            (["config", "--mode", "pwm"], "servo 或 digital"),
            (["wifi"], "请提供 SSID"),
        ]
        for argv, expected_msg in cases:
            with self.subTest(argv=argv):
                res = runner.invoke(cli.app, argv)
                self.assertEqual(res.exit_code, 2, f"argv={argv}, out={res.output!r}")
                self.assertIn(expected_msg, res.output)

    def test_http_non_200_returns_exit_code_1(self) -> None:
        http_cases = [
            (["status", "--host", "10.0.0.2"], (503, {"err": "timeout"})),
            (["pick", "--host", "10.0.0.2"], (400, {"err": "invalid_channel"})),
            (["drop", "--host", "10.0.0.2"], (400, {"err": "invalid_channel"})),
            (["stop", "--host", "10.0.0.2"], (503, {"err": "queue_full"})),
            (["jog", "P1", "500", "--host", "10.0.0.2"], (400, {"err": "invalid_target"})),
            (["config", "--drop-ms", "500", "--host", "10.0.0.2"], (400, {"err": "invalid_param"})),
            (["wifi", "LabNet", "pass1234", "--host", "10.0.0.2"], (503, {"err": "wifi_unavailable"})),
        ]
        for argv, resp in http_cases:
            with self.subTest(argv=argv):
                with mock.patch.object(cli, "_http_request", return_value=resp):
                    res = runner.invoke(cli.app, argv)
                self.assertEqual(res.exit_code, 1, f"argv={argv}, out={res.output!r}")

    def test_missing_serial_port_returns_exit_code_2(self) -> None:
        for argv in (["status"], ["pick"], ["drop"], ["stop"], ["jog", "P1"], ["config", "--drop-ms", "800"], ["wifi", "--reset"], ["monitor"]):
            with self.subTest(argv=argv):
                with mock.patch.object(cli, "find_port", return_value=None):
                    res = runner.invoke(cli.app, argv)
                self.assertEqual(res.exit_code, 2, f"argv={argv}, out={res.output!r}")
                self.assertIn("未发现可用串口设备", res.output)

    def test_serial_error_reply_returns_exit_code_1(self) -> None:
        serial_cases = [
            ["pick", "--ch", "9"],
            ["drop", "--ch", "9"],
            ["stop"],
            ["jog", "P1", "500"],
            ["config", "--drop-ms", "800"],
            ["wifi", "LabNet", "pass1234"],
        ]
        for argv in serial_cases:
            with self.subTest(argv=argv):
                fake_ser = FakeSerial(['{"err":"invalid_channel","detail":"ch out of range"}'])
                with mock.patch.object(cli, "_open_serial", return_value=("/dev/ttyACM0", fake_ser)):
                    res = runner.invoke(cli.app, argv)
                self.assertEqual(res.exit_code, 1, f"argv={argv}, out={res.output!r}")

        # status 串口无有效 state JSON 返回码 1
        fake_empty = FakeSerial(["READY"])
        with mock.patch.object(cli, "_open_serial", return_value=("/dev/ttyACM0", fake_empty)):
            res_st = runner.invoke(cli.app, ["status"])
        self.assertEqual(res_st.exit_code, 1)
        self.assertIn("未收到状态 JSON", res_st.output)

    def test_status_displays_ws_control_and_ws_views_and_handles_legacy_missing_fields(self) -> None:
        with mock.patch.object(cli, "_http_request", return_value=(200, SAMPLE_STATE)):
            res = runner.invoke(cli.app, ["status", "--host", "10.8.0.137"])
        self.assertEqual(res.exit_code, 0, res.output)
        self.assertIn("ws_control=True", res.output)
        self.assertIn("ws_views=2", res.output)

        legacy_state = json.loads(json.dumps(SAMPLE_STATE))
        legacy_state["net"].pop("ws_control")
        legacy_state["net"].pop("ws_views")
        with mock.patch.object(cli, "_http_request", return_value=(200, legacy_state)):
            res_legacy = runner.invoke(cli.app, ["status", "--host", "10.8.0.137"])
        self.assertEqual(res_legacy.exit_code, 0, res_legacy.output)
        self.assertIn("ws_control=False", res_legacy.output)
        self.assertIn("ws_views=0", res_legacy.output)

    def test_http_409_control_busy_returns_exit_code_1_while_stop_and_status_succeed(self) -> None:
        busy_resp = (409, {"err": "control_busy", "detail": "a WebSocket control client is active"})
        for argv in (
            ["pick", "--ch", "1", "--host", "10.8.0.137"],
            ["drop", "800", "--ch", "1", "--host", "10.8.0.137"],
            ["jog", "P1", "500", "--host", "10.8.0.137"],
            ["config", "--drop-ms", "600", "--host", "10.8.0.137"],
            ["wifi", "--reset", "--host", "10.8.0.137"],
        ):
            with self.subTest(argv=argv):
                with mock.patch.object(cli, "_http_request", return_value=busy_resp):
                    res = runner.invoke(cli.app, argv)
                self.assertEqual(res.exit_code, 1, res.output)
                self.assertIn("control_busy", res.output)

        with mock.patch.object(cli, "_http_request", return_value=(200, {"ok": "stop"})):
            res_stop = runner.invoke(cli.app, ["stop", "--host", "10.8.0.137"])
        self.assertEqual(res_stop.exit_code, 0, res_stop.output)

    def test_monitor_streams_lines_and_exits_cleanly_on_keyboard_interrupt(self) -> None:
        class InterruptSerial(FakeSerial):
            def readline(self) -> bytes:
                if self._responses:
                    return self._responses.pop(0)
                raise KeyboardInterrupt()

        fake = InterruptSerial(['{"ev":"state","pump":[0,0]}'])
        with mock.patch.object(cli, "_open_serial", return_value=("/dev/ttyACM0", fake)):
            res = runner.invoke(cli.app, ["monitor", "-b", "115200"])
        self.assertEqual(res.exit_code, 0, res.output)
        self.assertIn('{"ev":"state","pump":[0,0]}', res.output)

    def test_build_and_flash_propagate_idf_failure_exit_code(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            fw = Path(td)
            (fw / "CMakeLists.txt").write_text("", encoding="utf-8")
            (fw / "sdkconfig.defaults").write_text("", encoding="utf-8")

            with mock.patch.object(cli, "_run_idf", return_value=2):
                res_b = runner.invoke(cli.app, ["build", "--firmware-dir", str(fw), "-t", "esp32c3"])
                res_f = runner.invoke(cli.app, ["flash", "--firmware-dir", str(fw), "-t", "esp32c3", "-p", "/dev/ttyACM0"])
            self.assertEqual(res_b.exit_code, 2)
            self.assertEqual(res_f.exit_code, 2)


if __name__ == "__main__":
    unittest.main()
