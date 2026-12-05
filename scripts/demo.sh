#!/usr/bin/env bash
# Narrated terminal demo of silicon-witness, for screen recording.
#   scripts/demo.sh [ARCH]             ARCH: x86_64 (default, QEMU) or aarch64 (Pi)
# Target: WITNESS_HOST / WITNESS_PORT as for qnx-ssh.sh (default: local QEMU).
# PROFILE=path.json  check against an existing profile instead of enrolling 3 fresh runs
# DEMO_WITNESSD=1    also show the resource manager (needs sudo on the target)
# DEMO_ARM_EMU=1     also boot QNX on an emulated ARM machine and catch it (about 90 s;
#                    needs the Pi 5 BSP zip, see scripts/qemu-arm/run-arm-emulated.sh)
# DEMO_NOPAUSE=1     don't wait for Enter between steps
# Run from the repository root after `make`.
set -uo pipefail
cd "$(dirname "$0")/.."
ARCH=${1:-x86_64}
X=scripts/qnx-ssh.sh
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT

B=$'\e[1m'; D=$'\e[2m'; G=$'\e[32m'; R=$'\e[31m'; N=$'\e[0m'
step()  { echo; echo "${B}== $*${N}"; }
say()   { echo "${D}$*${N}"; }
pause() { [ -n "${DEMO_NOPAUSE:-}" ] || read -r -p "${D}[Enter]${N}" _; }
run()   { echo "${B}\$ $*${N}"; }

summary() {  # one screen of the evidence that matters
  python3 - "$1" <<'EOF'
import json, sys
r = json.load(open(sys.argv[1]))
hv = r["hypervisor"]
print(f"  cpu          {r['cpu_brand'] or '(not reported on this architecture)'}  x{r['cpus']}")
print(f"  hypervisor   cpuid_bit={hv['cpuid_bit']}  vendor={hv['vendor']!r}")
print(f"  vm_nics      {r['vm_nics'] or 'none'}")
print(f"  timer        wake-to-wake wobble {r['timer_jitter']['successive_diff_us']:.1f} us")
print(f"  insn jitter  {r['insn_jitter']['spikes_over_10x_median']} spikes > 10x median")
if "insn_mix" in r:
    m = r["insn_mix"]
    print(f"  insn mix     fp add = {m['fadd'] / m['add']:.1f} int adds, fp mul = {m['fmul'] / m['add']:.1f}"
          "   (real cores 2-5)")
print("  cache tone   " + "  ".join(f"{p['kb'] if p['kb'] < 1024 else str(p['kb'] // 1024) + 'M'}"
                                     f"{'K' if p['kb'] < 1024 else ''}:{p['ns']:.1f}ns"
                                     for p in r["cache_tone"]["points"]))
EOF
}

verdict() {  # coloured one-liner from verify.py's JSON output
  python3 - "$1" <<'EOF'
import json, sys
o = json.load(open(sys.argv[1]))
G, R, N = "\033[32m", "\033[31m", "\033[0m"
if "verdict" in o and "hard_evidence" in o:
    c = R if o["verdict"] == "VIRTUAL" else G
    print(f"  verdict: {c}{o['verdict']}{N}")
    for e in o["hard_evidence"]:
        print(f"    - {e}")
    for a in o.get("advisory", []):
        print(f"    \033[33m~ advisory: {a}{N}")
elif "match" in o:
    print(f"  match: {G if o['match'] else R}{o['match']}{N}   whole curve {o['cache_geomean_ratio']}x enrolled")
    for m in o["mismatches"]:
        print(f"    - {m}")
else:
    print(f"  {R}{o.get('verdict')}{N}: {o.get('error')}")
EOF
}

measure() { $X "./silicon-witness-$ARCH" > "$1"; }

step "silicon-witness: is this QNX target real silicon?"
say "The device only measures. A host it doesn't control does the judging."
run "uname -a   (on the target)"
$X 'uname -a'
scripts/qnx-put.sh "build/silicon-witness-$ARCH" >/dev/null || { echo "upload failed"; exit 1; }
pause

