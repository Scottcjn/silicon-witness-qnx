# Codelab: Is this a real controller? Hardware evidence on QNX 8.0

**Time:** about 45 minutes, once the QNX SDP is installed.
**You will:** boot QNX 8.0 in QEMU, build a hardware-evidence tool with `qcc`, catch the VM it runs in, enroll a device, detect a substituted part, and serve the evidence from a QNX resource manager.

**You need:**

- A Linux x86_64 machine with KVM (`ls /dev/kvm` should succeed) and `qemu-system-x86_64`, `sshpass`,
  `python3`, `make`
- A free myQNX account and the QNX SDP 8.0 non-commercial licence. You accept the licence yourself.
- This repository

---

## 1. Install QNX SDP 8.0 and the QEMU image

Install SDP 8.0 with the QNX Software Center, following QNX's own guide:
<https://www.qnx.com/developers/docs/qnxeverywhere/index.html>. This codelab assumes the default location
`~/qnx800`.

The Software Center also installs the QEMU quick-start image parts. Unpack them:

```sh
cd ~/qnx800/images/qemu
sh unpack_qemu_image.sh          # creates ~/qnx800/images/qemu/qemu
```

> **Tip:** if the Software Center says your licence is inaccessible, the key has not been activated on this
> machine yet. Add it in the Software Center's licence settings before installing packages.

## 2. Boot QNX in QEMU

`scripts/boot-qemu.sh` boots the image headless with user-mode networking, so it needs no root and no
network bridge. It forwards the guest's SSH to `127.0.0.1:2222`. Run it in its own terminal:

```sh
./scripts/boot-qemu.sh           # uses 16 GB RAM and 8 CPUs; override with QNX_RAM=… QNX_CPUS=…
```

In another terminal, check that the guest answers:

```sh
./scripts/qnx-ssh.sh uname -a
# QNX qnxqemu 8.0.0 … x86pc x86_64
```

`qnx-ssh.sh` and `qnx-put.sh` use the quick-start image's demo login. It is only reachable on `127.0.0.1`
here; never expose that login on a real network.

## 3. Build with qcc

```sh
source ~/qnx800/qnxsdp-env.sh
make
```

This builds four binaries in `build/`: the one-shot tool `silicon-witness-*` and the resource manager
`witnessd-*` (step 7), each for `x86_64` (the QEMU guest) and `aarch64` (ARM boards). Each is one `qcc` line;
for x86_64:

```sh
qcc -Vgcc_ntox86_64 -O2 -g -Wall -Wextra -o build/silicon-witness-x86_64 src/witness.c -lm -lsocket
qcc -Vgcc_ntox86_64 -O2 -g -Wall -Wextra -DWITNESS_NO_MAIN -o build/witnessd-x86_64 \
    src/witnessd.c src/witness.c -lm -lsocket
```

For ARM, swap in `-Vgcc_ntoaarch64le`.

`-lsocket` is needed on QNX for `getifaddrs()`. Unlike Linux, QNX keeps the socket API in its own library.

## 4. Take a measurement

```sh
./scripts/qnx-put.sh build/silicon-witness-x86_64
./scripts/qnx-ssh.sh ./silicon-witness-x86_64 > report.json
```

The run takes 6–10 seconds. Open `report.json`. The program uses three QNX-specific interfaces:

- **`ClockCycles()`**: QNX's free-running cycle counter. `SYSPAGE_ENTRY(qtime)->cycles_per_sec` from the
  system page converts it to time. The instruction-jitter and cache checks use it.
- **`SCHED_FIFO` with `clock_nanosleep(TIMER_ABSTIME)`**: the timer check runs as a real-time thread and
  records how late each 1 ms wake-up arrives. `tick_ns` is the kernel tick from `ClockPeriod()`. On QNX 8.0
  you can read it but not change it.
- **The system page** (`_syspage_ptr->num_cpu`): the kernel's own record of the hardware.

## 5. Judge it on the host

The device only measures. The judgement happens on a machine you trust:

```sh
python3 verify.py judge report.json
```

Under QEMU/KVM you should see something like:

