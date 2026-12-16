#!/usr/bin/env sh
set -eu

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
PORT="${PORT:-8088}"
TARGET="${1:-${CAMERA_ADB:-}}"

if [ -n "$TARGET" ]; then
    case "$TARGET" in
        *:*) ;;
        *) TARGET="${TARGET}:5555" ;;
    esac
fi

if command -v python3 >/dev/null 2>&1; then
    PY_CMD="python3"
elif command -v python >/dev/null 2>&1; then
    PY_CMD="python"
else
    echo "[ERRO] Python 3 nao encontrado no PATH." >&2
    exit 1
fi

echo "=============================================="
echo "  IPC365 / V851SE Camera Bridge"
echo "  Painel: http://localhost:${PORT}/"
if [ -n "$TARGET" ]; then
    echo "  Alvo ADB: ${TARGET}"
else
    echo "  Alvo ADB: automatico (bridge_state.json / adb)"
fi
echo "=============================================="

if [ -n "$TARGET" ]; then
    exec "$PY_CMD" "$SCRIPT_DIR/ipc365_bridge/bridge.py" --port "$PORT" --data-dir "$SCRIPT_DIR" --target "$TARGET"
else
    exec "$PY_CMD" "$SCRIPT_DIR/ipc365_bridge/bridge.py" --port "$PORT" --data-dir "$SCRIPT_DIR"
fi
