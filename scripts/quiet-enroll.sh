#!/usr/bin/env bash
# Wait until this host is quiet, then take a clean enrollment from the local
# QNX QEMU guest: 3 runs to enroll, 1 run to check against them.
#   quiet-enroll.sh [OUTDIR]        default: results/vm-quiet
# Host load is logged before and after each run. Exits with the check's status
# (0 = match), 1 if it gave up or a run failed.
set -u
R="$(cd "$(dirname "$0")/.." && pwd)"
OUT="${1:-results/vm-quiet}"
cd "$R" && mkdir -p "$OUT"
busy() {  # host CPU busy % over 5 s, from /proc/stat
  read -r _ a b c d e f g h _ < /proc/stat; t1=$((a+b+c+d+e+f+g+h)); i1=$((d+e))
  sleep 5
  read -r _ a b c d e f g h _ < /proc/stat; t2=$((a+b+c+d+e+f+g+h)); i2=$((d+e))
  echo $(( 100 * ( (t2-t1) - (i2-i1) ) / (t2-t1) ))
}
deadline=$(( $(date +%s) + 4*3600 )); quiet=0
while :; do
  b=$(busy)
  if [ "$b" -lt 10 ]; then quiet=$((quiet+1)); else quiet=0; fi
  [ $quiet -ge 3 ] && break
  [ "$(date +%s)" -gt $deadline ] && { echo "GAVE UP after 4h; last busy=${b}%"; exit 1; }
  sleep 15
done
echo "quiet at $(date -Is), starting runs"
for i in 1 2 3 4; do
  pre=$(busy)
  scripts/qnx-ssh.sh ./silicon-witness-x86_64 > "$OUT/quiet-$i.json" || { echo "RUN $i FAILED"; exit 1; }
  post=$(busy)
  echo "run $i host_busy_before=${pre}% after=${post}%" | tee -a "$OUT/host-load.txt"
done
python3 verify.py enroll "$OUT"/quiet-{1,2,3}.json -o "$OUT/vm.profile.json" >/dev/null || { echo "ENROLL FAILED"; exit 1; }
echo "enroll ok"
python3 verify.py check "$OUT/quiet-4.json" "$OUT/vm.profile.json" > "$OUT/check-4.json"
rc=$?
echo "check rc=$rc ($([ $rc -eq 0 ] && echo match || echo MISMATCH))"
exit $rc
