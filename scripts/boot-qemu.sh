#!/usr/bin/env bash
# Boot the QNX SDP 8.0 QEMU quick-start image headless.
# Differences from QNX's own runimage: user-mode NAT instead of a host bridge
# (no root or qemu-bridge-helper needed), SSH forwarded to 127.0.0.1:2222,
# serial console on a local telnet socket (127.0.0.1:4555).
# Needs a Linux x86_64 host with KVM.
set -euo pipefail
IMG="${QNX_IMG:-$HOME/qnx800/images/qemu/qemu}"
LOG="${QNX_CONSOLE_LOG:-$PWD/qemu-console.log}"
RAM="${QNX_RAM:-16G}"   # tested value; lower it via QNX_RAM if needed
CPUS="${QNX_CPUS:-8}"    # tested value
cd "$IMG"
exec qemu-system-x86_64 \
  -pidfile output/qemu.pid \
  -nographic \
  -serial telnet:127.0.0.1:4555,server,nowait,logfile="$LOG" \
  -monitor none \
  -m "$RAM" -smp "$CPUS" -enable-kvm -cpu host \
  -drive file=output/disk-qemu.vmdk,if=ide,id=drv0 \
  -netdev user,id=net0,hostfwd=tcp:127.0.0.1:2222-:22 \
  -device virtio-net-pci,netdev=net0,mac=52:54:00:cf:bf:ed \
  -object rng-random,filename=/dev/urandom,id=rng0 -device virtio-rng-pci,rng=rng0 \
  -kernel output/ifs.bin
