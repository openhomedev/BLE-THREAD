#!/usr/bin/env bash
# One command: flash the prebuilt ESP32-C6 RCP image over UART, point OTBR at it, verify.
# Usage: ./flash.sh [image]     (default: prebuilt/rcp-uart.bin; FORCE=1 to reflash)
set -euo pipefail
cd "$(dirname "$0")"
IMG="${1:-prebuilt/rcp-uart.bin}"
if [ "$IMG" = prebuilt/rcp-uart.bin ]; then (cd prebuilt && sha256sum -c rcp-uart.bin.sha256); fi
sudo FORCE="${FORCE:-0}" scripts/rcp-uart.sh flash "$IMG"
sudo scripts/rcp-uart.sh otbr
sudo scripts/rcp-uart.sh check
