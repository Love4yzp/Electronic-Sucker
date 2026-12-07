"""Electronic-Sucker v3.1 统一命令行工具（纯 ESP-IDF · 零宿主机桥接）。"""

from __future__ import annotations

import glob, json, os, shlex, shutil, subprocess, sys, time, urllib.error, urllib.request
from pathlib import Path
from typing import Annotated, Any, NoReturn

import serial
import typer

BAUD = 115200
DEFAULT_TARGET = "esp32s3"
SUPPORTED_TARGETS = ("esp32c3", "esp32s3", "esp32c6")
TARGET_ALIASES = {a: t for t in SUPPORTED_TARGETS for a in (t, f"xiao_{t}", t[-2:])}
VALID_JOG_TARGETS = ("P1", "P2", "V1", "V2")
BLOCKLIST = ("Bluetooth", "debug-console", "wlan-debug")

app = typer.Typer(
    name="sucker", no_args_is_help=True, add_completion=False,
    help="Electronic-Sucker v3.1 CLI（ESP-IDF 固件构建/烧录 · Wi-Fi 配网 · 串口/HTTP 直连调试）",
)

OptHost = Annotated[str | None, typer.Option("--host", help="通过 Wi-Fi HTTP 发送")]
OptPort = Annotated[str | None, typer.Option("-p", "--port", help="串口设备路径")]
OptFwDir = Annotated[Path | None, typer.Option("--firmware-dir", help="固件工程目录")]
OptIdfPath = Annotated[Path | None, typer.Option("--idf-path", help="显式指定 ESP-IDF 目录")]
OptCh = Annotated[str, typer.Option("--ch", help="通道区：all / 1 / 2")]


def _fail(msg: str, code: int = 2) -> NoReturn:
    typer.echo(f"错误：{msg}", err=True)
    raise typer.Exit(code=code)


def normalize_target(raw: str) -> str:
    if (key := raw.strip().lower()) in TARGET_ALIASES:
        return TARGET_ALIASES[key]
    _fail(f"不支持的目标板型 {raw!r}，可选值：{', '.join(SUPPORTED_TARGETS)}")


def resolve_firmware_dir(explicit: Path | None = None) -> Path:
    def is_fw(p: Path) -> bool:
        return (p / "CMakeLists.txt").is_file() and (p / "sdkconfig.defaults").is_file()

    if explicit is not None:
        fw = explicit.expanduser().resolve()
        return fw if is_fw(fw) else _fail(f"指定的固件目录无效（缺少 CMakeLists.txt / sdkconfig.defaults）: {fw}")
    cwd = Path.cwd().resolve()
    for cand in [*(b / "firmware" for b in (cwd, *cwd.parents)), Path(__file__).resolve().parent.parent / "firmware"]:
        if is_fw(cand):
            return cand
    _fail("未找到 firmware/CMakeLists.txt，请在项目目录内运行或通过 --firmware-dir 指定。")


def resolve_idf_export(explicit_idf: Path | None = None) -> Path | None:
    if explicit_idf is not None:
        exp = explicit_idf.expanduser().resolve() / "export.sh"
        return exp if exp.is_file() else _fail(f"指定的 IDF_PATH 下未找到 export.sh: {exp}")
    if shutil.which("idf.py"):
        return None
    env_idf, home = os.environ.get("IDF_PATH"), Path.home()
    cands = ([Path(env_idf).expanduser() / "export.sh"] if env_idf else []) + [
        home / p / "export.sh" for p in ("esp/esp-idf-v5.5.4", "esp/esp-idf", "esp-idf")
    ]
    return next((c for c in cands if c.is_file()), None) or _fail(
        "未找到 idf.py 或 ESP-IDF export.sh。请设置环境变量 IDF_PATH 或安装 ESP-IDF v5.5+。", code=127
    )


def build_sdkconfig_defaults_arg(fw_dir: Path, target: str) -> str:
    parts = ["sdkconfig.defaults", f"sdkconfig.defaults.{target}"]
    if (fw_dir / "sdkconfig.local.defaults").is_file():
        parts.append("sdkconfig.local.defaults")
    return ";".join(parts)


