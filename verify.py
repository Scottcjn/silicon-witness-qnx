#!/usr/bin/env python3
"""silicon-witness verifier: judge evidence reports on a trusted host.

The device only measures. This script, run somewhere the device does not
control, decides what the measurements mean.

  verify.py judge   REPORT.json              VM or not, with reasons
  verify.py enroll  REPORT.json [REPORT...] -o PROFILE.json
  verify.py check   REPORT.json PROFILE.json  same part as enrolled?

Verdicts are deliberately conservative:
  VIRTUAL          hard evidence of a hypervisor (CPUID bit, virtual NIC)
  NO_VM_EVIDENCE   no hard evidence found; this is NOT proof of real silicon
  INVALID          report is malformed or from an unknown tool version

Timing checks are reported as advisory only. Their thresholds are not set
until real-hardware baselines exist; see THRESHOLDS below.

Enroll/check compares a device to its own earlier profile. It catches a
different part (wrong CPU, wrong cache sizes, wrong clock) standing in for
the enrolled one. It cannot tell two genuine units of the same model apart.

SPDX-License-Identifier: Apache-2.0
"""
import argparse
import json
import math
import statistics
import sys

# 0.3.0: cache tone = fastest of repeats. 0.4.0: plus the core clock and
# core cycles at each cache point (recorded as evidence; check uses ns).
# 0.4.1: the clock is sampled after a warm-up, before and after each point,
# with clock_spread = |after - before| / mean. (0.4.0's single short sample
# read far too low on an idle host; its cycles are not trustworthy.)
# 0.5.0: plus insn_mix, the latency of five instruction kinds in ns per op.
SUPPORTED_VERSIONS = {"0.2.0", "0.3.0", "0.4.0", "0.4.1", "0.5.0"}
MIX_KINDS = ("add", "mul", "fadd", "fmul", "fdiv")
CACHE_SIZES_KB = (4, 16, 32, 64, 256, 512, 1024, 4096, 16384, 65536)

# Advisory timing thresholds. None = not yet calibrated on real hardware.
# Fill these from Pi 4/5 and bare-metal x86 runs, never from VM runs alone.
THRESHOLDS = {
    "timer_successive_diff_us_max": None,  # VM measured ~7-10 us
    "insn_spikes_max": None,               # VM measured 10-15 per 20000
    # Instruction-mix ratio (0.5.0+). Pipeline latencies are fixed by the
    # core design: on ARMv8 and current x86 cores an fp add or multiply costs
    # 2-5 integer adds (1-cycle int add, 2-5-cycle scalar double fp add/mul,
    # per Arm's optimization guides and independent measurement tables for
    # Intel, AMD and Apple). QEMU's software floating point measured
    # 13.4-13.8x (results/arm-qemu-tcg-v50); a real Zen 4 measured 2.8x
    # (results/vm-v50; KVM runs instructions natively). Set before any
    # real-ARM run, hence advisory until the Pi data confirms it.
    # fdiv is reported but not judged: QEMU measured fdiv/fadd 1.4-1.5x, but
    # some real cores list a best-case divide close to an add (Cortex-A57:
    # fp add 5, fp divide 7-32 cycles), so a low ratio is not evidence.
    "mix_fp_over_add_max": 8.0,
}

# Enroll/check tolerances. Provisional; tune from repeat runs of one unit.
# Cache tone is judged two ways. Single points are noisy (a VM showed up to
# +/-40% run to run on one point), so the main test is the geometric mean of
# all point ratios, where random noise averages out and a uniformly slower or
# faster part does not. The loose per-point bound catches a shape change,
# such as a smaller L2 making one size jump several-fold.
CACHE_GEOMEAN_TOL = 0.20  # whole curve within +/-20% of enrolled
CACHE_POINT_MAX = 1.75    # no single point more than 1.75x off, either way
DRIFT_PPM_TOL = 50.0     # cycle counter vs monotonic clock, absolute ppm


