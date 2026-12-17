#!/usr/bin/env bash
# pair-lock.sh - re-pair the Ultraloq Bolt SE after a factory reset
# Run as openhome, WITHOUT sudo:   bash pair-lock.sh
# Optional overrides:              NODE=4 TRIES=5 bash pair-lock.sh
set -u

NODE=${NODE:-3}                 # chip-tool node ID for the lock
PASSCODE=${PASSCODE:-80370401}  # from Matter code 3560-334-9057
DISC=${DISC:-3926}              # lock's Bluetooth name MATTER-3926
TRIES=${TRIES:-3}
PAA=${PAA:-$HOME/chip-certs/credentials/production/paa-root-certs}
LOG=$HOME/pair-lock-$(date +%Y%m%d-%H%M%S).log

ot()  { sudo ot-ctl "$@" | tr -d '\r'; }
say() { printf '\n== %s\n' "$*"; }
die() { echo "ERROR: $*"; exit 1; }
thread_up() { case "$(ot state | head -1)" in leader|router) return 0;; *) return 1;; esac; }

[ "$(id -u)" -ne 0 ] || die "run without sudo (chip-tool keeps its data per user)"
command -v chip-tool >/dev/null || die "chip-tool not found"
[ -d "$PAA" ] || die "PAA certificate folder missing: $PAA"

say "1/4 Thread network"
if ! thread_up; then
  echo "Not up ($(ot state | head -1)) - restarting otbr-agent"
  sudo systemctl restart otbr-agent
  for _ in $(seq 1 20); do
    sleep 2
    thread_up && break
    [ "$(ot state | head -1)" = disabled ] && { ot ifconfig up >/dev/null; ot thread start >/dev/null; }
  done
fi
thread_up || die "Thread network not up: $(ot state | head -1)"
echo "state: $(ot state | head -1), channel $(ot channel | head -1), PAN $(ot panid | head -1)"
DATASET=$(ot dataset active -x | head -1)
[ ${#DATASET} -gt 20 ] || die "no active Thread dataset"

say "2/4 Bluetooth"
sudo rfkill unblock bluetooth 2>/dev/null
sudo bluetoothctl power on >/dev/null 2>&1
echo "Close the Xthings app and turn your PHONE Bluetooth OFF."

say "3/4 Pairing lock as node $NODE (log: $LOG)"
OK=0
for t in $(seq 1 "$TRIES"); do
  echo ">>> Attempt $t/$TRIES - PRESS THE LOCK BUTTON NOW"
  chip-tool pairing ble-thread "$NODE" "hex:$DATASET" "$PASSCODE" "$DISC" \
      --paa-trust-store-path "$PAA" 2>&1 | tee -a "$LOG" | \
    grep --line-buffered -E "New device scanned|stage '(SecurePairing|AttestationVerification|SendNOC|ThreadNetworkEnable|FindOperational)|completed with success|Timeout|Error" | \
    sed -E 's/^\[[0-9.]+\] \[[0-9:]+\] \[[A-Z]+\] *//'
  if grep -q 'commissioning completed with success' "$LOG"; then OK=1; break; fi
  echo "Not paired yet - retrying in 5 s"
  sleep 5
done
[ "$OK" -eq 1 ] || die "pairing failed after $TRIES tries - see $LOG"

say "4/4 Check"
sleep 5
echo "-- Thread children (lock should be listed):"
ot child table | grep -E '^\| +[0-9]' || echo "(none yet)"
echo "-- Lock state:"
R=$(chip-tool doorlock read lock-state "$NODE" 1 2>&1 | grep -oE 'LockState: [0-9]+|Timeout|Error.*' | head -1)
case "$R" in
  "LockState: 1") echo "Connected - LOCKED" ;;
  "LockState: 2") echo "Connected - UNLOCKED" ;;
  *)              echo "Read result: ${R:-no answer} (try again in a few seconds)" ;;
esac
echo
echo "Done. Lock = node $NODE. Control:"
echo "  chip-tool doorlock lock-door   $NODE 1 --timedInteractionTimeoutMs 1000"
echo "  chip-tool doorlock unlock-door $NODE 1 --timedInteractionTimeoutMs 1000"