def _idf_base_args(fw: Path, tgt: str) -> tuple[str, list[str]]:
    bdir, defs = f"build-{tgt}", build_sdkconfig_defaults_arg(fw, tgt)
    return defs, ["-B", bdir, f"-DIDF_TARGET={tgt}", f"-DSDKCONFIG={bdir}/sdkconfig", f"-DSDKCONFIG_DEFAULTS={defs}"]


def _run_subprocess(cmd: list[str], *, cwd: Path | None = None, allow_ctrl_c: bool = False) -> int:
    try:
        return subprocess.run(cmd, cwd=str(cwd) if cwd else None).returncode
    except KeyboardInterrupt:
        return 0 if allow_ctrl_c else 130


def _run_idf(fw_dir: Path, idf_args: list[str], *, idf_path: Path | None = None, allow_ctrl_c: bool = False) -> int:
    if (export_sh := resolve_idf_export(idf_path)) is None:
        return _run_subprocess(["idf.py", *idf_args], cwd=fw_dir, allow_ctrl_c=allow_ctrl_c)
    cmd = f"source {shlex.quote(str(export_sh))} >/dev/null 2>&1 && idf.py {' '.join(shlex.quote(a) for a in idf_args)}"
    return _run_subprocess(["bash", "-c", cmd], cwd=fw_dir, allow_ctrl_c=allow_ctrl_c)


def candidate_ports() -> list[str]:
    pats = ("/dev/ttyACM*", "/dev/cu.usbmodem*", "/dev/ttyUSB*", "/dev/cu.wchusbserial*", "/dev/cu.usbserial*")
    return list(dict.fromkeys(p for pat in pats for p in sorted(glob.glob(pat)) if not any(b in p for b in BLOCKLIST)))


def find_port() -> str | None:
    ports = candidate_ports()
    return next((p for p in ports if any(k in p for k in ("ttyACM", "usbmodem", "wchusbserial"))), ports[0] if ports else None)


def _http_request(host: str, path: str, payload: dict[str, Any] | None = None, timeout: float = 2.0) -> tuple[int, dict[str, Any]]:
    base = host.strip().rstrip("/")
    url = (base if base.startswith(("http://", "https://")) else f"http://{base}") + path
    data = json.dumps(payload, separators=(",", ":")).encode("utf-8") if payload is not None else None
    req = urllib.request.Request(url, data=data, headers={"Content-Type": "application/json"} if data else {}, method="POST" if data is not None else "GET")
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
        _fail(f"无法连接设备 {url}: {exc}", code=1)


def _open_serial(port: str | None) -> tuple[str, serial.Serial]:
    if not (chosen := port or find_port()):
        _fail("未发现可用串口设备（可用 `sucker ports` 检查，或传 `--host <ip>` 走 Wi-Fi）。")
    try:
        return chosen, serial.Serial(chosen, BAUD, timeout=0.25, write_timeout=2)
    except (serial.SerialException, OSError) as exc:
        _fail(f"无法打开串口 {chosen}: {exc}")


def _serial_send_json(
    ser: serial.Serial, payload: dict[str, Any], *, expect_state: bool = True, wait: float = 1.0
) -> tuple[dict[str, Any] | None, dict[str, Any] | None, list[str]]:
    ser.reset_input_buffer()
    ser.write((json.dumps(payload, separators=(",", ":")) + "\n").encode("utf-8"))
    ser.flush()
    ack, state, lines, deadline = None, None, [], time.monotonic() + wait
    while time.monotonic() < deadline:
        if not (raw := ser.readline()):
            if (expect_state and state is not None) or (not expect_state and ack is not None):
                break
            continue
        if not (text := raw.decode("utf-8", "replace").strip()):
            continue
        lines.append(text)
        if not text.startswith("{"):
            continue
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


