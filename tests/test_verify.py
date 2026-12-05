"""Tests for verify.py, using real QNX 8.0 QEMU reports from results/vm-quiet/."""
import copy
import json
import pathlib
import sys

import pytest

ROOT = pathlib.Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT))
import verify  # noqa: E402

QUIET = ROOT / "results" / "vm-quiet"


def report(i):
    return verify.load(QUIET / f"quiet-{i}.json")


@pytest.fixture
def profile():
    return verify.enroll([report(1), report(2), report(3)])


def scaled(r, factor, sizes=None):
    r = copy.deepcopy(r)
    for p in r["cache_tone"]["points"]:
        if sizes is None or p["kb"] in sizes:
            p["ns"] *= factor
    return r


def bare_metal(r):
    """The same report with every hard VM indicator removed."""
    r = copy.deepcopy(r)
    r["hypervisor"] = {"cpuid_bit": 0, "vendor": ""}
    r["vm_nics"] = []
    return r


# ---- judge ---------------------------------------------------------------

def test_judge_vm_report_is_virtual_with_three_hard_indicators():
    j = verify.judge(report(4))
    assert j["verdict"] == "VIRTUAL"
    assert len(j["hard_evidence"]) == 3


def test_judge_without_indicators_never_says_real():
    j = verify.judge(bare_metal(report(4)))
    assert j["verdict"] == "NO_VM_EVIDENCE"
    assert j["hard_evidence"] == []


def test_judge_nic_alone_is_enough():
    r = bare_metal(report(4))
    r["vm_nics"] = ["ifname:vtnet0"]
    assert verify.judge(r)["verdict"] == "VIRTUAL"


def test_judge_notes_missing_cpuid_on_arm():
    r = bare_metal(report(4))
    r["hypervisor"]["cpuid_bit"] = -1
    assert any("CPUID not available" in n for n in verify.judge(r)["notes"])


def test_judge_reports_uncalibrated_thresholds():
    notes = verify.judge(report(4))["notes"]
    assert any("not calibrated" in n for n in notes)


# ---- load / INVALID --------------------------------------------------------

def test_load_rejects_other_tools(tmp_path):
    f = tmp_path / "x.json"
    f.write_text(json.dumps({"tool": "something-else", "version": "0.3.0"}))
    with pytest.raises(ValueError):
        verify.load(f)


def test_load_rejects_unknown_version(tmp_path):
    r = json.loads((QUIET / "quiet-1.json").read_text())
    r["version"] = "9.9.9"
    f = tmp_path / "x.json"
    f.write_text(json.dumps(r))
    with pytest.raises(ValueError):
        verify.load(f)


def test_main_returns_3_for_invalid(tmp_path, capsys):
    f = tmp_path / "x.json"
    f.write_text("{}")
    assert verify.main(["judge", str(f)]) == 3
    assert json.loads(capsys.readouterr().out)["verdict"] == "INVALID"


def test_main_exit_codes_for_judge():
    assert verify.main(["judge", str(QUIET / "quiet-4.json")]) == 1


# ---- enroll ----------------------------------------------------------------

def test_enroll_uses_median_per_point(profile):
    values = sorted(
        {p["kb"]: p["ns"] for p in report(i)["cache_tone"]["points"]}[4096] for i in (1, 2, 3)
    )
    assert profile["cache_tone_ns"]["4096"] == values[1]


def test_enroll_refuses_mixed_identity():
    other = copy.deepcopy(report(2))
    other["cpu_brand"] = "Some Other CPU"
    with pytest.raises(ValueError):
        verify.enroll([report(1), other])


# ---- check -----------------------------------------------------------------

def test_check_genuine_unit_matches(profile):
    c = verify.check(report(4), profile)
    assert c["match"], c["mismatches"]
    assert 0.9 < c["cache_geomean_ratio"] < 1.1


def test_check_rejects_smaller_cache(profile):
    c = verify.check(scaled(report(4), 2.5, {256, 512, 1024}), profile)
    assert not c["match"]
    assert any("256 KB" in m for m in c["mismatches"])


def test_check_rejects_uniformly_slower_part_by_curve(profile):
    # 1.3x everywhere: every single point is inside the 1.75x bound,
    # so only the whole-curve test can catch it.
    c = verify.check(scaled(report(4), 1.3), profile)
    assert not c["match"]
    assert all("curve" in m for m in c["mismatches"])


def test_check_rejects_faster_part(profile):
    assert not verify.check(scaled(report(4), 0.5), profile)["match"]


def test_check_rejects_identity_change(profile):
    r = copy.deepcopy(report(4))
    r["cycles_per_sec"] += 1
    c = verify.check(r, profile)
    assert any("cycles_per_sec" in m for m in c["mismatches"])


def test_check_rejects_clock_drift_change(profile):
    r = copy.deepcopy(report(4))
    r["clock_drift"]["mean_ppm"] += 500
    assert any("clock drift" in m for m in verify.check(r, profile)["mismatches"])


