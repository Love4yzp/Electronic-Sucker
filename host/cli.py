"""Electronic-Sucker v3.0 统一命令行工具（纯 ESP-IDF · 零宿主机桥接）。

覆盖：
- ESP-IDF 固件构建 / 烧录（esp32c3 / esp32s3 / esp32c6，自动注入本地 sdkconfig.local.defaults）
- 宿主机 sucker_core CMake 单测
- 串口扫描与纯净 JSON 监视
- 通过 USB 串口或直连 ESP32 HTTP API (`/api/v1/*`) 完成配网、状态查看、多区取放、单路点动与参数配置
"""

from __future__ import annotations

import glob
import json
import os
import shlex
import shutil
import subprocess
import sys
import time
import urllib.error
import urllib.request
from pathlib import Path
from typing import Annotated, Any

import serial
import typer

BAUD = 115200
DEFAULT_TARGET = "esp32s3"
SUPPORTED_TARGETS = ("esp32c3", "esp32s3", "esp32c6")
TARGET_ALIASES = {
    "esp32c3": "esp32c3",
    "xiao_esp32c3": "esp32c3",
    "c3": "esp32c3",
    "esp32s3": "esp32s3",
    "xiao_esp32s3": "esp32s3",
    "s3": "esp32s3",
    "esp32c6": "esp32c6",
    "xiao_esp32c6": "esp32c6",
    "c6": "esp32c6",
}
VALID_JOG_TARGETS = ("P1", "P2", "V1", "V2")
BLOCKLIST = ("Bluetooth", "debug-console", "wlan-debug")

app = typer.Typer(
    name="sucker",
    no_args_is_help=True,
    add_completion=False,
    help="Electronic-Sucker v3.0 CLI（ESP-IDF 固件构建/烧录 · Wi-Fi 配网 · 串口/HTTP 直连调试）",
)


# ============================== 路径与工具链定位 ==============================


def normalize_target(raw: str) -> str:
    """规范化目标芯片名，兼容 esp32c3 / xiao_esp32c3 / c3 等写法。"""
    key = raw.strip().lower()
    if key in TARGET_ALIASES:
        return TARGET_ALIASES[key]
    typer.echo(
        f"错误：不支持的目标板型 {raw!r}，可选值：{', '.join(SUPPORTED_TARGETS)}",
        err=True,
    )
    raise typer.Exit(code=2)


def resolve_firmware_dir(explicit: Path | None = None) -> Path:
    """定位 ESP-IDF 固件目录（含 CMakeLists.txt 与 sdkconfig.defaults）。"""
    if explicit is not None:
        fw = explicit.expanduser().resolve()
        if (fw / "CMakeLists.txt").is_file() and (fw / "sdkconfig.defaults").is_file():
            return fw
        typer.echo(f"错误：指定的固件目录无效（缺少 CMakeLists.txt / sdkconfig.defaults）: {fw}", err=True)
        raise typer.Exit(code=2)

    candidates: list[Path] = []
    cwd = Path.cwd().resolve()
    for base in (cwd, *cwd.parents):
        candidates.append(base / "firmware")
    repo_root = Path(__file__).resolve().parent.parent
    candidates.append(repo_root / "firmware")

    for cand in candidates:
        if (cand / "CMakeLists.txt").is_file() and (cand / "sdkconfig.defaults").is_file():
            return cand

    typer.echo("错误：未找到 firmware/CMakeLists.txt，请在项目目录内运行或通过 --firmware-dir 指定。", err=True)
    raise typer.Exit(code=2)


def resolve_idf_export(explicit_idf: Path | None = None) -> Path | None:
    """查找 ESP-IDF 的 export.sh；若 idf.py 已在 PATH 中可直接返回 None。"""
    if explicit_idf is not None:
        exp = explicit_idf.expanduser().resolve() / "export.sh"
        if exp.is_file():
            return exp
        typer.echo(f"错误：指定的 IDF_PATH 下未找到 export.sh: {exp}", err=True)
        raise typer.Exit(code=2)

    if shutil.which("idf.py"):
        return None

    env_idf = os.environ.get("IDF_PATH")
    candidates: list[Path] = []
    if env_idf:
        candidates.append(Path(env_idf).expanduser() / "export.sh")
    home = Path.home()
    candidates.extend(
        [
            home / "esp" / "esp-idf-v5.5.4" / "export.sh",
            home / "esp" / "esp-idf" / "export.sh",
            home / "esp-idf" / "export.sh",
        ]
    )
    for cand in candidates:
        if cand.is_file():
            return cand

    typer.echo(
        "错误：未找到 idf.py 或 ESP-IDF export.sh。请设置环境变量 IDF_PATH 或安装 ESP-IDF v5.5+。",
        err=True,
    )
    raise typer.Exit(code=127)


