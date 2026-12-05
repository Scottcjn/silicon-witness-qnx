# silicon-witness

**Is this QNX target a real physical controller, or a VM, an emulator or a substitute part standing in for one?**

`silicon-witness` is a small C program for QNX 8.0 that measures the hardware it runs on and prints the raw
evidence as JSON. `witnessd` serves the same evidence as a QNX resource manager at `/dev/silicon-witness`.
A separate verifier, `verify.py`, judges that evidence on a machine the device does not control.

It uses no keys, no TPM and no cryptography. Cryptographic attestation proves *which key* signed a message;
it does not prove *what silicon* is running. A cloned key in a virtual machine still signs correctly. This tool
looks at the physics instead: timer behaviour, cycle-level jitter and the latency curve of the cache hierarchy.
The two approaches are complementary.

## Why it matters

- **Counterfeit or substituted controllers.** A relabeled cheaper part, or a board with a different CPU, behaves
  differently at the cache and timer level even when it reports the expected model name.
- **Virtual stand-ins.** A test rig or a fleet report that claims "real ECU" but is running in a hypervisor.
- **Fleets of fake devices.** Any system that pays or trusts per physical device (licensing, telemetry,
  reward schemes) can be gamed by spinning up VMs. Most VM detection in the wild reads Linux-only files
  (`/sys/class/dmi`, `/proc/cpuinfo`, `/proc/scsi`) that don't exist on QNX, so it reports nothing there.
  This tool uses QNX's own interfaces instead.

## Design: the device measures, someone else judges

The device never says "I am real". A compromised device could print that. It reports measurements, and the
verifier decides what they mean. Faking a whole plausible cache-latency curve is much harder than faking a flag.

| # | Check | What it measures | Why a VM or substitute differs |
|---|---|---|---|
| 1 | `hypervisor` | CPUID hypervisor bit and vendor leaf (x86_64) | Hypervisors set it, e.g. `KVMKVMKVM` |
| 1b | `vm_nics` | MAC address prefixes and interface names | QEMU `52:54:00`, `vtnet0`, VMware, Xen, Hyper-V, ... (works on ARM too) |
| 2 | `timer_jitter` | Wake-up lateness of a 1 ms real-time timer, plus wake-to-wake wobble | VM exits and host scheduling add wobble |
| 3 | `insn_jitter` | Cycle-count spread of a fixed instruction block | Spikes from interrupts and VM exits |
| 4 | `clock_drift` | `ClockCycles()` against `CLOCK_MONOTONIC`, in ppm | Different oscillators and virtualised counters |
| 5 | `cache_tone` | Pointer-chase latency from 4 KB to 64 MB, fastest of 8 repeats, with the core clock measured next to each point (latency in ns and in core cycles) | The cache sizes and latencies of a specific part |
| 6 | `insn_mix` | Latency of dependent chains of int add, int multiply, fp add, fp multiply and fp divide, in ns per operation (v0.5.0) | Real pipelines have fixed, well-documented latency ratios. An emulator that does floating point in software doesn't: in QEMU an fp add costs ~13 int adds, against 2–5 on real cores |

### Serving evidence: `witnessd`

`witnessd` is a QNX resource manager. It registers `/dev/silicon-witness`, and any privileged reader gets a
report with a plain `cat`:

- **The first read after each open takes a fresh measurement.** The report is kept with that open file (its
  OCB) and freed on close, so a reader never sees a cached or someone else's report.
- **Measurements never overlap.** The dispatch loop is single-threaded, so QNX message passing queues
  concurrent readers. Two measurements at once would disturb each other's cache and timer numbers.
  `scripts/test-witnessd.sh` checks this from the server's own log; 3 concurrent readers, 0 overlaps.
- **Mode 0400.** A measurement briefly runs a real-time thread, so starting one is a privileged action.
- Partial reads work from each reader's own offset (tested with 37-byte reads). The file is not seekable:
  `lseek` returns `ESPIPE`, since the report's size isn't known until it has been measured.
- The measurement restores the server thread's own scheduling policy and priority afterwards, and a failed
  measurement (for example, out of memory) returns `EIO` rather than a partial report.

### Verdicts (`verify.py judge`)

