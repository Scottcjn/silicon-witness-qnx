#!/usr/bin/env bash
# Take N silicon-witness measurements on a QNX target into a results folder.
#   collect-runs.sh ARCH N OUTDIR      e.g.  collect-runs.sh aarch64 6 results/pi5-quiet
# Target selection: WITNESS_HOST / WITNESS_PORT (see qnx-ssh.sh). Run from the repo root
# after `make`. Keep the target idle while it runs: no other workloads.
set -uo pipefail
cd "$(dirname "$0")/.."
arch=${1:?arch: x86_64 or aarch64}; n=${2:?count}; out=${3:?output dir}
bin=build/silicon-witness-$arch
[ -f "$bin" ] || { echo "missing $bin: run make"; exit 1; }
mkdir -p "$out"
scripts/qnx-put.sh "$bin" || { echo "upload failed"; exit 1; }
scripts/qnx-ssh.sh 'uname -a' > "$out/target-uname.txt"
for i in $(seq 1 "$n"); do
  scripts/qnx-ssh.sh "./silicon-witness-$arch" > "$out/run-$i.json" 2> "$out/run-$i.err"
  if python3 -c "import json,sys; json.load(open(sys.argv[1]))" "$out/run-$i.json" 2>/dev/null; then
    echo "run $i ok"; rm -f "$out/run-$i.err"
  else
    echo "run $i FAILED (see $out/run-$i.err)"
  fi
done