def build_sdkconfig_defaults_arg(fw_dir: Path, target: str) -> str:
    """拼装多层 SDKCONFIG_DEFAULTS（公共 + 板级 + 可选本地私有覆盖）。"""
    parts = ["sdkconfig.defaults", f"sdkconfig.defaults.{target}"]
    if (fw_dir / "sdkconfig.local.defaults").is_file():
        parts.append("sdkconfig.local.defaults")
    return ";".join(parts)


def _run_idf(fw_dir: Path, idf_args: list[str], *, idf_path: Path | None = None, allow_ctrl_c: bool = False) -> int:
    export_sh = resolve_idf_export(idf_path)
    try:
        if export_sh is None:
            completed = subprocess.run(["idf.py", *idf_args], cwd=str(fw_dir))
        else:
            quoted_args = " ".join(shlex.quote(a) for a in idf_args)
            shell_cmd = f"source {shlex.quote(str(export_sh))} >/dev/null 2>&1 && idf.py {quoted_args}"
            completed = subprocess.run(["bash", "-c", shell_cmd], cwd=str(fw_dir))
        return completed.returncode
    except KeyboardInterrupt:
        return 0 if allow_ctrl_c else 130


def _run_subprocess(cmd: list[str], *, cwd: Path | None = None, allow_ctrl_c: bool = False) -> int:
    try:
        completed = subprocess.run(cmd, cwd=str(cwd) if cwd else None)
        return completed.returncode
    except KeyboardInterrupt:
        return 0 if allow_ctrl_c else 130


# ============================== 串口与 HTTP 通信 ==============================


def candidate_ports() -> list[str]:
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
    return found


def find_port() -> str | None:
    ports = candidate_ports()
    for p in ports:
        if "ttyACM" in p or "usbmodem" in p or "wchusbserial" in p:
            return p
    return ports[0] if ports else None


def _normalize_host_url(host: str) -> str:
    h = host.strip().rstrip("/")
    if not h.startswith(("http://", "https://")):
        h = "http://" + h
    return h


def _http_request(
    host: str,
    path: str,
    payload: dict[str, Any] | None = None,
    timeout: float = 2.0,
) -> tuple[int, dict[str, Any]]:
    url = _normalize_host_url(host) + path
    data = None
    headers: dict[str, str] = {}
    method = "GET"
    if payload is not None:
        data = json.dumps(payload, separators=(",", ":")).encode("utf-8")
        headers["Content-Type"] = "application/json"
        method = "POST"
    req = urllib.request.Request(url, data=data, headers=headers, method=method)
    try:
        with urllib.request.urlopen(req, timeout=timeout) as resp:
            return resp.status, json.loads(resp.read().decode("utf-8"))
    except urllib.error.HTTPError as err:
        raw = err.read().decode("utf-8", "replace")
        try:
            return err.code, json.loads(raw)
        except ValueError:
            return err.code, {"err": f"http_{err.code}", "detail": raw}
    except (urllib.error.URLError, TimeoutError, OSError, ValueError) as exc:
        typer.echo(f"错误：无法连接设备 {url}: {exc}", err=True)
        raise typer.Exit(code=1) from exc


def _open_serial(port: str | None) -> tuple[str, serial.Serial]:
    chosen = port or find_port()
    if not chosen:
        typer.echo("错误：未发现可用串口设备（可用 `sucker ports` 检查，或传 `--host <ip>` 走 Wi-Fi）。", err=True)
        raise typer.Exit(code=2)
    try:
        ser = serial.Serial(chosen, BAUD, timeout=0.25, write_timeout=2)
    except (serial.SerialException, OSError) as exc:
        typer.echo(f"错误：无法打开串口 {chosen}: {exc}", err=True)
        raise typer.Exit(code=2) from exc
    return chosen, ser


