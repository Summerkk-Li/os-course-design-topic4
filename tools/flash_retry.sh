#!/usr/bin/env bash
set -u
PORT="${1:-/dev/ttyUSB0}"
FWPKG="${2:-/home/zou/project/bearpi-pico_h3863_new/output/ws63/fwpkg/ws63-liteos-app/ws63-liteos-app_load_only.fwpkg}"
MAX_TRIES="${3:-12}"

for i in $(seq 1 "$MAX_TRIES"); do
    echo "[flash_retry] attempt $i/$MAX_TRIES: press Reset on H3863 now..."
    if timeout 45 ws63flash -b921600 --late-baud --flash "$PORT" "$FWPKG"; then
        echo "[flash_retry] SUCCESS on attempt $i"
        exit 0
    fi
done
echo "[flash_retry] FAILED after $MAX_TRIES attempts"
exit 1