step "1. Measure on the target (about 8 seconds)"
run "./silicon-witness-$ARCH > report.json"
measure "$TMP/report.json" || { echo "measurement failed"; exit 1; }
summary "$TMP/report.json"
pause

step "2. Judge on a trusted host"
run "python3 verify.py judge report.json"
python3 verify.py judge "$TMP/report.json" > "$TMP/j.json"
verdict "$TMP/j.json"
say "It never says 'real': no VM evidence is not proof of real silicon."
pause

step "3. Enroll this unit"
if [ -n "${PROFILE:-}" ]; then
  run "using enrolled profile $PROFILE"
  cp "$PROFILE" "$TMP/unit.profile.json"
else
  run "3 runs -> verify.py enroll ... -o unit.profile.json"
  for i in 1 2 3; do measure "$TMP/e$i.json" && echo "  run $i measured"; done
  python3 verify.py enroll "$TMP"/e{1,2,3}.json -o "$TMP/unit.profile.json" >/dev/null && echo "  enrolled"
fi
pause

step "4. Same unit, measured again"
run "python3 verify.py check fresh.json unit.profile.json"
measure "$TMP/fresh.json"
python3 verify.py check "$TMP/fresh.json" "$TMP/unit.profile.json" > "$TMP/c.json"
verdict "$TMP/c.json"
pause

step "5. A substitute part: same name, smaller cache"
say "Same identity fields, but 256 KB-1 MB now miss the cache."
python3 - "$TMP/fresh.json" "$TMP/sub.json" <<'EOF'
import json, sys
r = json.load(open(sys.argv[1]))
for p in r["cache_tone"]["points"]:
    if p["kb"] in (256, 512, 1024):
        p["ns"] *= 2.5
json.dump(r, open(sys.argv[2], "w"))
EOF
run "python3 verify.py check substitute.json unit.profile.json"
python3 verify.py check "$TMP/sub.json" "$TMP/unit.profile.json" > "$TMP/s.json"
verdict "$TMP/s.json"
pause

if [ -n "${DEMO_WITNESSD:-}" ]; then
  step "6. As a QNX resource manager: /dev/silicon-witness"
  scripts/qnx-put.sh "build/witnessd-$ARCH" >/dev/null
  run "witnessd-$ARCH &      then:  cat /dev/silicon-witness"
  $X "sudo sh -c './witnessd-$ARCH > /tmp/witnessd.log 2>&1 < /dev/null &'; sleep 1; ls -l /dev/silicon-witness"
  $X 'sudo cat /dev/silicon-witness' > "$TMP/served.json"
  python3 verify.py judge "$TMP/served.json" > "$TMP/js.json"
  verdict "$TMP/js.json"
  $X "for p in \$(sudo pidin arg | grep 'witnessd-$ARCH' | grep -v -e grep -e pidin | awk '{print \$1}'); do sudo kill \$p; done"
  pause
fi

if [ -n "${DEMO_ARM_EMU:-}" ]; then
  step "7. An emulated ARM machine: no CPUID, no network card"
  say "QEMU emulates a whole ARM board in software. Nothing to flag... except the physics."
  run "scripts/qemu-arm/run-arm-emulated.sh   (boots QNX 8.0 on emulated Cortex-A57 cores)"
  if scripts/qemu-arm/run-arm-emulated.sh "$TMP/arm" >"$TMP/arm.log" 2>&1; then
    summary "$TMP/arm/run-1.json"
    run "python3 verify.py judge arm-report.json"
    python3 verify.py judge "$TMP/arm/run-1.json" > "$TMP/ja.json"
    verdict "$TMP/ja.json"
    say "No hard evidence. But real cores measure 2-5 here, not ~13: flagged as advisory until a real Pi confirms."
  else
    echo "  emulated run failed; see output below"; tail -5 "$TMP/arm.log"
  fi
  pause
fi

echo
echo "${B}Evidence, not a claim: the device measures, someone else decides.${N}"