def _serial_send_json(
    ser: serial.Serial,
    payload: dict[str, Any],
    *,
    expect_state: bool = True,
    wait: float = 1.0,
) -> tuple[dict[str, Any] | None, dict[str, Any] | None, list[str]]:
    """通过串口发送单行 JSON 指令，返回 (ack_or_err, latest_state, raw_lines)。"""
    ser.reset_input_buffer()
    raw_cmd = json.dumps(payload, separators=(",", ":")) + "\n"
    ser.write(raw_cmd.encode("utf-8"))
    ser.flush()

    ack: dict[str, Any] | None = None
    state: dict[str, Any] | None = None
    lines: list[str] = []
    deadline = time.monotonic() + wait
    while time.monotonic() < deadline:
        raw = ser.readline()
        if not raw:
            if (expect_state and state is not None) or (not expect_state and ack is not None):
                break
            continue
        text = raw.decode("utf-8", "replace").strip()
        if not text:
            continue
        lines.append(text)
        if text.startswith("{"):
            try:
                obj = json.loads(text)
            except ValueError:
                continue
            if obj.get("ev") == "state":
                state = obj
                if expect_state:
                    deadline = min(deadline, time.monotonic() + 0.12)
            elif "ok" in obj or "err" in obj:
                ack = obj
                if not expect_state or "err" in obj:
                    deadline = min(deadline, time.monotonic() + 0.12)
    return ack, state, lines


def _parse_channel(ch: str) -> str | int:
    norm = ch.strip().lower()
    if norm == "all":
        return "all"
    if norm.isdigit() and int(norm) >= 1:
        return int(norm)
    typer.echo(f"错误：无效通道 {ch!r}，可选值：all / 1 / 2", err=True)
    raise typer.Exit(code=2)


def _format_status(state: dict[str, Any], *, source: str) -> str:
    dev = state.get("device_id", "-")
    fw = state.get("fw", "-")
    board = state.get("board", "-")
    ready = state.get("driver_ready", False)
    pump = state.get("pump", [])
    valve = state.get("valve", [])
    test_ch = state.get("test", "-")
    cfg = state.get("config", {})
    net = state.get("net", {})
    sensor = state.get("sensor", {})

    lines = [
        f"来源     : {source}",
        f"设备     : {dev} ({board}, {fw}, pca9685_ready={ready})",
        f"气泵输出 : {pump}   [Zone1, Zone2]",
        f"电磁阀   : {valve}   [Zone1, Zone2]",
    ]
    if test_ch and test_ch != "-":
        lines.append(f"单路点动 : {test_ch}")
    lines.append(
        f"配置参数 : mode={cfg.get('mode', '-')}, pick_ms={cfg.get('pick_ms', '-')}, "
        f"drop_ms={cfg.get('drop_ms', '-')}, watchdog_ms={cfg.get('watchdog_ms', '-')}"
    )
    lines.append(
        f"网络状态 : mode={net.get('mode', '-')}, ssid={net.get('ssid', '-')}, "
        f"ip={net.get('ip', '-')}, rssi={net.get('rssi', '-')}, "
        f"mdns={net.get('mdns', '-')}, ws_control={net.get('ws_control', False)}, "
        f"ws_views={net.get('ws_views', 0)}"
    )
    if sensor.get("present"):
        lines.append(
            f"负压传感 : vacuum_kpa={sensor.get('vacuum_kpa')}, gripped={sensor.get('gripped')}"
        )
    return "\n".join(lines)


# ============================== ESP-IDF 构建 / 烧录 / 单测 ==============================


@app.command("build")
def cmd_build(
    target: Annotated[
        list[str] | None,
        typer.Option("-t", "--target", help=f"目标芯片（esp32c3/esp32s3/esp32c6，可重复传入，默认 {DEFAULT_TARGET}）"),
    ] = None,
    firmware_dir: Annotated[Path | None, typer.Option("--firmware-dir", help="固件工程目录")] = None,
    idf_path: Annotated[Path | None, typer.Option("--idf-path", help="显式指定 ESP-IDF 目录")] = None,
) -> None:
    """使用原生 ESP-IDF (idf.py) 编译一个或多个 XIAO ESP32 固件。"""
    fw = resolve_firmware_dir(firmware_dir)
    targets = [normalize_target(t) for t in (target or [DEFAULT_TARGET])]

    for tgt in targets:
        build_dir = f"build-{tgt}"
        defaults = build_sdkconfig_defaults_arg(fw, tgt)
        typer.echo(f">> 编译 ESP-IDF 固件 (target={tgt}, defaults={defaults})")
        args = [
            "-B",
            build_dir,
            f"-DIDF_TARGET={tgt}",
            f"-DSDKCONFIG={build_dir}/sdkconfig",
            f"-DSDKCONFIG_DEFAULTS={defaults}",
            "build",
        ]
        code = _run_idf(fw, args, idf_path=idf_path)
        if code != 0:
            raise typer.Exit(code=code)