def _format_status(state: dict[str, Any], *, source: str) -> str:
    cfg, net, sensor = state.get("config", {}), state.get("net", {}), state.get("sensor", {})
    lines = [
        f"来源     : {source}",
        f"设备     : {state.get('device_id', '-')} ({state.get('board', '-')}, {state.get('fw', '-')}, pca9685_ready={state.get('driver_ready', False)})",
        f"气泵输出 : {state.get('pump', [])}   [Zone1, Zone2]",
        f"电磁阀   : {state.get('valve', [])}   [Zone1, Zone2]",
    ]
    if (test_ch := state.get("test", "-")) and test_ch != "-":
        lines.append(f"单路点动 : {test_ch}")
    lines += [
        f"配置参数 : mode={cfg.get('mode', '-')}, pick_ms={cfg.get('pick_ms', '-')}, drop_ms={cfg.get('drop_ms', '-')}, watchdog_ms={cfg.get('watchdog_ms', '-')}",
        f"网络状态 : mode={net.get('mode', '-')}, ssid={net.get('ssid', '-')}, ip={net.get('ip', '-')}, rssi={net.get('rssi', '-')}, mdns={net.get('mdns', '-')}, ws_control={net.get('ws_control', False)}, ws_views={net.get('ws_views', 0)}",
    ]
    if sensor.get("present"):
        lines.append(f"负压传感 : vacuum_kpa={sensor.get('vacuum_kpa')}, gripped={sensor.get('gripped')}")
    return "\n".join(lines)


def _dispatch(
    cmd: str, body: dict[str, Any], *, host: str | None, port: str | None,
    banner: str | None = None, expect_state: bool = True, prefer_ack: bool = False,
) -> None:
    if host:
        code, resp = _http_request(host, f"/api/v1/{cmd}", body)
        typer.echo(json.dumps(resp, ensure_ascii=False))
        raise typer.Exit(code=0 if code == 200 else 1)
    chosen, ser = _open_serial(port)
    with ser:
        ack, state, lines = _serial_send_json(ser, {"cmd": cmd, **body}, expect_state=expect_state)
    if banner:
        typer.echo(f"{banner} (serial={chosen})")
    if prefer_ack and ack is not None:
        typer.echo(json.dumps(ack, ensure_ascii=False))
    if state is not None and (not prefer_ack or ack is None or cmd == "config"):
        typer.echo(_format_status(state, source=f"serial ({chosen})"))
    elif not prefer_ack and ack is not None:
        typer.echo(json.dumps(ack, ensure_ascii=False))
    elif ack is None and lines:
        typer.echo("\n".join(lines))
    if ack is not None and "err" in ack:
        raise typer.Exit(code=1)


def _parse_channel(ch: str) -> str | int:
    norm = ch.strip().lower()
    if norm == "all":
        return "all"
    if norm.isdigit() and int(norm) >= 1:
        return int(norm)
    _fail(f"无效通道 {ch!r}，可选值：all / 1 / 2")


@app.command("build")
def cmd_build(target: Annotated[list[str] | None, typer.Option("-t", "--target", help=f"目标芯片（默认 {DEFAULT_TARGET}）")] = None,
              firmware_dir: OptFwDir = None, idf_path: OptIdfPath = None) -> None:
    """使用原生 ESP-IDF (idf.py) 编译一个或多个 XIAO ESP32 固件。"""
    fw = resolve_firmware_dir(firmware_dir)
    for tgt in [normalize_target(t) for t in (target or [DEFAULT_TARGET])]:
        defs, args = _idf_base_args(fw, tgt)
        typer.echo(f">> 编译 ESP-IDF 固件 (target={tgt}, defaults={defs})")
        if (code := _run_idf(fw, [*args, "build"], idf_path=idf_path)) != 0:
            raise typer.Exit(code=code)


@app.command("flash")
def cmd_flash(target: Annotated[str, typer.Option("-t", "--target", help="目标芯片")] = DEFAULT_TARGET,
              port: OptPort = None, firmware_dir: OptFwDir = None, idf_path: OptIdfPath = None) -> None:
    """编译并烧录 ESP-IDF 固件到 XIAO ESP32。"""
    fw, tgt, chosen = resolve_firmware_dir(firmware_dir), normalize_target(target), port or find_port()
    _, args = _idf_base_args(fw, tgt)
    if chosen:
        args.extend(["-p", chosen])
    typer.echo(f">> 编译并烧录固件 (target={tgt}{f', port={chosen}' if chosen else ''})")
    code = _run_idf(fw, [*args, "flash"], idf_path=idf_path)
    if code == 0:
        typer.echo(">> 烧录完成。可执行 `sucker status` 验证设备状态与 IP。")
    raise typer.Exit(code=code)