| Verdict | Meaning |
|---|---|
| `VIRTUAL` | Hard evidence of a hypervisor: the CPUID bit or virtual network hardware |
| `NO_VM_EVIDENCE` | No hard evidence found. **This is not proof of real silicon.** |
| `INVALID` | Malformed or hostile report: wrong types, NaN or infinity, missing or duplicate cache sizes, non-positive latencies, unknown version. Profiles are validated the same way. |

The verifier never says "real". The timing checks are reported as advisory. The timer and jitter thresholds
stay unset until they are calibrated on real hardware; the instruction-mix limit is set from published and
independently measured core latencies, and stays advisory until a real ARM board confirms it (see Status).

### Enroll and check (`verify.py enroll` / `check`)

Enroll records a unit's own profile from several runs. Check compares a later report against it:

- identity fields (CPU brand, cycle-counter rate, CPU count) must match exactly;
- the whole cache curve must stay within ±20% of the enrolled one (geometric mean of the per-point ratios);
- no single point may be more than 1.75× off in either direction, which catches a different cache size;
- the clock drift must stay within 50 ppm.

Single cache points are noisy, up to ±40% between runs in a VM, so judging the whole curve is more reliable
than judging point by point.

## Quick start

```sh
source ~/qnx800/qnxsdp-env.sh       # QNX SDP 8.0 environment
make                                # build/silicon-witness-{x86_64,aarch64}

# on the target: one-shot ...
./silicon-witness-x86_64 > report.json
# ... or as a resource manager (as root)
./witnessd-x86_64 &
cat /dev/silicon-witness > report.json

# on a trusted host
python3 verify.py judge report.json                       # exit 1 = VIRTUAL
python3 verify.py enroll r1.json r2.json r3.json -o unit.profile.json
python3 verify.py check report.json unit.profile.json     # exit 1 = mismatch
```

`verify.py` needs Python 3.8+ and nothing else; its tests run with `python3 -m pytest tests`. With the QEMU
guest running, `scripts/test-witnessd.sh` tests `witnessd` end to end, and `scripts/demo.sh` gives a narrated
walkthrough (QEMU by default; set `WITNESS_HOST` for a board). For a full walkthrough from a fresh Linux machine, see
[CODELAB.md](CODELAB.md).

### Build and run requirements

| | |
|---|---|
| QNX version | QNX SDP 8.0 (QNX Everywhere, free non-commercial licence) |
| Toolchain | `qcc` (GCC 12.2.0): `-Vgcc_ntox86_64` and `-Vgcc_ntoaarch64le`, linked with `-lm -lsocket` |
| Targets | **QEMU x86_64**: the SDP 8.0 quick-start image under KVM (tested). **aarch64le**: runs on an emulated ARM machine (QEMU `virt`, Cortex-A57 model, no KVM; see below); Raspberry Pi runs pending |
| Host | Linux x86_64 for building, running QEMU, and running `verify.py` |

## Status (2026-12-05)

**Measured so far: QEMU only (x86_64 under KVM, aarch64 fully emulated).** No real-hardware baseline yet;
Raspberry Pi runs are next.

**aarch64 under emulation (`results/arm-qemu-tcg/`, `scripts/qemu-arm/run-arm-emulated.sh`).** QNX's own packages for
QEMU's ARM machine (`startup-qemu-virt`) wouldn't download with our free licence (HTTP 401), so `scripts/qemu-arm/` builds a minimal startup program for
QEMU's `virt` machine from the Raspberry Pi 5 BSP's startup library, then boots QNX 8.0 with the aarch64 build
in the image. The script reproduces from scratch in under two minutes. Measured:

- Both aarch64 programs run. Three `silicon-witness` runs exit 0 with valid reports (`cycles_per_sec`
  62.5 MHz, the emulated generic timer).
- `witnessd` registers `/dev/silicon-witness` with mode 0400 and serves a fresh, valid report per open, with
  the two measurements logged one after the other.
- **`judge` says `NO_VM_EVIDENCE` for all five reports.** On ARM, judge only has network evidence, and this
  machine has no network card at all. See Limits. v0.5.0 adds an advisory check for this case (next).
- The timing numbers describe QEMU translating ARM code on an x86 host, not ARM silicon. They aren't used for
  calibration. For the record, `check` rejected both served reports against a profile from the three runs
  (whole curve 0.75× and 1.30×; one 4 MB point 8.8×) on a host at load average ~2.9: emulated cache timing is
  not stable enough to enroll.

