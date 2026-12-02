"""Electronic Sucker 统一命令行控制台（Typer）。

覆盖固件编译/烧录/串口监视、前台 Web 桥接启动、串口扫描、状态查看与设备点动/取放。
不做自研后台守护进程；常驻运行请直接配合 systemd --user / launchd / tmux 启动 `sucker web`。
"""

from __future__ import annotations

import json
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

from host.bridge import bridge as bridge_mod

DEFAULT_ENV = "xiao_esp32c3"
DEFAULT_HTTP_URL = "http://127.0.0.1:8787"
VALID_JOG_TARGETS = ("P1", "P2", "V1", "V2")

app = typer.Typer(
    name="sucker",
    no_args_is_help=True,
    add_completion=False,
    help="电子吸盘控制器 CLI（固件编译/烧录/监视 · 前台 Web 桥接 · 状态查看与控制）",
)


# ============================== 公共工具函数 ==============================


def _resolve_pio() -> list[str]:
    """优先使用系统 pio，否则回退到 uvx --from platformio pio。"""
    if shutil.which("pio"):
        return ["pio"]
    if shutil.which("uvx"):
        return ["uvx", "--from", "platformio", "pio"]
    typer.echo(
        "错误：未找到 pio 或 uvx。请先安装 uv (https://docs.astral.sh/uv/) 或执行: uv tool install platformio",
        err=True,
    )
    raise typer.Exit(code=127)


def _resolve_firmware_dir(explicit: Path | None = None) -> Path:
    """定位 PlatformIO 固件目录（含 platformio.ini）。"""
    if explicit is not None:
        fw = explicit.expanduser().resolve()
        if (fw / "platformio.ini").is_file():
            return fw
        typer.echo(f"错误：指定的固件目录无效（缺少 platformio.ini）: {fw}", err=True)
        raise typer.Exit(code=2)

    candidates: list[Path] = []
    cwd = Path.cwd().resolve()
    for base in (cwd, *cwd.parents):
        candidates.append(base / "firmware")
    repo_root = Path(__file__).resolve().parent.parent
    candidates.append(repo_root / "firmware")

    for cand in candidates:
        if (cand / "platformio.ini").is_file():
            return cand

    typer.echo("错误：未找到 firmware/platformio.ini，请在项目目录内运行或通过 --firmware-dir 指定。", err=True)
    raise typer.Exit(code=2)


def _run_subprocess(cmd: list[str], *, allow_ctrl_c: bool = False) -> int:
    """执行外部子进程并透传标准输入输出。"""
    try:
        completed = subprocess.run(cmd)
        return completed.returncode
    except KeyboardInterrupt:
        return 0 if allow_ctrl_c else 130


def _http_request(url: str, path: str, payload: dict[str, Any] | None = None, timeout: float = 1.0) -> dict[str, Any] | None:
    """尝试访问本地桥接服务 HTTP API；不可达时返回 None。"""
    target = url.rstrip("/") + path
    data = None
    headers = {}
    method = "GET"
    if payload is not None:
        data = json.dumps(payload).encode("utf-8")
        headers["Content-Type"] = "application/json"
        method = "POST"
    req = urllib.request.Request(target, data=data, headers=headers, method=method)
    try:
        with urllib.request.urlopen(req, timeout=timeout) as resp:
            return json.loads(resp.read().decode("utf-8"))
    except (urllib.error.URLError, TimeoutError, OSError, ValueError):
        return None


def _open_serial(port: str | None) -> tuple[str, serial.Serial]:
    """解析并打开串口。"""
    chosen = port or bridge_mod.find_port()
    if not chosen:
        typer.echo("错误：未发现可用串口设备（可用 `sucker ports` 检查）。", err=True)
        raise typer.Exit(code=2)
    try:
        ser = serial.Serial(chosen, bridge_mod.BAUD, timeout=0.25, write_timeout=2)
    except (serial.SerialException, OSError) as exc:
        typer.echo(f"错误：无法打开串口 {chosen}: {exc}", err=True)
        typer.echo("提示：检查 `sucker web` / `sucker monitor` 是否占用串口，或当前用户是否在 dialout/uucp 组。", err=True)
        raise typer.Exit(code=2) from exc
    return chosen, ser