def test_check_refuses_version_mismatch(profile):
    p = dict(profile, version="0.2.0")
    with pytest.raises(ValueError):
        verify.check(report(4), p)


def test_check_with_no_cache_points_is_invalid(profile):
    r = copy.deepcopy(report(4))
    r["cache_tone"]["points"] = []
    with pytest.raises(ValueError):
        verify.check(r, profile)


def test_check_with_zero_latency_point_is_invalid(profile):
    r = copy.deepcopy(report(4))
    r["cache_tone"]["points"][0]["ns"] = 0
    with pytest.raises(ValueError):
        verify.check(r, profile)


def test_output_is_strict_json(tmp_path, capsys, profile):
    r = json.loads((QUIET / "quiet-4.json").read_text())
    r["cache_tone"]["points"] = []
    f, pf = tmp_path / "r.json", tmp_path / "p.json"
    f.write_text(json.dumps(r))
    pf.write_text(json.dumps(profile))
    assert verify.main(["check", str(f), str(pf)]) == 3
    json.loads(capsys.readouterr().out, parse_constant=lambda c: pytest.fail(f"non-JSON constant {c}"))


# ---- hostile reports are INVALID, never judged ------------------------------

def write(tmp_path, obj, raw=None):
    f = tmp_path / "x.json"
    f.write_text(raw if raw is not None else json.dumps(obj))
    return f


def test_nan_anywhere_is_invalid(tmp_path, profile):
    # NaN compares false with everything, so it used to slip past the drift check.
    r = copy.deepcopy(report(4))
    r["clock_drift"]["mean_ppm"] = float("nan")
    f = write(tmp_path, None, raw=json.dumps(r))  # json.dumps writes a bare NaN
    with pytest.raises(ValueError, match="non-finite"):
        verify.load(f)


def test_infinity_is_invalid(tmp_path):
    raw = (QUIET / "quiet-4.json").read_text().replace('"mean_ppm":', '"mean_ppm":Infinity,"x":', 1)
    with pytest.raises(ValueError):
        verify.load(write(tmp_path, None, raw=raw))


@pytest.mark.parametrize("mutate", [
    lambda r: r.pop("vm_nics"),
    lambda r: r["hypervisor"].__setitem__("cpuid_bit", False),
    lambda r: r["hypervisor"].__setitem__("cpuid_bit", 0.5),
    lambda r: r["hypervisor"].__setitem__("cpuid_bit", 2),
    lambda r: r.__setitem__("vm_nics", [1]),
    lambda r: r["insn_jitter"].__setitem__("spikes_over_10x_median", True),
    lambda r: r["cache_tone"]["points"].append({"kb": 128, "ns": 3.0}),
    lambda r: r["cache_tone"]["points"].append(dict(r["cache_tone"]["points"][0])),
    lambda r: r["cache_tone"]["points"][0].__setitem__("ns", "x"),
    lambda r: r["cache_tone"]["points"][0].__setitem__("ns", -1.0),
    lambda r: r.__setitem__("cpus", 0),
    lambda r: r.__setitem__("cpu_brand", None),
], ids=["no-vm_nics", "cpuid-bool", "cpuid-float", "cpuid-2", "nic-not-str", "spikes-bool",
        "extra-size", "duplicate-size", "ns-string", "ns-negative", "zero-cpus", "brand-null"])
def test_malformed_reports_are_invalid(mutate):
    r = copy.deepcopy(report(4))
    mutate(r)
    with pytest.raises(ValueError):
        verify.validate_report(r)


def test_malformed_report_gives_exit_3_not_traceback(tmp_path, capsys):
    r = copy.deepcopy(report(4))
    r["cache_tone"]["points"][0]["ns"] = "x"
    assert verify.main(["judge", str(write(tmp_path, r))]) == 3
    assert json.loads(capsys.readouterr().out)["verdict"] == "INVALID"


@pytest.mark.parametrize("mutate", [
    lambda p: p["cache_tone_ns"].pop("4"),
    lambda p: p["cache_tone_ns"].__setitem__("4", 0),
    lambda p: p.__setitem__("drift_mean_ppm", "0"),
    lambda p: p["identity"].pop("cpu_brand"),
    lambda p: p.__setitem__("tool", "silicon-witness"),
], ids=["size-missing", "size-zero", "drift-string", "no-brand", "wrong-tool"])
def test_tampered_profiles_are_invalid(profile, mutate):
    p = copy.deepcopy(profile)
    mutate(p)
    with pytest.raises(ValueError):
        verify.check(report(4), p)


# ---- v0.4.0: core clock and cycles per cache point --------------------------

LOADED_V4 = ROOT / "results" / "vm-loaded-v4"


def test_v4_reports_validate_and_carry_cycles():
    r = verify.load(LOADED_V4 / "run-1.json")
    assert r["version"] == "0.4.0"
    assert all(p["cycles"] > 0 and p["core_mhz"] > 0 for p in r["cache_tone"]["points"])


def test_v4_report_without_cycles_is_invalid():
    r = verify.load(LOADED_V4 / "run-1.json")
    del r["cache_tone"]["points"][0]["cycles"]
    with pytest.raises(ValueError):
        verify.validate_report(r)


