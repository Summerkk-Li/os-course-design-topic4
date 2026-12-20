#!/usr/bin/env bash
set -u
PORT="${1:-/dev/ttyUSB0}"
FWPKG="${2:-/home/zou/project/bearpi-pico_h3863_new/output/ws63/fwpkg/ws63-liteos-app/ws63-liteos-app_load_only.fwpkg}"
MAX_TRIES="${3:-12}"
PY="/home/zou/project/bearpi-pico_h3863_new/.venv/bin/python3"

for i in $(seq 1 "$MAX_TRIES"); do
    echo "[flash_retry] attempt $i/$MAX_TRIES: sending AT+RST (or press Reset on H3863)..."
    "$PY" -c "import serial; s=serial.Serial('$PORT',115200,timeout=0.3); s.write(b'AT+RST\r\n'); s.flush(); s.close()" 2>/dev/null || true
    if timeout 45 ws63flash -b921600 --late-baud --flash "$PORT" "$FWPKG"; then
        echo "[flash_retry] SUCCESS on attempt $i"
        exit 0
    fi
done
echo "[flash_retry] FAILED after $MAX_TRIES attempts"
exit 1