def _serial_handshake(ser: serial.Serial, timeout: float = 1.8) -> None:
    """发 PING 握手，等待 READY 或 PONG。"""
    ser.write(b"PING\n")
    ser.flush()
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        raw = ser.readline()
        if not raw:
            continue
        text = raw.decode("utf-8", "replace").strip()
        if "READY" in text or text == "PONG":
            return


def _serial_send_and_read(
    ser: serial.Serial,
    command: str,
    *,
    expect_state: bool = True,
    wait: float = 1.2,
) -> tuple[dict[str, Any] | None, list[str]]:
    """发送单行串口命令，返回最新状态 JSON（如有）与所有原始回复行。"""
    ser.write((command.strip() + "\n").encode("ascii"))
    ser.flush()

    lines: list[str] = []
    state: dict[str, Any] | None = None
    ack_seen = False
    deadline = time.monotonic() + wait
    while time.monotonic() < deadline:
        raw = ser.readline()
        if not raw:
            if state is not None or (not expect_state and ack_seen):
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
                # 拿到最新状态后只需很短窗口收尾，避免白等
                deadline = min(deadline, time.monotonic() + 0.15)
            elif "ok" in obj or "err" in obj:
                ack_seen = True
                if not expect_state:
                    deadline = min(deadline, time.monotonic() + 0.15)
    return state, lines


def _format_status(state: dict[str, Any], *, source: str) -> str:
    """把状态字典格式化为终端易读文本。"""
    pump_on = bool(state.get("pump"))
    valve_on = bool(state.get("valve"))
    connected = state.get("connected", True)
    ready = state.get("ready", True)
    port = state.get("port") or "-"
    mode = state.get("mode", "-")
    pick_ms = state.get("pick_ms", "-")
    drop_ms = state.get("drop_ms", "-")
    watchdog = state.get("watchdog", "-")
    test_ch = state.get("test", "-")

    pump_label = "吸取中 (pump=1)" if pump_on else "停止 (pump=0)"
    valve_label = "放气中 (valve=1)" if valve_on else "关闭 (valve=0)"

    lines = [
        f"来源     : {source}",
        f"串口/设备: {port}  (connected={connected}, ready={ready})",
        f"吸盘输出 : {pump_label}   [注：控制器输出状态，非物理负压传感器反馈]",
        f"电磁阀   : {valve_label}",
    ]
    if test_ch and test_ch != "-":
        lines.append(f"单路点动 : {test_ch}")
    lines.append(f"参数     : mode={mode}, pick_ms={pick_ms}, drop_ms={drop_ms}, watchdog={watchdog}ms")
    if state.get("last_error"):
        lines.append(f"最近错误 : {state['last_error']}")
    return "\n".join(lines)


# ============================== Web 前台服务 ==============================


@app.command("web")
def cmd_web(
    port: Annotated[str | None, typer.Option("-p", "--port", help="指定串口设备，默认自动探测")] = None,
    http_port: Annotated[int, typer.Option("--http-port", help="网页 HTTP 端口")] = 8787,
    host: Annotated[str, typer.Option("--host", help="指定监听地址（传具体 IP 时仅绑该地址，如 NetBird IP）")] = "127.0.0.1",
    lan: Annotated[
        bool,
        typer.Option("--lan/--no-lan", help="默认监听 0.0.0.0 开放局域网与 NetBird 访问；传 --no-lan 仅本机"),
    ] = True,
    config: Annotated[str | None, typer.Option("--config", help="参数配置文件路径")] = None,
    open_browser: Annotated[bool, typer.Option("--open", help="启动后自动打开浏览器")] = False,
) -> None:
    """前台启动浏览器控制与串口桥接服务（默认开放局域网/NetBird，Ctrl+C 发送 STOP 退出）。"""
    code = bridge_mod.serve(
        port=port,
        http_port=http_port,
        host=host,
        lan=lan,
        config=config,
        open_browser=open_browser,
    )
    raise typer.Exit(code=code)


