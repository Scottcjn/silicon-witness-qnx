#!/usr/bin/env bash
# Boot QNX 8.0 on an EMULATED aarch64 machine (QEMU virt, no KVM) and run the
# aarch64 build of silicon-witness and witnessd there. Proves the ARM build
# runs; its timing numbers describe QEMU, not ARM silicon.
#   scripts/qemu-arm/run-arm-emulated.sh [OUTDIR]     (default results/arm-qemu-tcg)
# Needs: `make`, qemu-system-aarch64, QNX SDP 8.0 sourced, and the Raspberry Pi 5
# BSP zip that ships with the SDP (the startup library comes from it).
set -euo pipefail
cd "$(dirname "$0")/../.."
OUT=${1:-results/arm-qemu-tcg}
HERE=scripts/qemu-arm
: "${QNX_TARGET:?source qnxsdp-env.sh first}"
if [ -z "${BSP_ZIP:-}" ]; then
  zips=("$QNX_TARGET"/../../bsp/BSP_raspberrypi-bcm2712-rpi5*.zip)
  BSP_ZIP=${zips[0]}
fi
[ -f "$BSP_ZIP" ] || { echo "Pi 5 BSP zip not found; set BSP_ZIP"; exit 1; }
[ -f build/silicon-witness-aarch64 ] || { echo "run make first"; exit 1; }

W=$(mktemp -d); QPID=
cleanup() { [ -n "$QPID" ] && kill "$QPID" 2>/dev/null; rm -rf "$W"; }
trap cleanup EXIT
trap 'exit 130' INT TERM
echo "== building the startup program (from the Pi 5 BSP's startup library)"
unzip -q "$BSP_ZIP" -d "$W/bsp"
make -C "$W/bsp" prebuilt >/dev/null
cp -r $HERE/board "$W/bsp/src/hardware/startup/boards/qemu"
make -C "$W/bsp/src/hardware/startup/lib" install >"$W/lib.log" 2>&1 || { tail -20 "$W/lib.log"; exit 1; }
make -C "$W/bsp/src/hardware/startup/boards/qemu/virt/aarch64/le" >"$W/board.log" 2>&1 || { tail -20 "$W/board.log"; exit 1; }

echo "== building the boot image"
mkdir "$W/img"
cp "$W/bsp/src/hardware/startup/boards/qemu/virt/aarch64/le/startup-qemu-virt-sw" \
   build/silicon-witness-aarch64 build/witnessd-aarch64 $HERE/run.sh $HERE/virt.build "$W/img/"
(cd "$W/img" && mkifs virt.build ifs-virt.bin >/dev/null)

echo "== booting (3 runs + witnessd; several minutes under emulation)"
mkdir -p "$OUT"
LOG="$OUT/console.log"; : > "$LOG"
qemu-system-aarch64 -machine virt-7.2 -cpu cortex-a57 -smp 4 -m 1G -display none -monitor none \
  -serial file:"$LOG" -kernel "$W/img/ifs-virt.bin" &
QPID=$!
for _ in $(seq 1 300); do grep -q SW-ALL-DONE "$LOG" 2>/dev/null && break; sleep 3; done
kill "$QPID" 2>/dev/null || true; wait "$QPID" 2>/dev/null || true; QPID=
grep -q SW-ALL-DONE "$LOG" || { echo "did not finish; see $LOG"; exit 1; }

python3 - "$LOG" "$OUT" <<'PY'
import re, sys
t = open(sys.argv[1], errors="replace").read().replace("\r", "")
for tag, name in [("RUN-1","run-1"),("RUN-2","run-2"),("RUN-3","run-3"),("SERVED","served-1"),("SERVED2","served-2")]:
    m = re.search(rf"SW-BEGIN-{tag}\n(.*?)\nSW-END-{tag} rc=0", t, re.S)
    if not m: sys.exit(f"{tag}: missing or failed")
    open(f"{sys.argv[2]}/{name}.json", "w").write(m.group(1) + "\n")
PY
uptime > "$OUT/host-load.txt"
bad=0
for f in "$OUT"/run-*.json "$OUT"/served-*.json; do
  printf '%-14s ' "$(basename "$f" .json)"
  rc=0; python3 verify.py judge "$f" > "$W/j.json" || rc=$?
  python3 -c 'import json,sys; o=json.load(open(sys.argv[1])); print(o["verdict"], o.get("advisory") or o.get("error", ""))' "$W/j.json"
  [ $rc -le 1 ] || bad=1    # 0 NO_VM_EVIDENCE, 1 VIRTUAL, 3 INVALID
done
[ $bad -eq 0 ] || { echo "some reports were INVALID"; exit 1; }
grep "witnessd: measured" "$LOG" || true