On the QNX 8.0 quick-start image under KVM (AMD Ryzen 7 8845HS host):

- `judge` returns `VIRTUAL` with three pieces of hard evidence: the CPUID bit (`KVMKVMKVM`), the QEMU MAC
  prefix and the `vtnet0` interface.
- Enroll/check on four repeat runs, each checked against a profile built from the other three: all four match,
  with curve ratios of 0.87–1.11×. Note that 0.87 is close to the 0.80 limit.
- Synthetic substitutes are rejected: another CPU with slower memory (curve 1.73×), and a copied identity with
  a smaller cache (curve 1.46×, plus three point failures).
- Under heavy host load (load average ~16) the L3 and DRAM points inflated by about 2×, while the L1 points
  came out about 30% *faster* than on a quiet host (0.84–0.86 ns against 1.23 ns). See Limits.
- **Quiet-host enrollment (v0.3.0, `results/vm-quiet/`):** the host was 3–4% busy before and after every run.
  Three runs enrolled, and a fourth matched (curve 0.97×). Between quiet runs, most cache sizes varied by
  ±0–6%; the 16 MB point is the noisiest at ±14%.
- **Load changes the result:** all five v0.3.0 runs taken under heavy load were rejected against the quiet
  profile, each with 1–3 cache sizes outside the per-point limit (curve 1.07–1.23×).
- **Core clock, v0.4.0 was wrong:** it took one 25 µs clock sample just before each cache point. On an idle
  host the core had slowed down between points, so the sample read 545–2153 MHz on a 4.8 GHz core, and L1
  came out at an impossible 1.78 cycles (`results/vm-quiet-v4/`). Its loaded runs (`results/vm-loaded-v4/`,
  L1 4.0–5.3 cycles) are probably affected the same way.
- **Core clock, v0.4.1 (`results/vm-v41-busyhost/`, host load average ~11):** the clock is now sampled after a
  2 ms warm-up, before and after each point. Across three runs L1 was 3.94–4.03 cycles, which matches this
  core's L1 load-to-use latency of about 4 cycles. The clock read 4.5–4.8 GHz with a before/after spread under
  8% at every point.

**Instruction mix, v0.5.0 (`results/vm-v50/`, `results/arm-qemu-tcg-v50/`, host load average ~3.3):**

| | fp add ÷ int add | fp mul ÷ int add | fp div ÷ fp add |
|---|---|---|---|
| Zen 4 under KVM (instructions run natively), 3 runs | 2.8 | 2.8 | 4.3 |
| aarch64 fully emulated by QEMU, 5 reports | 13.4–13.8 | 13.4–13.6 | 1.4–1.5 |
| Real ARMv8 and x86 cores (Arm's guides; independent tables for Intel, AMD, Apple) | 2–5 | 2–5 | varies; see below |

The Zen 4 numbers match AMD's published latencies (int add 1 cycle; fp add, fp mul and int mul 3; fp divide
13) and varied by under 2% between runs. `judge` now reports an advisory "emulation signature" when fp add
or multiply costs more than 8 int adds. It fires on all five emulated reports and on none of the KVM ones. It
stays advisory, and the verdict unchanged, until a Pi run confirms the real-ARM side. The divide ratio is
recorded but not judged: QEMU's is low, but so can a real core's be (the Cortex-A57 lists fp add at 5 cycles
and fp divide at 7–32).

Raw reports: in `results/vm/`, runs 1–3 are v0.1.0, runs 4–7 v0.2.0 (single cache measurement) and runs
8–12 v0.3.0 under heavy host load. `results/vm-quiet/quiet-1..4` are v0.3.0 on a quiet host, with the host load
logged in `host-load.txt`. `results/vm-loaded-v4/` and `results/vm-quiet-v4/` are v0.4.0 (flawed clock
sample, kept as evidence), and `results/vm-v41-busyhost/` is v0.4.1.

## Limits: read these before relying on it

- **It is an inspection tool, not remote attestation against a hostile device.** A device that controls its
  own output could replay a report recorded on a genuine unit. Without cryptography, a challenge number does
  not prevent that, because a hostile device can copy it into the old report. silicon-witness is evidence for
  someone who runs the binary themselves: incoming parts inspection, field service, test rigs. For remote use,
  pair it with signed attestation, where a key proves *who* and this tool shows *what silicon*.
