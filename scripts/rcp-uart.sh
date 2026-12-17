#!/usr/bin/env bash
# =============================================================================
#  rcp-uart.sh  -  minimal ESP32-C6 RCP tool for the UART-only design
#
#  No ESP-IDF, no cloning, no building on the host. The firmware is built ONCE
#  on Windows (ESP-IDF) and copied here as a single merged image (flash at 0x0).
#  The same UART (Pi header pins 8/10) is used for flashing AND for Spinel.
#
#  Board wiring (Golden PCB, Pi header -> ESP32-C6 U13):
#    pin 8  GPIO14 TXD  -> RXD0 (GPIO17)      pin 15 GPIO22 -> EN    (R13 10k pull-up)
#    pin 10 GPIO15 RXD  <- TXD0 (GPIO16)      pin 16 GPIO23 -> GPIO9 (BOOT, R30 10k pull-up)
#                                             pin 18 GPIO24 -> GPIO8 (strap, R29 10k pull-up)
#
#  Usage (as root):
#    sudo ./rcp-uart.sh flash rcp-uart.bin   flash the image (skipped if already flashed; FORCE=1 to redo)
#    sudo ./rcp-uart.sh otbr                 point otbr-agent at the UART RCP and restart it
#    sudo ./rcp-uart.sh check                wait until OTBR talks to the RCP (ot-ctl rcp version)
#    sudo ./rcp-uart.sh reset                hardware reset of the ESP32-C6 (run mode)
#
#  Settings (environment): UART=/dev/ttyS0  UART_ALT=a5  BAUD_RCP=460800  BAUD_FLASH=460800
#                          EN=22 BOOT=23 STRAP8=24  INFRA_IF=wlan0
#  Port to the Genio: set UART=/dev/ttyS2 and replace low()/release() with libgpiod calls.
# =============================================================================
set -euo pipefail

UART="${UART:-/dev/ttyS0}"          # Pi: mini UART on pins 8/10 (ttyAMA0 with dtoverlay=miniuart-bt)
UART_ALT="${UART_ALT:-a5}"          # a5 = mini UART, a0 = PL011
BAUD_RCP="${BAUD_RCP:-460800}"      # must match the firmware (esp_ot_config.h)
BAUD_FLASH="${BAUD_FLASH:-460800}"
EN="${EN:-22}"; BOOT="${BOOT:-23}"; STRAP8="${STRAP8:-24}"
STATE_DIR=/var/lib/rcp-uart

ok()  { printf '  [OK] %s\n' "$*"; }
die() { printf '  [FAILED] %s\n' "$*" >&2; exit 1; }
[ "$EUID" -eq 0 ] || die "run with sudo"

# ---- GPIO (Pi: pinctrl). Lines are only pulled LOW or released to the pull-up, never driven HIGH.
low()     { pinctrl set "$1" op dl; }
release() { pinctrl set "$1" ip pu; }
reset_c6()      { low "$EN"; sleep 0.1; release "$EN"; }
download_mode() { release "$STRAP8"; low "$BOOT"; reset_c6; sleep 0.3; release "$BOOT"; }
run_mode()      { release "$STRAP8"; release "$BOOT"; reset_c6; }
claim_uart()    { pinctrl set 14 "$UART_ALT"; pinctrl set 15 "$UART_ALT"; }

port_free() {
  local users; users=$(fuser "$UART" 2>/dev/null | xargs || true)
  [ -z "$users" ] || die "$UART is in use by PID(s) $users (serial console or getty?)"
}

find_esptool() {
  local c u="${SUDO_USER:-pi}"
  for c in /opt/esptool/bin/python "/home/$u/.thread-br-tools/bin/python" python3; do
    if "$c" -m esptool version >/dev/null 2>&1; then ESPTOOL=("$c" -m esptool); return; fi
  done
  echo "  esptool not found: installing it once into /opt/esptool"
  python3 -m venv /opt/esptool && /opt/esptool/bin/pip install -q esptool
  ESPTOOL=(/opt/esptool/bin/python -m esptool)
}

cmd_flash() {
  local img="${1:-}" sum b
  [ -f "$img" ] || die "image not found: $img"
  [ "$(head -c1 "$img" | od -An -tx1 | tr -d ' \n')" = "e9" ] || die "$img is not a merged image for 0x0 (use build/merged-binary.bin)"
  sum=$(sha256sum "$img" | cut -d' ' -f1)
  if [ "${FORCE:-0}" != 1 ] && [ "$(cat "$STATE_DIR/flashed.sha256" 2>/dev/null)" = "$sum" ]; then
    ok "this image is already on the ESP32-C6 (FORCE=1 to flash again)"; return
  fi
  find_esptool
  systemctl stop otbr-agent 2>/dev/null || true
  claim_uart; port_free
  for b in "$BAUD_FLASH" 115200; do
    download_mode
    if "${ESPTOOL[@]}" --chip esp32c6 -p "$UART" -b "$b" --before no_reset --after no_reset \
         write_flash 0x0 "$img"; then
      run_mode
      mkdir -p "$STATE_DIR"; echo "$sum" > "$STATE_DIR/flashed.sha256"
      ok "flashed $img at $b baud"; return
    fi
    echo "  flashing at $b baud failed"
    [ "$b" = 115200 ] && break
  done
  run_mode
  die "could not flash the ESP32-C6 over $UART"
}

cmd_otbr() {
  local f=/etc/default/otbr-agent infra="${INFRA_IF:-$(ip -o route show default | awk 'NR==1{print $5}')}"
  [ -n "$infra" ] || die "no LAN interface found; set INFRA_IF=wlan0 or eth0"
  local url="spinel+hdlc+uart://${UART}?uart-baudrate=${BAUD_RCP}"
  touch "$f"; sed -i '/^[[:space:]]*OTBR_AGENT_OPTS=/d' "$f"
  echo "OTBR_AGENT_OPTS=\"-I wpan0 -B ${infra} ${url} trel://${infra}\"" >> "$f"
  ok "radio URL: $url (LAN: $infra)"
  claim_uart; release "$BOOT"; release "$STRAP8"; release "$EN"
  systemctl restart otbr-agent
  cmd_check
}

cmd_check() {
  local i out
  for i in $(seq 1 20); do
    out=$(ot-ctl rcp version 2>/dev/null || true)
    if [[ "$out" == *openthread* ]]; then ok "RCP over UART: ${out%%$'\n'*}"; return; fi
    sleep 3
  done
  journalctl -u otbr-agent -n 15 --no-pager || true
  die "OTBR does not reach the RCP (wrong image? baud? try BAUD_RCP=115200 with a 115200 build)"
}

case "${1:-}" in
  flash) shift; cmd_flash "$@" ;;
  otbr)  cmd_otbr ;;
  check) cmd_check ;;
  reset) run_mode; ok "ESP32-C6 reset" ;;
  *) sed -n '2,24p' "$0" | sed 's/^# \{0,1\}//'; exit 1 ;;
esac