@app.command("flash")
def cmd_flash(
    target: Annotated[str, typer.Option("-t", "--target", help="目标芯片（esp32c3/esp32s3/esp32c6）")] = DEFAULT_TARGET,
    port: Annotated[str | None, typer.Option("-p", "--port", help="烧录串口，默认自动探测")] = None,
    firmware_dir: Annotated[Path | None, typer.Option("--firmware-dir", help="固件工程目录")] = None,
    idf_path: Annotated[Path | None, typer.Option("--idf-path", help="显式指定 ESP-IDF 目录")] = None,
) -> None:
    """编译并烧录 ESP-IDF 固件到 XIAO ESP32。"""
    fw = resolve_firmware_dir(firmware_dir)
    tgt = normalize_target(target)
    chosen = port or find_port()
    build_dir = f"build-{tgt}"
    defaults = build_sdkconfig_defaults_arg(fw, tgt)

    args = [
        "-B",
        build_dir,
        f"-DIDF_TARGET={tgt}",
        f"-DSDKCONFIG={build_dir}/sdkconfig",
        f"-DSDKCONFIG_DEFAULTS={defaults}",
    ]
    if chosen:
        args.extend(["-p", chosen])
    args.append("flash")

    typer.echo(f">> 编译并烧录固件 (target={tgt}{f', port={chosen}' if chosen else ''})")
    code = _run_idf(fw, args, idf_path=idf_path)
    if code == 0:
        typer.echo(">> 烧录完成。可执行 `sucker status` 验证设备状态与 IP。")
    raise typer.Exit(code=code)


@app.command("test-core")
def cmd_test_core(
    firmware_dir: Annotated[Path | None, typer.Option("--firmware-dir", help="固件工程目录")] = None,
) -> None:
    """在宿主机运行纯 C++17 sucker_core CMake + CTest 单元测试（无需硬件）。"""
    fw = resolve_firmware_dir(firmware_dir)
    src = fw / "host_test"
    bld = fw / "build-host-test"
    gen = ["-G", "Ninja"] if shutil.which("ninja") else []
    for cmd in (
        ["cmake", "-S", str(src), "-B", str(bld), *gen],
        ["cmake", "--build", str(bld)],
        ["ctest", "--test-dir", str(bld), "--output-on-failure", "-V"],
    ):
        code = _run_subprocess(cmd)
        if code != 0:
            raise typer.Exit(code=code)


@app.command("monitor")
def cmd_monitor(
    port: Annotated[str | None, typer.Option("-p", "--port", help="串口设备，默认自动探测")] = None,
    baud: Annotated[int, typer.Option("-b", "--baud", help="串口波特率")] = BAUD,
) -> None:
    """监听设备 USB 串口 JSON 协议输出（不触发复位，Ctrl+C 退出）。"""
    chosen, ser = _open_serial(port)
    typer.echo(f">> 监听串口 {chosen} @ {baud}（Ctrl+C 退出）")
    try:
        with ser:
            ser.baudrate = baud
            while True:
                raw = ser.readline()
                if not raw:
                    continue
                text = raw.decode("utf-8", "replace").rstrip("\r\n")
                if text:
                    typer.echo(text)
    except KeyboardInterrupt:
        return


# ============================== 设备控制与配网命令 ==============================


@app.command("ports")
def cmd_ports(
    port: Annotated[str | None, typer.Option("-p", "--port", help="高亮指定串口")] = None,
) -> None:
    """扫描并列出候选串口设备。"""
    ports = candidate_ports()
    if not ports:
        typer.echo("没有发现候选串口设备")
        raise typer.Exit(code=0)
    preferred = port or find_port()
    for item in ports:
        mark = "  <-- 将使用" if item == preferred else ""
        typer.echo(f"  {item}{mark}")