- **`NO_VM_EVIDENCE` is not proof of real hardware.** A hypervisor can hide the CPUID bit and pass through a
  real network card. The timing checks raise the cost of hiding, but they are not calibrated yet.
- **On ARM, a full emulator with no network card gets `NO_VM_EVIDENCE`.** Measured: QNX on QEMU's emulated
  `virt` machine produced no hard evidence (no CPUID on ARM, no NIC to flag). The `insn_mix` check flags it,
  but only as advisory until the Pi confirms the real-ARM ratios. It targets emulators that do floating point
  in software, like QEMU's. A translator that maps fp instructions onto the host's own fp unit would keep real
  ratios, and an ARM hypervisor on an ARM host runs instructions natively, so neither is caught by it.
- **Enroll/check catches a *different part*, not a different copy of the same model.** Two genuine units of
  the same board have the same cache curve. It detects substitution, not cloning.
- **Load moves the cache curve, in both directions.** Sustained memory contention made the L3/DRAM points
  about 2× slower, and in the same runs the L1 points came out about 30% faster, because the busy host ran its
  cores at a higher clock while `ClockCycles()` ticks at a fixed rate. The fastest-of-8 rule removes short
  interruptions only. Each point also records the core clock and the latency in core cycles (reliable from
  v0.4.1; see Status), plus `clock_spread`, which flags a clock that changed during the point. The 30% L1
  difference is explained by clock speed only by inference: v0.3.0 didn't measure the clock. `check` still
  compares ns. **Enroll and check under the same conditions,** ideally a quiet system. A slower substitute
  measured on a boosted core could move toward a genuine unit's curve, so the tolerances must come from
  real-hardware data.
- **The identity fields are self-reported.** An emulator can fake the CPU brand and cycle rate. They are a
  cheap first filter; the cache curve is the part grounded in physics.
- **All tolerances are provisional.** They were set from VM runs, which are noisier than bare metal should be.
- **On QNX 8.0, `ClockPeriod()` cannot change the tick** (it returns `ENOTSUP`, even for root), so the timer
  check works at the default 1 ms tick.

## Where the QNX-specific code is

All in [`src/witness.c`](src/witness.c):

| QNX interface | Used for |
|---|---|
| `ClockCycles()` (`<sys/neutrino.h>`) | Cycle-accurate timing for the instruction-jitter and cache checks |
| System page: `SYSPAGE_ENTRY(qtime)->cycles_per_sec`, `_syspage_ptr->num_cpu` (`<sys/syspage.h>`) | Converting cycles to time; the kernel's own CPU count |
| `ClockPeriod()` | Reading the kernel tick, so timer lateness is judged relative to it |
| `SCHED_FIFO` real-time thread + `clock_nanosleep(TIMER_ABSTIME)` | Measuring wake-up lateness the way a real-time control loop sees it |
| `getifaddrs()` / `AF_LINK` from QNX's socket library (`-lsocket`) | Finding virtual network hardware |

And in [`src/witnessd.c`](src/witnessd.c), the resource manager:

| QNX interface | Used for |
|---|---|
| `resmgr_attach()`, `iofunc_attr_init(S_IFNAM \| 0400)` | Registering `/dev/silicon-witness`, root-only |
| Extended OCB (`IOFUNC_OCB_T`, `iofunc_funcs_t.ocb_calloc/ocb_free`) | One fresh report per open, freed on close |
| `io_read` handler with `iofunc_read_verify`, `SETIOV`, `_IO_SET_READ_NBYTES` | Serving the report from each reader's own offset |
| `dispatch_create` / `dispatch_block` / `dispatch_handler` (single-threaded) | Queueing concurrent readers through message passing so measurements never overlap |

`make` builds both programs for x86_64 and aarch64le with `qcc`; all four build without warnings under
`-Wall -Wextra`. QNX 8's libc has no `open_memstream`, so the shared core (`witness_report_mem`) writes into its
own growing buffer for `witnessd`.

## Licence

Apache-2.0. See [LICENSE](LICENSE). `scripts/qemu-arm/board/virt/main.c` is adapted from the Raspberry Pi 5
BSP's startup code, Copyright BlackBerry Limited, also Apache-2.0; it links against that BSP's startup
library, which is not included here.