# ============================== PlatformIO 固件命令 ==============================


@app.command("build")
def cmd_build(
    env: Annotated[
        list[str] | None,
        typer.Option("-e", "--env", help=f"PlatformIO 板型环境，可重复传入多个（默认 {DEFAULT_ENV}）"),
    ] = None,
    firmware_dir: Annotated[Path | None, typer.Option("--firmware-dir", help="固件工程目录")] = None,
) -> None:
    """仅编译 XIAO ESP32 固件（PlatformIO）。"""
    pio = _resolve_pio()
    fw = _resolve_firmware_dir(firmware_dir)
    envs = env or [DEFAULT_ENV]
    cmd = [*pio, "run", "-d", str(fw)]
    for item in envs:
        cmd.extend(["-e", item])
    typer.echo(f">> 编译固件 (env: {', '.join(envs)})")
    raise typer.Exit(code=_run_subprocess(cmd))


@app.command("flash")
def cmd_flash(
    env: Annotated[str, typer.Option("-e", "--env", help="PlatformIO 板型环境")] = DEFAULT_ENV,
    port: Annotated[str | None, typer.Option("-p", "--port", help="烧录串口，默认自动探测")] = None,
    firmware_dir: Annotated[Path | None, typer.Option("--firmware-dir", help="固件工程目录")] = None,
) -> None:
    """编译并烧录 XIAO ESP32 固件（PlatformIO）。"""
    pio = _resolve_pio()
    fw = _resolve_firmware_dir(firmware_dir)
    cmd = [*pio, "run", "-d", str(fw), "-e", env, "-t", "upload"]
    if port:
        cmd.extend(["--upload-port", port])
    suffix = f", port: {port}" if port else ""
    typer.echo(f">> 编译并烧录固件 (env: {env}{suffix})")
    code = _run_subprocess(cmd)
    if code == 0:
        typer.echo(">> 烧录完成。可执行 `sucker status` 或 `sucker web --open` 开始使用。")
    raise typer.Exit(code=code)


@app.command("monitor")
def cmd_monitor(
    env: Annotated[str, typer.Option("-e", "--env", help="PlatformIO 板型环境")] = DEFAULT_ENV,
    port: Annotated[str | None, typer.Option("-p", "--port", help="串口设备，默认自动探测")] = None,
    baud: Annotated[int, typer.Option("-b", "--baud", help="串口波特率")] = bridge_mod.BAUD,
    firmware_dir: Annotated[Path | None, typer.Option("--firmware-dir", help="固件工程目录")] = None,
) -> None:
    """打开 PlatformIO 串口监视器（Ctrl+C 退出）。"""
    pio = _resolve_pio()
    fw = _resolve_firmware_dir(firmware_dir)
    chosen = port or bridge_mod.find_port()
    cmd = [*pio, "device", "monitor", "-d", str(fw), "-e", env, "-b", str(baud)]
    if chosen:
        cmd.extend(["-p", chosen])
    typer.echo(f">> 打开串口监视器 (baud: {baud}{f', port: {chosen}' if chosen else ''})，Ctrl+C 退出")
    raise typer.Exit(code=_run_subprocess(cmd, allow_ctrl_c=True))


# ============================== 串口与状态 / 控制命令 ==============================


@app.command("ports")
def cmd_ports(
    port: Annotated[str | None, typer.Option("-p", "--port", help="高亮指定串口")] = None,
) -> None:
    """扫描并列出候选串口设备。"""
    ports = bridge_mod.candidate_ports()
    if not ports:
        typer.echo("没有发现候选串口设备")
        raise typer.Exit(code=0)
    preferred = port or bridge_mod.find_port()
    for item in ports:
        mark = "  <-- 将使用" if item == preferred else ""
        typer.echo(f"  {item}{mark}")