@app.command("status")
def cmd_status(
    host: Annotated[str | None, typer.Option("--host", help="设备 Wi-Fi IP 或 mDNS（如 10.8.0.137 / sucker-xxxx.local）")] = None,
    port: Annotated[str | None, typer.Option("-p", "--port", help="直连 USB 串口路径")] = None,
    watch: Annotated[bool, typer.Option("-w", "--watch", help="持续刷新状态（不喂看门狗，Ctrl+C 退出）")] = False,
    interval: Annotated[float, typer.Option("--interval", help="--watch 刷新间隔（秒）")] = 0.5,
    as_json: Annotated[bool, typer.Option("--json", help="输出原始 JSON")] = False,
) -> None:
    """查看设备状态（支持 Wi-Fi HTTP `/api/v1/status` 或 USB 串口直连，只读绝不喂看门狗）。"""
    interval = max(0.1, interval)
    try:
        if host:
            src = f"http ({host})"
            while True:
                code, state = _http_request(host, "/api/v1/status")
                if code != 200:
                    typer.echo(f"错误：HTTP {code} {json.dumps(state, ensure_ascii=False)}", err=True)
                    raise typer.Exit(code=1)
                if as_json:
                    typer.echo(json.dumps(state, ensure_ascii=False))
                else:
                    if watch:
                        typer.echo(f"--- {time.strftime('%H:%M:%S')} ---")
                    typer.echo(_format_status(state, source=src))
                if not watch:
                    return
                time.sleep(interval)
        else:
            chosen, ser = _open_serial(port)
            src = f"serial ({chosen})"
            with ser:
                while True:
                    _, state, lines = _serial_send_json(ser, {"cmd": "status"}, expect_state=True)
                    if state is None:
                        typer.echo(f"错误：未收到状态 JSON（原始输出: {lines or '无'}）。", err=True)
                        raise typer.Exit(code=1)
                    if as_json:
                        typer.echo(json.dumps(state, ensure_ascii=False))
                    else:
                        if watch:
                            typer.echo(f"--- {time.strftime('%H:%M:%S')} ---")
                        typer.echo(_format_status(state, source=src))
                    if not watch:
                        return
                    time.sleep(interval)
    except KeyboardInterrupt:
        return


@app.command("pick")
def cmd_pick(
    ms: Annotated[int | None, typer.Argument(help="吸取时长（毫秒，省略用默认配置，0 强制持续保持）")] = None,
    ch: Annotated[str, typer.Option("--ch", help="通道区：all / 1 / 2")] = "all",
    host: Annotated[str | None, typer.Option("--host", help="通过 Wi-Fi HTTP 发送")] = None,
    port: Annotated[str | None, typer.Option("-p", "--port", help="通过 USB 串口发送")] = None,
) -> None:
    """开启指定区气泵吸取。"""
    if ms is not None and ms < 0:
        typer.echo("错误：时长不能为负数。", err=True)
        raise typer.Exit(code=2)
    channel = _parse_channel(ch)
    body: dict[str, Any] = {"ch": channel}
    if ms is not None:
        body["ms"] = ms

    if host:
        code, resp = _http_request(host, "/api/v1/pick", body)
        typer.echo(json.dumps(resp, ensure_ascii=False))
        raise typer.Exit(code=0 if code == 200 else 1)

    chosen, ser = _open_serial(port)
    with ser:
        ack, state, lines = _serial_send_json(ser, {"cmd": "pick", **body})
    typer.echo(f"已发送 pick (ch={channel}{f', ms={ms}' if ms is not None else ''}, serial={chosen})")
    if state is not None:
        typer.echo(_format_status(state, source=f"serial ({chosen})"))
    elif ack is not None:
        typer.echo(json.dumps(ack, ensure_ascii=False))
    elif lines:
        typer.echo("\n".join(lines))
    if ack is not None and "err" in ack:
        raise typer.Exit(code=1)