def test_v4_profile_records_cycles_as_evidence():
    prof = verify.enroll([verify.load(LOADED_V4 / f"run-{i}.json") for i in (1, 2, 3)])
    assert set(prof["cache_tone_cycles"]) == set(prof["cache_tone_ns"])


def test_enroll_refuses_mixed_versions():
    with pytest.raises(ValueError):
        verify.enroll([report(1), verify.load(LOADED_V4 / "run-1.json")])


# ---- v0.4.1: warmed-up clock, sampled before and after each point -----------

V41 = ROOT / "results" / "vm-v41-busyhost"


def test_v41_reports_validate_and_l1_is_about_four_cycles():
    for i in (1, 2, 3):
        r = verify.load(V41 / f"run-{i}.json")
        assert r["version"] == "0.4.1"
        l1 = next(p for p in r["cache_tone"]["points"] if p["kb"] == 4)
        # This core's L1 load-to-use latency is ~4 cycles. 0.4.0 read 1.78 on an
        # idle host because its clock sample was taken before the core sped up.
        assert 3.5 < l1["cycles"] < 4.5
        assert l1["clock_spread"] < 0.1


def test_v41_report_without_clock_spread_is_invalid():
    r = verify.load(V41 / "run-1.json")
    del r["cache_tone"]["points"][0]["clock_spread"]
    with pytest.raises(ValueError):
        verify.validate_report(r)


def test_v41_negative_clock_spread_is_invalid():
    r = verify.load(V41 / "run-1.json")
    r["cache_tone"]["points"][0]["clock_spread"] = -0.1
    with pytest.raises(ValueError):
        verify.validate_report(r)


V50_KVM = ROOT / "results" / "vm-v50"            # x86_64 under KVM: instructions run on real Zen 4
V50_EMU = ROOT / "results" / "arm-qemu-tcg-v50"  # aarch64 fully emulated by QEMU (TCG)


def emulation_advisories(out):
    return [a for a in out["advisory"] if a.startswith("emulation signature")]


@pytest.mark.parametrize("i", [1, 2, 3])
def test_v50_real_silicon_has_no_emulation_signature(i):
    r = verify.load(V50_KVM / f"run-{i}.json")
    m = r["insn_mix"]
    assert 2.0 < m["fadd"] / m["add"] < 6.0    # Zen 4: fp add ~3 cycles, int add 1
    assert emulation_advisories(verify.judge(r)) == []


@pytest.mark.parametrize("name", ["run-1", "run-2", "run-3", "served-1", "served-2"])
def test_v50_emulated_arm_shows_the_emulation_signature(name):
    out = verify.judge(verify.load(V50_EMU / f"{name}.json"))
    assert len(emulation_advisories(out)) == 1
    # Advisory only: no hard evidence, so the verdict does not change (yet).
    assert out["verdict"] == "NO_VM_EVIDENCE"


@pytest.mark.parametrize("mutate", [
    lambda r: r.pop("insn_mix"),
    lambda r: r["insn_mix"].pop("fdiv"),
    lambda r: r["insn_mix"].__setitem__("add", 0),
    lambda r: r["insn_mix"].__setitem__("fadd", -1.0),
    lambda r: r["insn_mix"].__setitem__("fmul", "fast"),
])
def test_v50_malformed_insn_mix_is_invalid(mutate):
    r = json.loads((V50_KVM / "run-1.json").read_text())
    mutate(r)
    with pytest.raises(ValueError):
        verify.validate_report(r)


def test_pre_v50_report_with_stray_insn_mix_is_ignored_not_a_crash():
    # Older versions don't validate insn_mix, so judge must not read it.
    r = verify.load(V41 / "run-1.json")
    r["insn_mix"] = {"add": 0, "fadd": 1, "fmul": 1}
    assert emulation_advisories(verify.judge(r)) == []


def mix_report(fadd, fmul, add=1.0):
    r = verify.load(V50_KVM / "run-1.json")
    r["insn_mix"].update(add=add, fadd=fadd, fmul=fmul)
    return verify.validate_report(r)


def test_insn_mix_limit_is_strictly_greater_than():
    lim = verify.THRESHOLDS["mix_fp_over_add_max"]
    assert emulation_advisories(verify.judge(mix_report(lim, lim))) == []
    assert len(emulation_advisories(verify.judge(mix_report(lim * 1.01, 1.0)))) == 1


def test_insn_mix_fmul_alone_triggers():
    assert len(emulation_advisories(verify.judge(mix_report(3.0, 9.0)))) == 1


def test_insn_mix_infinity_in_file_is_invalid(tmp_path):
    raw = (V50_KVM / "run-1.json").read_text()
    m = json.loads(raw)["insn_mix"]
    bad = raw.replace(f'"fadd":{m["fadd"]:.4f}', '"fadd":Infinity')
    assert bad != raw
    p = tmp_path / "r.json"
    p.write_text(bad)
    with pytest.raises(ValueError):
        verify.load(p)