@app.command("status")
def cmd_status(
    url: Annotated[str, typer.Option("--url", help="本地 Web 桥接地址")] = DEFAULT_HTTP_URL,
    port: Annotated[str | None, typer.Option("-p", "--port", help="直连串口路径")] = None,
    direct_serial: Annotated[bool, typer.Option("--serial", help="跳过 Web API，强制直连串口查询")] = False,
    watch: Annotated[bool, typer.Option("-w", "--watch", help="持续刷新状态（Ctrl+C 退出）")] = False,
    interval: Annotated[float, typer.Option("--interval", help="--watch 刷新间隔（秒）")] = 0.5,
    as_json: Annotated[bool, typer.Option("--json", help="输出原始 JSON")] = False,
) -> None:
    """查看吸盘（气泵）、电磁阀与设备连接状态。"""
    interval = max(0.1, interval)

    if not direct_serial:
        snapshot = _http_request(url, "/api/status")
        if snapshot is not None:
            source = f"web ({url})"
            try:
                while True:
                    if as_json:
                        typer.echo(json.dumps(snapshot, ensure_ascii=False))
                    else:
                        if watch:
                            typer.echo(f"--- {time.strftime('%H:%M:%S')} ---")
                        typer.echo(_format_status(snapshot, source=source))
                    if not watch:
                        return
                    time.sleep(interval)
                    next_snap = _http_request(url, "/api/status")
                    if next_snap is None:
                        typer.echo("错误：Web 桥接服务已断开。", err=True)
                        raise typer.Exit(code=1)
                    snapshot = next_snap
            except KeyboardInterrupt:
                return

    chosen, ser = _open_serial(port)
    source = f"serial ({chosen})"
    try:
        with ser:
            _serial_handshake(ser)
            while True:
                state, lines = _serial_send_and_read(ser, "STATUS")
                if state is None:
                    typer.echo(f"错误：未收到固件状态 JSON（原始输出: {lines or '无'}）。", err=True)
                    raise typer.Exit(code=1)
                state = {"port": chosen, "connected": True, "ready": True, **state}
                if as_json:
                    typer.echo(json.dumps(state, ensure_ascii=False))
                else:
                    if watch:
                        typer.echo(f"--- {time.strftime('%H:%M:%S')} ---")
                    typer.echo(_format_status(state, source=source))
                if not watch:
                    return
                time.sleep(interval)
    except KeyboardInterrupt:
        return


@app.command("pick")
def cmd_pick(
    ms: Annotated[int, typer.Argument(help="吸取时长（毫秒，0 = 保持到放下）")] = 0,
    url: Annotated[str, typer.Option("--url", help="本地 Web 桥接地址")] = DEFAULT_HTTP_URL,
    port: Annotated[str | None, typer.Option("-p", "--port", help="直连串口路径")] = None,
    direct_serial: Annotated[bool, typer.Option("--serial", help="跳过 Web API，强制直连串口")] = False,
) -> None:
    """开启吸盘气泵（优先经由运行中的 Web 桥接，否则直连串口）。"""
    if ms < 0:
        typer.echo("错误：时长不能为负数。", err=True)
        raise typer.Exit(code=2)

    if not direct_serial:
        resp = _http_request(url, "/api/pick", {"pick_ms": ms})
        if resp is not None:
            typer.echo(f"已发送吸取指令（via web, pick_ms={ms}, ok={resp.get('ok')}）")
            return

    chosen, ser = _open_serial(port)
    with ser:
        _serial_handshake(ser)
        state, lines = _serial_send_and_read(ser, f"PICK {ms}")
    typer.echo(f"已发送 PICK {ms}（via serial {chosen}）")
    if state is not None:
        typer.echo(_format_status({"port": chosen, "connected": True, "ready": True, **state}, source=f"serial ({chosen})"))
        if ms == 0 and state.get("watchdog", 0):
            typer.echo(
                f"提示：当前未运行 `sucker web` 维持心跳，固件看门狗将在 {state['watchdog']} ms 后自动关泵。"
            )
    elif lines:
        typer.echo("\n".join(lines))