```json
{
  "verdict": "VIRTUAL",
  "hard_evidence": [
    "cpuid hypervisor bit set (vendor 'KVMKVMKVM')",
    "virtual network hardware: mac_oui:vtnet0:qemu_kvm",
    "virtual network hardware: ifname:vtnet0"
  ],
  …
}
```

The exit code is 1 for `VIRTUAL`, so scripts and CI can use it directly.

**Why "NO_VM_EVIDENCE" and not "REAL"?** A well-configured hypervisor can hide the CPUID bit and pass a
physical network card through. The verifier only claims what it can show.

## 6. Enroll a device and catch a substitute

Take three more measurements and enroll them as this unit's profile:

```sh
for i in 1 2 3; do ./scripts/qnx-ssh.sh ./silicon-witness-x86_64 > enroll-$i.json; done
python3 verify.py enroll enroll-1.json enroll-2.json enroll-3.json -o unit.profile.json
```

Enroll with the host otherwise idle. Load on the host changes the cache curve in both directions (see step 8).

Check a fresh measurement against the profile:

```sh
./scripts/qnx-ssh.sh ./silicon-witness-x86_64 > fresh.json
python3 verify.py check fresh.json unit.profile.json      # exit 0, "match": true
```

Now build a "substitute part": the same identity, but with a smaller cache, so the 256 KB–1 MB sizes now
fall through to slower memory:

```sh
python3 - <<'EOF'
import json
r = json.load(open("fresh.json"))
for p in r["cache_tone"]["points"]:
    if p["kb"] in (256, 512, 1024):
        p["ns"] *= 2.5
json.dump(r, open("substitute.json", "w"))
EOF
python3 verify.py check substitute.json unit.profile.json  # exit 1
```

The check reports which cache sizes moved, and how far the whole curve shifted:

```text
cache_tone 256 KB: 6.68 ns vs enrolled 2.69 ns (2.48x)
cache_tone 512 KB: 6.95 ns vs enrolled 3.17 ns (2.19x)
cache_tone 1024 KB: 14.65 ns vs enrolled 4.53 ns (3.23x)
cache_tone curve: 1.46x enrolled overall
```

(These are from our run; your numbers will differ.)

## 7. Serve evidence as a QNX resource manager

On QNX, services are usually *resource managers*: a process registers a path, and clients use ordinary
`open()`/`read()`. The microkernel turns those calls into messages to the server. `witnessd` does this for
silicon-witness:

```sh
./scripts/qnx-put.sh build/witnessd-x86_64
./scripts/qnx-ssh.sh 'sudo sh -c "./witnessd-x86_64 > /tmp/witnessd.log 2>&1 < /dev/null &"'
./scripts/qnx-ssh.sh 'ls -l /dev/silicon-witness'            # nr-------- root: mode 0400
./scripts/qnx-ssh.sh 'sudo cat /dev/silicon-witness' > served.json
python3 verify.py judge served.json
```

Things to notice in [`src/witnessd.c`](src/witnessd.c):

- **Extended OCB.** QNX creates an *open control block* for each `open()`. `witnessd` adds a report pointer
  to it (`struct witness_ocb`), so the first read after each open takes its own fresh measurement, freed by `ocb_free` on close.
- **Single-threaded dispatch.** While one measurement runs inside `io_read`, other readers wait in the kernel's
  message queue. Try three at once and read the server's log; the time windows never overlap:

  ```sh
  ./scripts/qnx-ssh.sh 'sh -c "for i in 1 2 3; do sudo cat /dev/silicon-witness > /tmp/c\$i.json & done; wait"; cat /tmp/witnessd.log'
  ```

- **No `open_memstream`.** QNX 8's libc doesn't provide it, so the shared core writes the report into its own
  growing buffer (`witness_report_mem` in `src/witness.c`).
- **QNX 8 hides root's processes from other users.** To find and stop `witnessd`, use `sudo pidin arg`.

`scripts/test-witnessd.sh` runs all of this as an automated test.

## 8. Experiment: what load does to the evidence

Start something memory-heavy on the **host**, such as a large compile or an LLM benchmark, and measure again.
In our run at a host load average of ~16:

- the 4 MB–64 MB points, which use the shared L3 cache and DRAM, roughly doubled;
- the L1 points came out about 30% *faster* than on a quiet host.