# ---- validation: anything malformed is INVALID, never judged ------------
# A report comes from the device under test, so it is hostile input. Every
# field the verdict depends on is type- and range-checked; NaN and infinity
# are refused (any comparison with NaN is false, so it would slip through).

def _ver(v):
    return tuple(int(x) for x in v.split("."))


def _refuse_constant(name):
    raise ValueError(f"non-finite number {name} in JSON")


def read_json(path):
    with open(path) as f:
        return json.load(f, parse_constant=_refuse_constant)


def _num(x, where, *, integer=False, positive=False, minimum=None):
    if isinstance(x, bool) or not isinstance(x, int if integer else (int, float)):
        raise ValueError(f"{where}: expected {'an integer' if integer else 'a number'}, got {x!r}")
    if not math.isfinite(x):
        raise ValueError(f"{where}: not finite")
    if positive and x <= 0:
        raise ValueError(f"{where}: must be > 0, got {x!r}")
    if minimum is not None and x < minimum:
        raise ValueError(f"{where}: must be >= {minimum}, got {x!r}")
    return x


def _obj(d, key, typ, where):
    if not isinstance(d, dict) or key not in d:
        raise ValueError(f"{where}: missing {key!r}")
    v = d[key]
    if typ is not None and not isinstance(v, typ):
        raise ValueError(f"{where}.{key}: expected {typ.__name__}")
    return v


def validate_report(r, where="report"):
    if not isinstance(r, dict) or r.get("tool") != "silicon-witness":
        raise ValueError(f"{where}: not a silicon-witness report")
    if r.get("version") not in SUPPORTED_VERSIONS:
        raise ValueError(f"{where}: unsupported version {r.get('version')!r}")
    _num(_obj(r, "cycles_per_sec", None, where), f"{where}.cycles_per_sec", integer=True, positive=True)
    _num(_obj(r, "cpus", None, where), f"{where}.cpus", integer=True, positive=True)
    _obj(r, "cpu_brand", str, where)
    hv = _obj(r, "hypervisor", dict, where)
    bit = _num(_obj(hv, "cpuid_bit", None, where), f"{where}.hypervisor.cpuid_bit", integer=True)
    if bit not in (-1, 0, 1):
        raise ValueError(f"{where}.hypervisor.cpuid_bit: must be -1, 0 or 1")
    _obj(hv, "vendor", str, where)
    nics = _obj(r, "vm_nics", list, where)
    if not all(isinstance(n, str) for n in nics):
        raise ValueError(f"{where}.vm_nics: entries must be strings")
    tj = _obj(r, "timer_jitter", dict, where)
    _num(_obj(tj, "successive_diff_us", None, where), f"{where}.timer_jitter.successive_diff_us", minimum=0)
    ij = _obj(r, "insn_jitter", dict, where)
    _num(_obj(ij, "spikes_over_10x_median", None, where), f"{where}.insn_jitter.spikes", integer=True, minimum=0)
    cd = _obj(r, "clock_drift", dict, where)
    _num(_obj(cd, "mean_ppm", None, where), f"{where}.clock_drift.mean_ppm")
    pts = _obj(_obj(r, "cache_tone", dict, where), "points", list, where)
    extra = ("core_mhz", "cycles") if _ver(r["version"]) >= (0, 4, 0) else ()
    seen = []
    for i, p in enumerate(pts):
        w = f"{where}.cache_tone.points[{i}]"
        if not isinstance(p, dict):
            raise ValueError(f"{w}: expected an object")
        seen.append(_num(_obj(p, "kb", None, w), f"{w}.kb", integer=True, positive=True))
        _num(_obj(p, "ns", None, w), f"{w}.ns", positive=True)
        for k in extra:
            _num(_obj(p, k, None, w), f"{w}.{k}", positive=True)
        if _ver(r["version"]) >= (0, 4, 1):
            _num(_obj(p, "clock_spread", None, w), f"{w}.clock_spread", minimum=0)
    if _ver(r["version"]) >= (0, 5, 0):
        mix = _obj(r, "insn_mix", dict, where)
        for k in MIX_KINDS:
            _num(_obj(mix, k, None, f"{where}.insn_mix"), f"{where}.insn_mix.{k}", positive=True)
    if sorted(seen) != list(CACHE_SIZES_KB):
        raise ValueError(f"{where}.cache_tone: sizes must be exactly {CACHE_SIZES_KB} once each, got {seen}")
    return r