@app.command("drop")
def cmd_drop(
    ms: Annotated[int | None, typer.Argument(help="放气脉冲时长（毫秒，省略用默认配置）")] = None,
    ch: Annotated[str, typer.Option("--ch", help="通道区：all / 1 / 2")] = "all",
    host: Annotated[str | None, typer.Option("--host", help="通过 Wi-Fi HTTP 发送")] = None,
    port: Annotated[str | None, typer.Option("-p", "--port", help="通过 USB 串口发送")] = None,
) -> None:
    """关闭指定区气泵并开启电磁阀放气脉冲。"""
    if ms is not None and ms < 0:
        typer.echo("错误：时长不能为负数。", err=True)
        raise typer.Exit(code=2)
    channel = _parse_channel(ch)
    body: dict[str, Any] = {"ch": channel}
    if ms is not None:
        body["ms"] = ms

    if host:
        code, resp = _http_request(host, "/api/v1/drop", body)
        typer.echo(json.dumps(resp, ensure_ascii=False))
        raise typer.Exit(code=0 if code == 200 else 1)

    chosen, ser = _open_serial(port)
    with ser:
        ack, state, lines = _serial_send_json(ser, {"cmd": "drop", **body})
    typer.echo(f"已发送 drop (ch={channel}{f', ms={ms}' if ms is not None else ''}, serial={chosen})")
    if state is not None:
        typer.echo(_format_status(state, source=f"serial ({chosen})"))
    elif ack is not None:
        typer.echo(json.dumps(ack, ensure_ascii=False))
    elif lines:
        typer.echo("\n".join(lines))
    if ack is not None and "err" in ack:
        raise typer.Exit(code=1)


@app.command("stop")
def cmd_stop(
    host: Annotated[str | None, typer.Option("--host", help="通过 Wi-Fi HTTP 发送")] = None,
    port: Annotated[str | None, typer.Option("-p", "--port", help="通过 USB 串口发送")] = None,
) -> None:
    """急停：立即关闭全部泵阀输出。"""
    if host:
        code, resp = _http_request(host, "/api/v1/stop", {})
        typer.echo(json.dumps(resp, ensure_ascii=False))
        raise typer.Exit(code=0 if code == 200 else 1)

    chosen, ser = _open_serial(port)
    with ser:
        ack, state, lines = _serial_send_json(ser, {"cmd": "stop"})
    typer.echo(f"已发送急停 stop (serial={chosen})")
    if state is not None:
        typer.echo(_format_status(state, source=f"serial ({chosen})"))
    elif ack is not None:
        typer.echo(json.dumps(ack, ensure_ascii=False))
    elif lines:
        typer.echo("\n".join(lines))
    if ack is not None and "err" in ack:
        raise typer.Exit(code=1)


@app.command("jog")
def cmd_jog(
    target: Annotated[str, typer.Argument(help="单路通道：P1 / P2（气泵）或 V1 / V2（电磁阀）")],
    ms: Annotated[int, typer.Argument(help="点动时长（毫秒，1..10000）")] = 800,
    host: Annotated[str | None, typer.Option("--host", help="通过 Wi-Fi HTTP 发送")] = None,
    port: Annotated[str | None, typer.Option("-p", "--port", help="通过 USB 串口发送")] = None,
) -> None:
    """单路隔离点动核对接线。"""
    norm = target.strip().upper()
    if norm not in VALID_JOG_TARGETS:
        typer.echo(f"错误：无效通道 {target!r}，可选值：{', '.join(VALID_JOG_TARGETS)}", err=True)
        raise typer.Exit(code=2)
    if not (1 <= ms <= 10000):
        typer.echo("错误：点动时长必须在 1..10000 ms 之间。", err=True)
        raise typer.Exit(code=2)

    body = {"target": norm, "ms": ms}
    if host:
        code, resp = _http_request(host, "/api/v1/test", body)
        typer.echo(json.dumps(resp, ensure_ascii=False))
        raise typer.Exit(code=0 if code == 200 else 1)

    chosen, ser = _open_serial(port)
    with ser:
        ack, state, lines = _serial_send_json(ser, {"cmd": "test", **body})
    typer.echo(f"已执行单路点动 {norm} {ms}ms (serial={chosen})")
    if ack is not None:
        typer.echo(json.dumps(ack, ensure_ascii=False))
    elif state is not None:
        typer.echo(_format_status(state, source=f"serial ({chosen})"))
    elif lines:
        typer.echo("\n".join(lines))
    if ack is not None and "err" in ack:
        raise typer.Exit(code=1)