Both effects are real. Memory contention slows the shared levels, while the busy host runs its cores at a higher
clock, so a cache hit takes fewer nanoseconds. `ClockCycles()` ticks at a fixed rate, so it can't see that by
itself. That's why each cache point also records `core_mhz`, measured with a chain of dependent adds before and
after the point, `clock_spread` (how much those two samples disagree) and `cycles` (the latency in core cycles). Compare the `ns` and `cycles` columns of a quiet run and a
loaded run:

```sh
python3 -c "import json,sys; [print(p['kb'], p['ns'], p['cycles'], p['core_mhz']) for p in json.load(open(sys.argv[1]))['cache_tone']['points']]" report.json
```

One more thing this taught us: an idle core needs time to speed up. Our first version sampled the clock for only
25 µs right after an idle gap, read 545–2153 MHz on a 4.8 GHz core, and reported L1 at an impossible 1.78 cycles.
Now the tool spins for 2 ms before each sample, and L1 reads about 4 cycles, which is this core's real figure.
The lesson: enroll and check under the same conditions, check every number against known physics, and set
tolerances from real-hardware data.

## 9. ARM without a board, and catching the emulator

No Raspberry Pi to hand? You can still run the aarch64 build. QEMU can emulate a whole ARM machine on your x86
laptop. QNX's own startup package for that machine needs a licence the free tier doesn't include, so
`scripts/qemu-arm/` builds a small one from the Raspberry Pi 5 BSP that ships with the SDP:

```sh
source ~/qnx800/qnxsdp-env.sh
scripts/qemu-arm/run-arm-emulated.sh build/arm-emu     # about 90 seconds
```

It boots QNX 8.0 on four emulated Cortex-A57 cores, runs `silicon-witness-aarch64` three times and `witnessd`
twice, and saves the reports. Look at what `judge` says:

```sh
python3 verify.py judge build/arm-emu/run-1.json
```

The verdict is `NO_VM_EVIDENCE`: ARM has no CPUID hypervisor bit, and this machine has no network card to
flag. But look at the `advisory` list: an "emulation signature" line. They come from `insn_mix`, which
times chains of five instruction kinds:

```sh
python3 -c "import json; m=json.load(open('build/arm-emu/run-1.json'))['insn_mix']; \
print({k: round(m[k]/m['add'], 1) for k in m if k not in ('unit', 'estimator')})"
```

On a real core, an fp add costs 2–5 integer adds, a ratio fixed by the pipeline design and documented in
optimization guides and independent latency tables. QEMU does ARM floating point in software helper routines, so an fp add costs about 13
integer adds (`fadd` 13.7 in our run) and an fp divide only about 1.5 fp adds (`fdiv` 19.8). Run the same
one-liner on a report from the x86 QEMU image of step 4. KVM runs instructions on the real CPU, so you'll see
the real ratios: on a Zen 4, `fadd` 2.8 and `fdiv` 12.2, so a divide costs about four fp adds.

The check stays advisory until real ARM hardware confirms its thresholds, which is the next step.

## 10. On real hardware

> **Not yet verified.** This section will be completed with measured numbers from a Raspberry Pi running
> QNX 8.0. Until then, treat it as a plan, not instructions.

Copy `build/silicon-witness-aarch64` to the board and repeat steps 4–6. On ARM the CPUID check is not
available (`cpuid_bit` is `-1`), so today `judge` can only say `VIRTUAL` from the network check. A real board
should show no emulation signature in step 9's one-liner. The timing
checks are advisory until their thresholds are calibrated, and the cache curve is used by enroll/check, not by
`judge`.

## What you learned

- How to boot QNX 8.0 in QEMU without root, and cross-build for x86_64 and aarch64 with `qcc`
- QNX timing interfaces: `ClockCycles()`, the system page, `SCHED_FIFO` timers and `ClockPeriod()`
- How to write a QNX resource manager with a per-open OCB, and how single-threaded dispatch serialises clients
- Why the device should report evidence and leave the verdict to someone else
- Why the whole curve is a better test than single noisy points, and why a minimum beats an average for
  latency under interference
- The limits: this detects substitution, not cloning, and "no VM evidence" is not proof of real silicon