def validate_profile(prof, where="profile"):
    if not isinstance(prof, dict) or prof.get("tool") != "silicon-witness-profile":
        raise ValueError(f"{where}: not a silicon-witness profile")
    if prof.get("version") not in SUPPORTED_VERSIONS:
        raise ValueError(f"{where}: unsupported version {prof.get('version')!r}")
    ident = _obj(prof, "identity", dict, where)
    _num(_obj(ident, "cycles_per_sec", None, where), f"{where}.identity.cycles_per_sec", integer=True, positive=True)
    _num(_obj(ident, "cpus", None, where), f"{where}.identity.cpus", integer=True, positive=True)
    _obj(ident, "cpu_brand", str, where)
    if set(ident) != {"cycles_per_sec", "cpus", "cpu_brand"}:
        raise ValueError(f"{where}.identity: unexpected fields")
    tone_ns = _obj(prof, "cache_tone_ns", dict, where)
    if sorted(tone_ns) != sorted(str(k) for k in CACHE_SIZES_KB):
        raise ValueError(f"{where}.cache_tone_ns: sizes must be exactly {CACHE_SIZES_KB}")
    for k, v in tone_ns.items():
        _num(v, f"{where}.cache_tone_ns[{k}]", positive=True)
    _num(_obj(prof, "drift_mean_ppm", None, where), f"{where}.drift_mean_ppm")
    return prof


def load(path):
    return validate_report(read_json(path), str(path))


def load_profile(path):
    return validate_profile(read_json(path), str(path))


def judge(r):
    hard, advisory = [], []
    hv = r["hypervisor"]
    if hv["cpuid_bit"] == 1:
        hard.append(f"cpuid hypervisor bit set (vendor {hv['vendor']!r})")
    for nic in r["vm_nics"]:
        hard.append(f"virtual network hardware: {nic}")

    tj, ij = r["timer_jitter"], r["insn_jitter"]
    lim = THRESHOLDS["timer_successive_diff_us_max"]
    if lim is not None and tj["successive_diff_us"] > lim:
        advisory.append(f"timer wobble {tj['successive_diff_us']:.1f} us > {lim}")
    lim = THRESHOLDS["insn_spikes_max"]
    if lim is not None and ij["spikes_over_10x_median"] > lim:
        advisory.append(f"insn spikes {ij['spikes_over_10x_median']} > {lim}")

    # Only from 0.5.0, where validate_report() has checked every field: an
    # older report could carry an unvalidated insn_mix (e.g. add == 0).
    mix = r["insn_mix"] if _ver(r["version"]) >= (0, 5, 0) else None
    if mix is not None:
        # Advisory until confirmed on real ARM hardware; see THRESHOLDS.
        fp = max(mix["fadd"], mix["fmul"]) / mix["add"]
        if fp > THRESHOLDS["mix_fp_over_add_max"]:
            advisory.append(f"emulation signature: fp add/mul cost {fp:.1f}x an integer add "
                            f"(real cores 2-5x, limit {THRESHOLDS['mix_fp_over_add_max']})")

    uncalibrated = [k for k, v in THRESHOLDS.items() if v is None]
    notes = []
    if hv["cpuid_bit"] == -1:
        notes.append("CPUID not available on this architecture; NIC check only")
    if uncalibrated:
        notes.append("timing thresholds not calibrated: " + ", ".join(uncalibrated))
    return {
        "verdict": "VIRTUAL" if hard else "NO_VM_EVIDENCE",
        "hard_evidence": hard,
        "advisory": advisory,
        "notes": notes,
    }


def tone(r):
    return {p["kb"]: p["ns"] for p in r["cache_tone"]["points"]}