@app.command("drop")
def cmd_drop(
    ms: Annotated[int | None, typer.Argument(help="放气脉冲时长（毫秒，省略则使用默认设置）")] = None,
    url: Annotated[str, typer.Option("--url", help="本地 Web 桥接地址")] = DEFAULT_HTTP_URL,
    port: Annotated[str | None, typer.Option("-p", "--port", help="直连串口路径")] = None,
    direct_serial: Annotated[bool, typer.Option("--serial", help="跳过 Web API，强制直连串口")] = False,
) -> None:
    """关气泵并脉冲开启电磁阀放料（优先经由运行中的 Web 桥接，否则直连串口）。"""
    if ms is not None and ms < 0:
        typer.echo("错误：时长不能为负数。", err=True)
        raise typer.Exit(code=2)

    if not direct_serial:
        body: dict[str, Any] = {} if ms is None else {"drop_ms": ms}
        resp = _http_request(url, "/api/drop", body)
        if resp is not None:
            typer.echo(f"已发送放下指令（via web, drop_ms={resp.get('drop_ms')}, ok={resp.get('ok')}）")
            return

    chosen, ser = _open_serial(port)
    cmd = "DROP" if ms is None else f"DROP {ms}"
    with ser:
        _serial_handshake(ser)
        state, lines = _serial_send_and_read(ser, cmd)
    typer.echo(f"已发送 {cmd}（via serial {chosen}）")
    if state is not None:
        typer.echo(_format_status({"port": chosen, "connected": True, "ready": True, **state}, source=f"serial ({chosen})"))
    elif lines:
        typer.echo("\n".join(lines))


@app.command("stop")
def cmd_stop(
    url: Annotated[str, typer.Option("--url", help="本地 Web 桥接地址")] = DEFAULT_HTTP_URL,
    port: Annotated[str | None, typer.Option("-p", "--port", help="直连串口路径")] = None,
    direct_serial: Annotated[bool, typer.Option("--serial", help="跳过 Web API，强制直连串口")] = False,
) -> None:
    """急停：立即关闭全部四路输出。"""
    if not direct_serial:
        resp = _http_request(url, "/api/stop", {})
        if resp is not None:
            typer.echo(f"已发送急停 STOP（via web, ok={resp.get('ok')}）")
            return

    chosen, ser = _open_serial(port)
    with ser:
        _serial_handshake(ser)
        state, lines = _serial_send_and_read(ser, "STOP")
    typer.echo(f"已发送急停 STOP（via serial {chosen}）")
    if state is not None:
        typer.echo(_format_status({"port": chosen, "connected": True, "ready": True, **state}, source=f"serial ({chosen})"))
    elif lines:
        typer.echo("\n".join(lines))


@app.command("jog")
def cmd_jog(
    target: Annotated[str, typer.Argument(help="单路通道：P1 / P2（气泵）或 V1 / V2（电磁阀）")],
    ms: Annotated[int, typer.Argument(help="点动时长（毫秒，范围 1..10000）")] = 1500,
    port: Annotated[str | None, typer.Option("-p", "--port", help="直连串口路径")] = None,
) -> None:
    """单路点动核对接线（直连串口发送 TEST P1|P2|V1|V2 <ms>）。"""
    norm = target.strip().upper()
    if norm not in VALID_JOG_TARGETS:
        typer.echo(f"错误：无效通道 {target!r}，可选值：{', '.join(VALID_JOG_TARGETS)}", err=True)
        raise typer.Exit(code=2)
    if not (1 <= ms <= 10000):
        typer.echo("错误：点动时长必须在 1..10000 ms 之间。", err=True)
        raise typer.Exit(code=2)

    chosen, ser = _open_serial(port)
    wait_sec = min(11.0, ms / 1000.0 + 0.6)
    with ser:
        _serial_handshake(ser)
        state, lines = _serial_send_and_read(ser, f"TEST {norm} {ms}", wait=wait_sec)
    typer.echo(f"已执行单路点动 TEST {norm} {ms}（via serial {chosen}）")
    if state is not None:
        typer.echo(_format_status({"port": chosen, "connected": True, "ready": True, **state}, source=f"serial ({chosen})"))
    elif lines:
        typer.echo("\n".join(lines))


if __name__ == "__main__":
    sys.exit(app())
