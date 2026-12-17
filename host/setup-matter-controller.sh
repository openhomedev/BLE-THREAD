#!/usr/bin/env bash
# =============================================================================
#  setup-matter-controller.sh  -  make Pi-180 a Matter hub on our UART Thread radio
#
#  1) checks OTBR / Thread / routing (ESP32-C6 RCP over UART)
#  2) installs Docker (if missing) and runs the Matter Server (controller daemon,
#     WebSocket API on port 5580, uses the Pi's Bluetooth to commission devices)
#  3) gives the controller our Thread network (dataset) and lists its nodes
#  4) optional: commissions a device if you pass its 11-digit code
#
#  Usage:   sudo bash setup-matter-controller.sh              # setup + checks
#           sudo bash setup-matter-controller.sh 35603349057  # + commission a device
#  Note: don't run chip-tool at the same time (both use Bluetooth).
# =============================================================================
set -uo pipefail
ot-ctl() { command ot-ctl "$@" | tr -d '\r'; }   # ot-ctl answers end with \r: strip it
CODE="${1:-}"
IMAGE="${IMAGE:-ghcr.io/home-assistant-libs/python-matter-server:stable}"
DATA=/home/openhome/matter
VENV=/opt/matter-test

ok()   { printf '  [OK]   %s\n' "$*"; }
warn() { printf '  [WARN] %s\n' "$*"; }
fail() { printf '  [FAIL] %s\n' "$*"; exit 1; }
[ "$EUID" -eq 0 ] || fail "run with sudo"

echo "== 1. Thread border router (OTBR + ESP32-C6 over UART)"
command -v ot-ctl >/dev/null || fail "ot-ctl not found (OTBR not installed)"
ver=$(ot-ctl rcp version 2>/dev/null | head -1)
[[ "$ver" == *openthread* ]] && ok "RCP: $ver" || fail "RCP not answering (run: ./rcp-uart.sh otbr)"
st=$(ot-ctl state | head -1); nn=$(ot-ctl networkname | head -1)
[[ "$st" =~ ^(leader|router)$ ]] && ok "Thread: $nn, state $st" || fail "Thread state is '$st' (run: ot-ctl ifconfig up; ot-ctl thread start)"
[ "$(ot-ctl br state | head -1)" = running ] && ok "border routing: running" || warn "border routing not running"
ok "OMR prefix: $(ot-ctl br omrprefix | head -1)"
[ "$(sysctl -n net.ipv6.conf.all.forwarding)" = 1 ] && ok "IPv6 forwarding on" || { sysctl -w net.ipv6.conf.all.forwarding=1 >/dev/null; warn "IPv6 forwarding was off: enabled now (not persistent)"; }
DATASET=$(ot-ctl dataset active -x | head -1 | tr -d '\r\n ')
[[ "$DATASET" =~ ^0e08 ]] && ok "dataset read (${#DATASET} hex chars)" || fail "could not read the Thread dataset"

echo "== 2. Bluetooth"
if bluetoothctl show 2>/dev/null | grep -q 'Powered: yes'; then ok "Bluetooth powered"; else
  bluetoothctl power on >/dev/null 2>&1; sleep 1
  bluetoothctl show | grep -q 'Powered: yes' && ok "Bluetooth powered on" || warn "Bluetooth not powered: commissioning will fail"; fi
pkill -f 'chip-tool' 2>/dev/null && warn "stopped a running chip-tool (Bluetooth must be free)"

echo "== 3. Docker + Matter Server"
if ! command -v docker >/dev/null; then
  echo "  installing Docker (a few minutes)..."
  curl -fsSL https://get.docker.com | sh >/tmp/docker-install.log 2>&1 || fail "Docker install failed (see /tmp/docker-install.log)"
fi
ok "docker $(docker --version | awk '{print $3}' | tr -d ,)"
mkdir -p "$DATA"
if docker ps --format '{{.Names}}' | grep -qx matter-server; then
  ok "matter-server already running"
else
  docker rm -f matter-server >/dev/null 2>&1
  docker pull "$IMAGE" >/tmp/matter-pull.log 2>&1 || fail "could not pull $IMAGE (see /tmp/matter-pull.log; the image name may have changed)"
  docker run -d --name matter-server --restart=unless-stopped --network=host --privileged \
    -v "$DATA":/data -v /run/dbus:/run/dbus:ro "$IMAGE" \
    --storage-path /data --paa-root-cert-dir /data/credentials --bluetooth-adapter 0 >/dev/null \
    || fail "could not start matter-server"
  ok "matter-server started"
fi
for i in $(seq 1 60); do ss -tln | grep -q ':5580 ' && break; sleep 2; done
ss -tln | grep -q ':5580 ' && ok "controller API listening on ws://localhost:5580/ws" \
  || { docker logs --tail 30 matter-server; fail "port 5580 not open after 2 min (logs above)"; }

echo "== 4. Controller test (WebSocket API)"
[ -x "$VENV/bin/python" ] || { python3 -m venv "$VENV" && "$VENV/bin/pip" install -q websockets; }
DATASET="$DATASET" CODE="$CODE" "$VENV/bin/python" - <<'PY'
import asyncio, json, os, websockets
DATASET, CODE = os.environ["DATASET"], os.environ.get("CODE", "")
async def main():
    async with websockets.connect("ws://localhost:5580/ws", max_size=None) as ws:
        info = json.loads(await ws.recv())
        print(f"  [OK]   controller up: sdk {info.get('sdk_version')}, fabric {info.get('fabric_id')}")
        n = 0
        async def cmd(name, args, timeout=30):
            nonlocal n; n += 1; mid = f"{name}-{n}"
            await ws.send(json.dumps({"message_id": mid, "command": name, "args": args}))
            async def wait():
                while True:
                    m = json.loads(await ws.recv())
                    if m.get("message_id") == mid: return m
            return await asyncio.wait_for(wait(), timeout)
        r = await cmd("set_thread_dataset", {"dataset": DATASET})
        print("  [OK]   controller uses our Thread network" if "error_code" not in r
              else f"  [FAIL] set_thread_dataset: {r}")
        if CODE:
            print(f"  ...    commissioning {CODE} over Bluetooth (put the device in pairing mode now)")
            try:
                r = await cmd("commission_with_code", {"code": CODE}, timeout=300)
                if "error_code" in r:
                    print(f"  [FAIL] commission: {r.get('details') or r}")
                    print("         see: sudo docker logs --tail 80 matter-server")
                else:
                    print(f"  [OK]   commissioned: node {r.get('result', {}).get('node_id')}")
            except asyncio.TimeoutError:
                print("  [FAIL] commissioning timed out (device not in Matter pairing mode?)")
        r = await cmd("get_nodes", {})
        nodes = r.get("result", [])
        print(f"  [OK]   nodes known to the controller: {len(nodes)}")
        for nd in nodes:
            print(f"         node {nd.get('node_id')}: available={nd.get('available')}")
asyncio.run(main())
PY

echo "== 5. Thread side"
echo "  children on our radio:"; ot-ctl child table | sed 's/^/    /'
echo "  SRP (Matter) hosts:";    ot-ctl srp server host | sed 's/^/    /'
echo "== done. Controller API: ws://localhost:5580/ws   logs: sudo docker logs matter-server"