def enroll(reports):
    first = reports[0]
    ident = {k: first[k] for k in ("cycles_per_sec", "cpus", "cpu_brand")}
    for r in reports[1:]:
        for k, v in ident.items():
            if r[k] != v:
                raise ValueError(f"enroll reports disagree on {k}: {v!r} vs {r[k]!r}")
    versions = {r["version"] for r in reports}
    if len(versions) != 1:
        raise ValueError(f"enroll reports come from different versions: {sorted(versions)}")
    tones = [tone(r) for r in reports]
    prof = {
        "tool": "silicon-witness-profile",
        "version": first["version"],
        "identity": ident,
        "cache_tone_ns": {str(kb): statistics.median(t[kb] for t in tones) for kb in tones[0]},
        "drift_mean_ppm": statistics.median(r["clock_drift"]["mean_ppm"] for r in reports),
        "enrolled_from": len(reports),
        "enrolled_judgement": judge(first)["verdict"],
    }
    if _ver(first["version"]) >= (0, 4, 0):
        # Evidence only for now: check() still compares ns. See the README.
        cyc = [{p["kb"]: p["cycles"] for p in r["cache_tone"]["points"]} for r in reports]
        prof["cache_tone_cycles"] = {str(kb): statistics.median(c[kb] for c in cyc) for kb in cyc[0]}
    return prof


def check(r, prof):
    validate_report(r)
    validate_profile(prof)
    if r["version"] != prof.get("version"):
        raise ValueError(f"report is {r['version']}, profile is {prof.get('version')}: "
                         "measurement methods differ, re-enroll with the same version")
    mismatches = []
    for k, v in prof["identity"].items():
        if r[k] != v:
            mismatches.append(f"{k}: enrolled {v!r}, now {r[k]!r}")
    now = tone(r)
    logs = []
    for kb_s, ref in prof["cache_tone_ns"].items():
        kb = int(kb_s)
        if kb not in now or now[kb] <= 0 or ref <= 0:
            mismatches.append(f"cache_tone {kb} KB missing or not positive")
            continue
        ratio = now[kb] / ref
        logs.append(math.log(ratio))
        if max(ratio, 1 / ratio) > CACHE_POINT_MAX:
            mismatches.append(f"cache_tone {kb} KB: {now[kb]:.2f} ns vs enrolled {ref:.2f} ns ({ratio:.2f}x)")
    geomean = math.exp(sum(logs) / len(logs)) if logs else math.nan
    if not abs(geomean - 1.0) <= CACHE_GEOMEAN_TOL:  # also true for nan
        mismatches.append(f"cache_tone curve: {geomean:.2f}x enrolled overall")
    d = r["clock_drift"]["mean_ppm"]
    if abs(d - prof["drift_mean_ppm"]) > DRIFT_PPM_TOL:
        mismatches.append(f"clock drift {d:.1f} ppm vs enrolled {prof['drift_mean_ppm']:.1f} ppm")
    return {
        "match": not mismatches,
        "mismatches": mismatches,
        "cache_geomean_ratio": round(geomean, 3) if logs else None,
        "judge": judge(r),
    }


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    j = sub.add_parser("judge")
    j.add_argument("report")
    e = sub.add_parser("enroll")
    e.add_argument("reports", nargs="+")
    e.add_argument("-o", "--out", required=True)
    c = sub.add_parser("check")
    c.add_argument("report")
    c.add_argument("profile")
    a = ap.parse_args(argv)
    try:
        if a.cmd == "judge":
            out = judge(load(a.report))
            rc = 1 if out["verdict"] == "VIRTUAL" else 0
        elif a.cmd == "enroll":
            out = enroll([load(p) for p in a.reports])
            with open(a.out, "w") as f:
                json.dump(out, f, indent=2)
            rc = 0
        else:
            out = check(load(a.report), load_profile(a.profile))
            rc = 0 if out["match"] else 1
    except (ValueError, KeyError, json.JSONDecodeError, OSError) as ex:
        out, rc = {"verdict": "INVALID", "error": str(ex)}, 3
    print(json.dumps(out, indent=2, allow_nan=False))
    return rc


if __name__ == "__main__":
    sys.exit(main())
