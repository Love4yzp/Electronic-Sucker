#!/usr/bin/env bash
# 启动浏览器控制服务
# 用法: ./scripts/run.sh [--port /dev/ttyACM0] [--http-port 8787] [--open]
set -euo pipefail
cd "$(dirname "$0")/.."

if ! command -v uv >/dev/null 2>&1; then
  echo "错误：未找到 uv。请先安装 uv: https://docs.astral.sh/uv/getting-started/installation/" >&2
  exit 127
fi

exec uv run host/bridge/bridge.py "$@"
