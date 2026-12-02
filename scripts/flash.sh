#!/usr/bin/env bash
# 使用 PlatformIO 编译并烧录 XIAO ESP32 固件
# 用法:
#   ./scripts/flash.sh                                    # 默认 xiao_esp32c3，自动探测串口
#   ./scripts/flash.sh -e xiao_esp32s3                    # 指定板型 env
#   ./scripts/flash.sh -e xiao_esp32c3 -p /dev/ttyACM0    # 指定板型与串口
#   ./scripts/flash.sh -e xiao_esp32s3 --build-only       # 仅编译不烧录
set -euo pipefail
cd "$(dirname "$0")/.."

ENV="xiao_esp32c3"
PORT=""
BUILD_ONLY=0

while [[ $# -gt 0 ]]; do
  case "$1" in
    -e|--env)
      ENV="$2"
      shift 2
      ;;
    -p|--port)
      PORT="$2"
      shift 2
      ;;
    --build-only)
      BUILD_ONLY=1
      shift
      ;;
    -h|--help)
      sed -n '2,8p' "$0"
      exit 0
      ;;
    *)
      # 兼容旧的位置参数写法: ./scripts/flash.sh /dev/ttyACM0
      PORT="$1"
      shift
      ;;
  esac
done

if command -v pio >/dev/null 2>&1; then
  PIO=(pio)
elif command -v uvx >/dev/null 2>&1; then
  PIO=(uvx --from platformio pio)
else
  echo "错误：未找到 pio 或 uvx。请先安装 uv (https://docs.astral.sh/uv/) 或执行: uv tool install platformio" >&2
  exit 127
fi

if [[ "$BUILD_ONLY" -eq 1 ]]; then
  echo ">> 编译固件 (env: $ENV)"
  "${PIO[@]}" run -d firmware -e "$ENV"
  exit 0
fi

echo ">> 编译并烧录固件 (env: $ENV${PORT:+, port: $PORT})"
ARGS=(-d firmware -e "$ENV" -t upload)
if [[ -n "$PORT" ]]; then
  ARGS+=(--upload-port "$PORT")
fi
"${PIO[@]}" run "${ARGS[@]}"

echo ">> 完成。可执行下面的命令验证固件："
echo "   uv run tests/hil/serial_test.py --seq"