@app.command("test-core")
def cmd_test_core(firmware_dir: OptFwDir = None) -> None:
    """在宿主机运行纯 C++17 sucker_core CMake + CTest 单元测试（无需硬件）。"""
    fw = resolve_firmware_dir(firmware_dir)
    bld = str(fw / "build-host-test")
    gen = ["-G", "Ninja"] if shutil.which("ninja") else []
    for cmd in (["cmake", "-S", str(fw / "host_test"), "-B", bld, *gen], ["cmake", "--build", bld],
                ["ctest", "--test-dir", bld, "--output-on-failure", "-V"]):
        if (code := _run_subprocess(cmd)) != 0:
            raise typer.Exit(code=code)


@app.command("monitor")
def cmd_monitor(port: OptPort = None, baud: Annotated[int, typer.Option("-b", "--baud", help="波特率")] = BAUD) -> None:
    """监听设备 USB 串口 JSON 协议输出（不触发复位，Ctrl+C 退出）。"""
    chosen, ser = _open_serial(port)
    typer.echo(f">> 监听串口 {chosen} @ {baud}（Ctrl+C 退出）")
    try:
        with ser:
            ser.baudrate = baud
            while True:
                if (raw := ser.readline()) and (text := raw.decode("utf-8", "replace").rstrip("\r\n")):
                    typer.echo(text)
    except KeyboardInterrupt:
        return


@app.command("ports")
def cmd_ports(port: OptPort = None) -> None:
    """扫描并列出候选串口设备。"""
    if not (ports := candidate_ports()):
        typer.echo("没有发现候选串口设备")
        return
    preferred = port or find_port()
    for item in ports:
        typer.echo(f"  {item}{'  <-- 将使用' if item == preferred else ''}")


@app.command("status")
def cmd_status(host: OptHost = None, port: OptPort = None,
               watch: Annotated[bool, typer.Option("-w", "--watch", help="持续刷新状态（不喂看门狗）")] = False,
               interval: Annotated[float, typer.Option("--interval", help="--watch 刷新间隔（秒）")] = 0.5,
               as_json: Annotated[bool, typer.Option("--json", help="输出原始 JSON")] = False) -> None:
    """查看设备状态（支持 HTTP 或 USB 串口直连，只读绝不喂看门狗）。"""
    def run_loop(src: str, fetch: Any) -> None:
        while True:
            state = fetch()
            if as_json:
                typer.echo(json.dumps(state, ensure_ascii=False))
            else:
                if watch:
                    typer.echo(f"--- {time.strftime('%H:%M:%S')} ---")
                typer.echo(_format_status(state, source=src))
            if not watch:
                return
            time.sleep(max(0.1, interval))

    try:
        if host:
            def fetch_http() -> dict[str, Any]:
                code, st = _http_request(host, "/api/v1/status")
                return st if code == 200 else _fail(f"HTTP {code} {json.dumps(st, ensure_ascii=False)}", code=1)
            run_loop(f"http ({host})", fetch_http)
        else:
            chosen, ser = _open_serial(port)
            with ser:
                def fetch_ser() -> dict[str, Any]:
                    _, st, lines = _serial_send_json(ser, {"cmd": "status"}, expect_state=True)
                    return st if st is not None else _fail(f"未收到状态 JSON（原始输出: {lines or '无'}）。", code=1)
                run_loop(f"serial ({chosen})", fetch_ser)
    except KeyboardInterrupt:
        return


def _pick_or_drop(cmd: str, ms: int | None, ch: str, host: str | None, port: str | None) -> None:
    if ms is not None and ms < 0:
        _fail("时长不能为负数。")
    channel = _parse_channel(ch)
    _dispatch(cmd, {"ch": channel, **({"ms": ms} if ms is not None else {})},
              host=host, port=port, banner=f"已发送 {cmd} (ch={channel}{f', ms={ms}' if ms is not None else ''})")


