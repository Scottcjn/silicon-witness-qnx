#!/usr/bin/env bash
# End-to-end test of witnessd in the QNX QEMU guest started by boot-qemu.sh.
# Run from the repository root after `make`. Takes about a minute.
# The guest's demo user must have sudo (the SDP 8.0 quick-start image does).
set -uo pipefail
cd "$(dirname "$0")/.."
X=scripts/qnx-ssh.sh
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT
fail=0
ok()  { echo "PASS  $*"; }
bad() { echo "FAIL  $*"; fail=1; }

stop_witnessd() {  # QNX 8 hides root's processes from other users, so use sudo
  $X 'for p in $(sudo pidin arg | grep "witnessd-x86_64" | grep -v -e grep -e "pidin" | awk "{print \$1}"); do sudo kill $p; done' >/dev/null 2>&1
}

stop_witnessd; sleep 1
scripts/qnx-put.sh build/witnessd-x86_64 || { echo "upload failed"; exit 1; }
$X 'sudo sh -c "./witnessd-x86_64 > /tmp/witnessd.log 2>&1 < /dev/null &"; sleep 1'

mode=$($X 'ls -l /dev/silicon-witness' | awk '{print $1}')
[ "$mode" = "nr--------" ] && ok "registered /dev/silicon-witness, mode 0400" || bad "path mode is '$mode'"

$X 'cat /dev/silicon-witness' >/dev/null 2>&1 && bad "non-root could read" || ok "non-root read refused"

$X 'sudo cat /dev/silicon-witness' > "$TMP/1.json"
python3 verify.py judge "$TMP/1.json" > "$TMP/j.json"; rc=$?
[ $rc -eq 1 ] && ok "report is valid and judged VIRTUAL in QEMU" || bad "judge rc=$rc"

$X 'sudo cat /dev/silicon-witness' > "$TMP/2.json"
cmp -s "$TMP/1.json" "$TMP/2.json" && bad "two opens returned identical reports" || ok "each open is a fresh measurement"

$X 'sudo dd if=/dev/silicon-witness bs=37 2>/dev/null' > "$TMP/3.json"
python3 -c "import json,sys; json.load(open(sys.argv[1]))" "$TMP/3.json" 2>/dev/null \
  && ok "37-byte reads reassemble into valid JSON" || bad "chunked read is not valid JSON"

scripts/qnx-put.sh build/seekprobe-x86_64 >/dev/null
$X 'sudo ./seekprobe-x86_64' > "$TMP/seek" 2>&1 && ok "$(cat "$TMP/seek")" || bad "seek: $(cat "$TMP/seek")"

$X 'sh -c "for i in 1 2 3; do sudo cat /dev/silicon-witness > /tmp/c\$i.json & done; wait"; cat /tmp/witnessd.log' > "$TMP/log"
python3 - "$TMP/log" <<'EOF'
import re, sys
iv = sorted(tuple(map(float, m.groups()))
            for m in re.finditer(r"measured for pid \d+: ([\d.]+)\.\.([\d.]+) s \(ok\)", open(sys.argv[1]).read()))
last3 = iv[-3:]
overlap = any(b[0] < a[1] for a, b in zip(last3, last3[1:]))
print(("FAIL" if overlap or len(last3) < 3 else "PASS") +
      f"  3 concurrent readers measured one at a time ({len(iv)} logged, overlaps among last 3: {int(overlap)})")
sys.exit(1 if overlap or len(last3) < 3 else 0)
EOF
[ $? -eq 0 ] || fail=1

stop_witnessd
[ $fail -eq 0 ] && echo "ALL PASS" || echo "SOME FAILED"
exit $fail