@app.command("config")
def cmd_config(
    pick_ms: Annotated[int | None, typer.Option("--pick-ms", help="默认吸取保持时长（ms，0=持续保持）")] = None,
    drop_ms: Annotated[int | None, typer.Option("--drop-ms", help="默认放气脉冲时长（ms）")] = None,
    watchdog_ms: Annotated[int | None, typer.Option("--watchdog-ms", help="看门狗超时（ms，0=关，非0>=6000）")] = None,
    mode: Annotated[str | None, typer.Option("--mode", help="输出模式：servo / digital")] = None,
    host: Annotated[str | None, typer.Option("--host", help="通过 Wi-Fi HTTP 下发")] = None,
    port: Annotated[str | None, typer.Option("-p", "--port", help="通过 USB 串口下发")] = None,
) -> None:
    """修改并持久化设备参数到 ESP32 NVS。"""
    body: dict[str, Any] = {}
    if pick_ms is not None:
        if pick_ms < 0:
            typer.echo("错误：pick-ms 不能为负数。", err=True)
            raise typer.Exit(code=2)
        body["pick_ms"] = pick_ms
    if drop_ms is not None:
        if drop_ms < 0:
            typer.echo("错误：drop-ms 不能为负数。", err=True)
            raise typer.Exit(code=2)
        body["drop_ms"] = drop_ms
    if watchdog_ms is not None:
        if watchdog_ms < 0:
            typer.echo("错误：watchdog-ms 不能为负数。", err=True)
            raise typer.Exit(code=2)
        body["watchdog_ms"] = watchdog_ms
    if mode is not None:
        m = mode.strip().lower()
        if m not in ("servo", "digital"):
            typer.echo("错误：mode 只能是 servo 或 digital。", err=True)
            raise typer.Exit(code=2)
        body["mode"] = m

    if not body:
        typer.echo("错误：请至少提供一个要修改的参数（--pick-ms / --drop-ms / --watchdog-ms / --mode）。", err=True)
        raise typer.Exit(code=2)

    if host:
        code, resp = _http_request(host, "/api/v1/config", body)
        typer.echo(json.dumps(resp, ensure_ascii=False))
        raise typer.Exit(code=0 if code == 200 else 1)

    chosen, ser = _open_serial(port)
    with ser:
        ack, state, _ = _serial_send_json(ser, {"cmd": "config", **body})
    if ack is not None:
        typer.echo(json.dumps(ack, ensure_ascii=False))
    if state is not None:
        typer.echo(_format_status(state, source=f"serial ({chosen})"))
    if ack is not None and "err" in ack:
        raise typer.Exit(code=1)


@app.command("wifi")
def cmd_wifi(
    ssid: Annotated[str | None, typer.Argument(help="目标 Wi-Fi SSID（传 --reset 时可省略）")] = None,
    password: Annotated[str | None, typer.Argument(help="目标 Wi-Fi 密码（开放网络可省略）")] = None,
    hostname: Annotated[str | None, typer.Option("--hostname", help="可选自定义 mDNS 主机名（不含 .local）")] = None,
    reset: Annotated[bool, typer.Option("--reset", help="清空 NVS Wi-Fi 凭证并切入 AP 配网热点")] = False,
    host: Annotated[str | None, typer.Option("--host", help="通过 Wi-Fi HTTP 配置")] = None,
    port: Annotated[str | None, typer.Option("-p", "--port", help="通过 USB 串口配置")] = None,
) -> None:
    """配置设备 Wi-Fi 凭证（写入 NVS）或重置为 AP 配网模式。"""
    if reset:
        body: dict[str, Any] = {"action": "reset"}
    else:
        if not ssid:
            typer.echo("错误：请提供 SSID，或传入 --reset 重置 Wi-Fi。", err=True)
            raise typer.Exit(code=2)
        body = {"action": "set", "ssid": ssid}
        if password is not None:
            body["password"] = password
        if hostname:
            body["hostname"] = hostname

    if host:
        code, resp = _http_request(host, "/api/v1/wifi", body)
        typer.echo(json.dumps(resp, ensure_ascii=False))
        raise typer.Exit(code=0 if code == 200 else 1)

    chosen, ser = _open_serial(port)
    with ser:
        ack, _, lines = _serial_send_json(ser, {"cmd": "wifi", **body}, expect_state=False)
    if ack is not None:
        typer.echo(json.dumps(ack, ensure_ascii=False))
        if "err" in ack:
            raise typer.Exit(code=1)
    elif lines:
        typer.echo("\n".join(lines))


if __name__ == "__main__":
    sys.exit(app())