@app.command("pick")
def cmd_pick(ms: Annotated[int | None, typer.Argument(help="吸取时长（ms，0=持续保持）")] = None,
             ch: OptCh = "all", host: OptHost = None, port: OptPort = None) -> None:
    """开启指定区气泵吸取。"""
    _pick_or_drop("pick", ms, ch, host, port)


@app.command("drop")
def cmd_drop(ms: Annotated[int | None, typer.Argument(help="放气脉冲时长（ms）")] = None,
             ch: OptCh = "all", host: OptHost = None, port: OptPort = None) -> None:
    """关闭指定区气泵并开启电磁阀放气脉冲。"""
    _pick_or_drop("drop", ms, ch, host, port)


@app.command("stop")
def cmd_stop(host: OptHost = None, port: OptPort = None) -> None:
    """急停：立即关闭全部泵阀输出。"""
    _dispatch("stop", {}, host=host, port=port, banner="已发送急停 stop")


@app.command("jog")
def cmd_jog(target: Annotated[str, typer.Argument(help="单路通道：P1 / P2 / V1 / V2")],
            ms: Annotated[int, typer.Argument(help="点动时长（1..10000 ms）")] = 800,
            host: OptHost = None, port: OptPort = None) -> None:
    """单路隔离点动核对接线。"""
    if (norm := target.strip().upper()) not in VALID_JOG_TARGETS:
        _fail(f"无效通道 {target!r}，可选值：{', '.join(VALID_JOG_TARGETS)}")
    if not (1 <= ms <= 10000):
        _fail("点动时长必须在 1..10000 ms 之间。")
    _dispatch("test", {"target": norm, "ms": ms}, host=host, port=port, banner=f"已执行单路点动 {norm} {ms}ms", prefer_ack=True)


@app.command("config")
def cmd_config(pick_ms: Annotated[int | None, typer.Option("--pick-ms", help="默认吸取时长（ms）")] = None,
               drop_ms: Annotated[int | None, typer.Option("--drop-ms", help="默认放气时长（ms）")] = None,
               watchdog_ms: Annotated[int | None, typer.Option("--watchdog-ms", help="看门狗超时（ms）")] = None,
               mode: Annotated[str | None, typer.Option("--mode", help="输出模式：servo / digital")] = None,
               host: OptHost = None, port: OptPort = None) -> None:
    """修改并持久化设备参数到 ESP32 NVS。"""
    body: dict[str, Any] = {}
    for key, opt, val in (("pick_ms", "pick-ms", pick_ms), ("drop_ms", "drop-ms", drop_ms), ("watchdog_ms", "watchdog-ms", watchdog_ms)):
        if val is not None:
            if val < 0:
                _fail(f"{opt} 不能为负数。")
            body[key] = val
    if mode is not None:
        if (m := mode.strip().lower()) not in ("servo", "digital"):
            _fail("mode 只能是 servo 或 digital。")
        body["mode"] = m
    if not body:
        _fail("请至少提供一个要修改的参数（--pick-ms / --drop-ms / --watchdog-ms / --mode）。")
    _dispatch("config", body, host=host, port=port, prefer_ack=True)


@app.command("wifi")
def cmd_wifi(ssid: Annotated[str | None, typer.Argument(help="目标 Wi-Fi SSID")] = None,
             password: Annotated[str | None, typer.Argument(help="目标 Wi-Fi 密码")] = None,
             hostname: Annotated[str | None, typer.Option("--hostname", help="自定义 mDNS 主机名")] = None,
             reset: Annotated[bool, typer.Option("--reset", help="清空凭证并切入 AP 配网热点")] = False,
             host: OptHost = None, port: OptPort = None) -> None:
    """配置设备 Wi-Fi 凭证（写入 NVS）或重置为 AP 配网模式。"""
    if reset:
        body: dict[str, Any] = {"action": "reset"}
    else:
        if not ssid:
            _fail("请提供 SSID，或传入 --reset 重置 Wi-Fi。")
        body = {"action": "set", "ssid": ssid, **({"password": password} if password is not None else {}),
                **({"hostname": hostname} if hostname else {})}
    _dispatch("wifi", body, host=host, port=port, expect_state=False, prefer_ack=True)


if __name__ == "__main__":
    sys.exit(app())
