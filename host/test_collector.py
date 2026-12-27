#!/usr/bin/env python3
"""Tests for host/collector.py (macOS metrics host collector, wire contract v1).

Run from the repository root:

    python3 host/test_collector.py

Standard library only. Exit status 0 when every check passes, 1 otherwise.
Prints only failures plus per-section and total pass/fail counts.
"""

import http.client
import importlib.util
import io
import json
import math
import os
import socket
import struct
import subprocess
import sys
import time

sys.dont_write_bytecode = True  # keep host/ and tools/ free of __pycache__

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
COLLECTOR_PATH = os.path.join(HERE, "collector.py")
FAKE_SENDER_PATH = os.path.join(ROOT, "tools", "fake_sender.py")


def _load(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


collector = _load("_collector_under_test", COLLECTOR_PATH)
fake_sender = _load("_fake_sender_reference", FAKE_SENDER_PATH)

FS = fake_sender


# ---------------------------------------------------------------------------
# Check harness
# ---------------------------------------------------------------------------

class Checks:
    def __init__(self):
        self.passed = 0
        self.failed = 0
        self.failures = []

    def check(self, name, cond, detail=""):
        if cond:
            self.passed += 1
        else:
            self.failed += 1
            self.failures.append((name, detail))
            print("FAIL %s%s" % (name, (": " + detail) if detail else ""), flush=True)

    def eq(self, name, got, want):
        self.check(name, got == want, "got %r, want %r" % (got, want))


def _child_env():
    env = dict(os.environ)
    env["PYTHONDONTWRITEBYTECODE"] = "1"
    return env


# ---------------------------------------------------------------------------
# Section 1: rate guards with injected fake clocks
# ---------------------------------------------------------------------------

def test_rate_tracker(ck):
    RT = collector.RateTracker

    t = RT()
    ck.eq("rate: first reading is a baseline (all None)", t.update(0.0, (100, 200)), (None, None))
    ck.eq("rate: valid 1.0 s interval computes rates", t.update(1.0, (150, 260)), (50.0, 60.0))

    t = RT()
    ck.eq("rate: baseline", t.update(0.0, (100,)), (None,))
    ck.eq("rate: dt=0.4 (< 0.5 s) is ignored", t.update(0.4, (140,)), (None,))
    ck.eq("rate: after short interval the valid interval is measured from the old baseline",
          t.update(2.0, (300,)), (100.0,))

    t = RT()
    ck.eq("rate: baseline", t.update(0.0, (100,)), (None,))
    ck.eq("rate: dt=4.0 (> 3.0 s) discarded, None that sample", t.update(4.0, (500,)), (None,))
    ck.eq("rate: after long gap baseline reset; next valid interval measured",
          t.update(5.0, (560,)), (60.0,))

    t = RT()
    t.update(0.0, (0,))
    ck.eq("rate: dt == 0.5 s accepted (lower bound inclusive)", t.update(0.5, (5,)), (10.0,))
    t = RT()
    t.update(0.0, (0,))
    ck.eq("rate: dt == 3.0 s accepted (upper bound inclusive)", t.update(3.0, (6,)), (2.0,))

    t = RT()
    t.update(0.0, (100,))
    ck.eq("rate: negative delta = reset, None that sample", t.update(1.0, (40,)), (None,))
    ck.eq("rate: baseline replaced on reset, next interval measured from reset sample",
          t.update(2.0, (90,)), (50.0,))

    t = RT()
    t.update(0.0, (7,))
    got = t.update(1.0, (7,))
    ck.eq("rate: zero delta over valid interval -> 0.0 (not None)", got, (0.0,))
    ck.check("rate: measured zero is a float 0.0", got[0] is not None and type(got[0]) is float)

    t = RT()
    t.update(0.0, (100,))
    ck.eq("rate: counters None -> None", t.update(1.0, None), None)
    ck.eq("rate: reading after None is a new baseline", t.update(2.0, (500,)), (None,))
    ck.eq("rate: interval after re-baseline measured", t.update(3.0, (530,)), (30.0,))

    t = RT()
    t.update(0.0, (100, 100))
    ck.eq("rate: one negative counter resets all counters", t.update(1.0, (120, 90)), (None, None))
    ck.eq("rate: both counters measured from the reset baseline", t.update(2.0, (130, 110)), (10.0, 20.0))

    t = RT()
    t.update(0.0, (100,))
    ck.eq("rate: counter count change rebaselines", t.update(1.0, (100, 100)), (None, None))
    ck.eq("rate: after count change measured again", t.update(2.0, (110, 120)), (10.0, 20.0))

    t = RT()
    t.update(0.0, (1,))
    t.reset()
    ck.eq("rate: reset() drops the baseline", t.update(1.0, (11,)), (None,))

    t = RT()
    t.update(0.0, (True,))
    ck.eq("rate: bool counter is rejected (None, rebaseline)", t.update(1.0, (5,)), (None,))

    t = RT()
    t.update(0.0, (0,))
    ck.eq("rate: non-positive clock step rebaselines", t.update(0.0, (9,)), (None,))
    ck.eq("rate: after non-positive step measured from new baseline", t.update(1.0, (19,)), (10.0,))

    # rate rounding and clamping per protocol ranges
    rt = collector._rate_to_int
    ck.eq("_rate_to_int rounds to nearest int", rt((1.6,), 0, 100), 2)
    ck.eq("_rate_to_int measured zero stays 0", rt((0.0,), 0, 100), 0)
    ck.eq("_rate_to_int clamps huge to upper bound", rt((1e18,), 0, collector.DISK_RATE_MAX),
          collector.DISK_RATE_MAX)
    ck.eq("_rate_to_int huge positive int clamps to hi", rt((10 ** 400,), 0, collector.DISK_RATE_MAX),
          collector.DISK_RATE_MAX)
    ck.eq("_rate_to_int huge negative int does not overflow (None, like any negative)",
          rt((-(10 ** 400),), 0, collector.DISK_RATE_MAX), None)
    ck.eq("_rate_to_int negative rate -> None", rt((-1.0,), 0, 100), None)
    ck.eq("_rate_to_int NaN -> None", rt((float("nan"),), 0, 100), None)
    ck.eq("_rate_to_int inf -> None", rt((float("inf"),), 0, 100), None)
    ck.eq("_rate_to_int None entry -> None", rt((None,), 0, 100), None)
    ck.eq("_rate_to_int rates None -> None", rt(None, 0, 100), None)
    ck.eq("_rate_to_int index past end -> None", rt((5.0,), 1, 100), None)
    ck.check("_rate_to_int returns a real int", type(rt((3.4,), 0, 100)) is int)


def test_cpu_ticks(ck):
    cpu_usage = collector.cpu_usage

    got = cpu_usage([(0, 0, 0, 0)], [(30, 20, 50, 0)])
    ck.eq("cpu_usage: user+system over all ticks", got, {"total": 50.0, "cores": [50]})
    ck.check("cpu_usage: total is a float with at most 1 decimal",
             type(got["total"]) is float and abs(got["total"] * 10 - round(got["total"] * 10)) < 1e-9)
    ck.check("cpu_usage: per-core values are real ints 0..100",
             all(type(v) is int and 0 <= v <= 100 for v in got["cores"]))

    got = cpu_usage([(0, 0, 0, 0)], [(10, 10, 80, 0)])
    ck.eq("cpu_usage: nice/idle split (10+10 active of 100)", got, {"total": 20.0, "cores": [20]})

    got = cpu_usage([(0, 0, 0, 0)], [(1, 0, 2, 0)])
    ck.eq("cpu_usage: total rounded to 0.1 (1/3 -> 33.3)", got["total"], 33.3)
    ck.eq("cpu_usage: per-core rounded to whole percent (1/3 -> 33)", got["cores"], [33])

    # 32-bit tick wrap: (cur - prev) & 0xFFFFFFFF
    got = cpu_usage([(0xFFFFFFF0, 0, 100, 0)], [(0x10, 0, 110, 0)])
    ck.eq("cpu_usage: 32-bit wrap on user ticks", got, {"total": 76.2, "cores": [76]})
    got = cpu_usage([(0, 0, 0xFFFFFFF8, 0)], [(0, 0, 8, 0)])
    ck.eq("cpu_usage: 32-bit wrap on idle ticks (zero active)", got, {"total": 0.0, "cores": [0]})
    got = cpu_usage([(0xFFFFFFFF, 0xFFFFFFFF, 0, 0)], [(0, 0, 10, 0)])
    ck.eq("cpu_usage: wrap on user+system with idle (2 active of 12 ticks)",
          got, {"total": 16.7, "cores": [17]})

    got = cpu_usage([(5, 5, 5, 0)], [(5, 5, 5, 0)])
    ck.eq("cpu_usage: no tick movement -> 0.0 (measured zero)", got, {"total": 0.0, "cores": [0]})

    ck.eq("cpu_usage: empty snapshots -> None", cpu_usage([], []), None)
    ck.eq("cpu_usage: None snapshot -> None", cpu_usage(None, [(0, 0, 0, 0)]), None)
    ck.eq("cpu_usage: core-count change -> None",
          cpu_usage([(0, 0, 0, 0)], [(0, 0, 0, 0), (0, 0, 0, 0)]), None)

    prev = [(0, 0, 0, 0)] * 40
    cur = [(10, 0, 90, 0)] * 40
    got = cpu_usage(prev, cur)
    ck.check("cpu_usage: cores truncated to 32", len(got["cores"]) == 32 and got["total"] == 10.0,
             "len=%d total=%r" % (len(got["cores"]), got["total"]))


class _FakeCpu(collector.CpuSampler):
    def __init__(self, readings):
        super().__init__(mach=object())
        self._readings = list(readings)

    def read(self):
        if not self._readings:
            return None
        return self._readings.pop(0)


def test_cpu_sampler(ck):
    two = lambda a, b: [(a, 0, 0, 0), (b, 0, 0, 0)]

    s = _FakeCpu([two(0, 0), two(10, 10), two(10, 10)])
    ck.eq("cpu sampler: first sample is only a baseline", s.sample(0.0), None)
    ck.eq("cpu sampler: second reading after 1 s gives 100% per core",
          s.sample(1.0), {"total": 100.0, "cores": [100, 100]})
    ck.eq("cpu sampler: identical ticks -> measured zero",
          s.sample(2.0), {"total": 0.0, "cores": [0, 0]})

    s = _FakeCpu([two(0, 0), two(100, 100), two(200, 200)])
    ck.eq("cpu sampler: baseline", s.sample(0.0), None)
    ck.eq("cpu sampler: dt<0.5 s ignored, baseline kept", s.sample(0.3), None)
    ck.eq("cpu sampler: next valid interval measured from old baseline",
          s.sample(2.0), {"total": 100.0, "cores": [100, 100]})

    four0 = [(0, 0, 0, 0)] * 4
    four10 = [(10, 0, 0, 0)] * 4
    s = _FakeCpu([two(0, 0), four0, four10])
    ck.eq("cpu sampler: baseline (2 cores)", s.sample(0.0), None)
    ck.eq("cpu sampler: core-count change resets baseline (None)", s.sample(1.0), None)
    ck.eq("cpu sampler: measures again with the new core count",
          s.sample(2.0), {"total": 100.0, "cores": [100, 100, 100, 100]})

    s = _FakeCpu([two(0, 0), two(10, 10), two(20, 20)])
    ck.eq("cpu sampler: baseline", s.sample(0.0), None)
    ck.eq("cpu sampler: dt>3.0 s discarded and baseline reset", s.sample(4.0), None)
    ck.eq("cpu sampler: valid next interval after long gap",
          s.sample(5.0), {"total": 100.0, "cores": [100, 100]})

    s = _FakeCpu([two(0, 0), None, two(50, 50)])
    ck.eq("cpu sampler: baseline", s.sample(0.0), None)
    ck.eq("cpu sampler: failed read -> None, baseline kept", s.sample(1.0), None)
    ck.eq("cpu sampler: interval after failed read measured from old baseline",
          s.sample(2.0), {"total": 100.0, "cores": [100, 100]})


def test_sanitize_and_payload(ck):
    sp = collector.sanitize_payload
    bp = collector.build_payload
    ep = collector.encode_payload

    messy = {
        "v": 2, "ts": 123, "seq": 0,
        "cpu": {"total": 250.5, "cores": [-5, 150, 50, "x", True, 12.0]},
        "mem": {"pct": 150, "level": 9, "app": -10, "wired": FS.BYTES_MAX + 100,
                "compressed": 5, "swap_used": 0, "swap_total": 1.5},
        "disk": {"r": 10 ** 15, "w": -1, "rops": 10 ** 12, "wops": 5,
                 "free": FS.BYTES_MAX + 5, "total": 0},
        "net": {"if": "a" * 20, "rx": 10 ** 15, "tx": -3, "rpk": 10 ** 12, "tpk": 7},
    }
    out = sp(messy)
    ck.eq("sanitize: top-level key order", list(out.keys()), ["v", "ts", "seq", "cpu", "mem", "disk", "net"])
    ck.eq("sanitize: forces v=1", out["v"], 1)
    ck.eq("sanitize: cpu.total clamped to 100.0", out["cpu"]["total"], 100.0)
    ck.eq("sanitize: cores clamped to 0..100, non-int entries dropped", out["cpu"]["cores"], [0, 100, 50])
    ck.eq("sanitize: mem.pct clamped to 100", out["mem"]["pct"], 100)
    ck.eq("sanitize: mem.level clamped to 2", out["mem"]["level"], 2)
    ck.eq("sanitize: negative mem.app clamped to 0", out["mem"]["app"], 0)
    ck.eq("sanitize: mem.wired clamped to 2^53", out["mem"]["wired"], FS.BYTES_MAX)
    ck.eq("sanitize: float in int field (mem.swap_total) -> None", out["mem"]["swap_total"], None)
    ck.eq("sanitize: mem.swap_used 0 stays measured zero", out["mem"]["swap_used"], 0)
    ck.eq("sanitize: disk.r clamped to 1e12", out["disk"]["r"], FS.DISK_RATE_MAX)
    ck.eq("sanitize: negative disk.w clamped to 0", out["disk"]["w"], 0)
    ck.eq("sanitize: disk.rops clamped to 1e9", out["disk"]["rops"], FS.DISK_OPS_MAX)
    ck.eq("sanitize: disk.free clamped to 2^53", out["disk"]["free"], FS.BYTES_MAX)
    ck.eq("sanitize: net.if truncated to 15 ASCII chars", out["net"]["if"], "a" * 15)
    ck.eq("sanitize: net.rx clamped to 1e12", out["net"]["rx"], FS.NET_RATE_MAX)
    ck.eq("sanitize: negative net.tx clamped to 0", out["net"]["tx"], 0)
    ck.eq("sanitize: net.rpk clamped to 1e9", out["net"]["rpk"], FS.NET_PKT_MAX)

    type_problems = []
    for group_name in ("cpu", "mem", "disk", "net"):
        grp = out[group_name]
        for field, val in grp.items():
            if group_name == "cpu" and field == "total":
                if type(val) is not float:
                    type_problems.append("cpu.total=%r" % (val,))
            elif field == "cores":
                if not all(type(v) is int for v in val):
                    type_problems.append("cpu.cores has non-int")
            elif field == "if":
                if type(val) is not str:
                    type_problems.append("net.if=%r" % (val,))
            elif val is not None and type(val) is not int:
                type_problems.append("%s.%s=%r" % (group_name, field, val))
    ck.eq("sanitize: int fields stay real ints (no float/bool)", type_problems, [])

    ck.eq("sanitize: non-ASCII net.if -> None, other fields kept",
          sp({"net": {"if": "e\u00f10", "rx": 1}})["net"]["if"], None)
    ck.eq("sanitize: empty net.if -> None, other fields kept",
          sp({"net": {"if": "", "rx": 1}})["net"]["if"], None)
    ck.eq("sanitize: net group with no usable field -> None",
          sp({"net": {"if": "e\u00f10"}})["net"], None)
    ck.eq("sanitize: negative mem.level clamped to 0", sp({"mem": {"level": -3}})["mem"]["level"], 0)
    ck.eq("sanitize: non-dict groups become None",
          sp({"cpu": "x", "mem": 5, "disk": [], "net": 0}),
          {"v": 1, "cpu": None, "mem": None, "disk": None, "net": None})
    ck.eq("sanitize: cpu with only wrong-typed values -> None group",
          sp({"cpu": {"total": float("nan"), "cores": "nope"}})["cpu"], None)
    ck.eq("sanitize: bool cpu.total -> unavailable", sp({"cpu": {"total": True}})["cpu"], None)
    ck.eq("sanitize: cpu with only an empty cores list -> None group",
          sp({"cpu": {"cores": []}})["cpu"], None)
    ck.eq("sanitize: empty cores list with total -> cores None",
          sp({"cpu": {"total": 5, "cores": []}})["cpu"]["cores"], None)
    ck.eq("sanitize: integer cpu.total becomes float", sp({"cpu": {"total": 50}})["cpu"]["total"], 50.0)
    ck.check("sanitize: integer cpu.total is a float", type(sp({"cpu": {"total": 50}})["cpu"]["total"]) is float)
    ck.eq("sanitize: cpu.total 12.34 -> 12.3", sp({"cpu": {"total": 12.34}})["cpu"]["total"], 12.3)
    ck.eq("sanitize: cpu.total 1e9 clamped to 100.0", sp({"cpu": {"total": 1e9}})["cpu"]["total"], 100.0)
    ck.eq("sanitize: cpu.total -5 clamped to 0.0", sp({"cpu": {"total": -5}})["cpu"]["total"], 0.0)
    ck.eq("sanitize: cpu.total 10**400 clamped to 100.0 (no OverflowError)",
          sp({"cpu": {"total": 10 ** 400}})["cpu"]["total"], 100.0)
    ck.eq("sanitize: cpu.total -(10**400) clamped to 0.0 (no OverflowError)",
          sp({"cpu": {"total": -(10 ** 400)}})["cpu"]["total"], 0.0)
    huge_pos = sp({"cpu": {"total": 10 ** 400}, "disk": {"r": 10 ** 400}})
    huge_neg = sp({"cpu": {"total": -(10 ** 400)}, "disk": {"r": -(10 ** 400)}})
    ck.eq("sanitize: disk.r 10**400 clamped to 1e12", huge_pos["disk"]["r"], FS.DISK_RATE_MAX)
    ck.eq("sanitize: disk.r -(10**400) clamped to 0", huge_neg["disk"]["r"], 0)
    ck.eq("encode: huge-int sanitized payload passes collector validation",
          collector.validate_payload(ep(huge_pos)), [])
    ck.eq("encode: huge-int sanitized payload passes strict validation",
          FS.validate_strict_payload(ep(huge_pos)), [])
    ck.eq("encode: negative huge-int sanitized payload passes strict validation",
          FS.validate_strict_payload(ep(huge_neg)), [])
    ck.eq("sanitize: cpu.total inf -> None (group kept by valid cores)",
          sp({"cpu": {"total": float("inf"), "cores": [1]}})["cpu"]["total"], None)
    ck.eq("sanitize: cpu with only a non-finite total -> None group",
          sp({"cpu": {"total": float("inf")}})["cpu"], None)
    ck.eq("sanitize: cores beyond 32 truncated",
          sp({"cpu": {"cores": list(range(40))}})["cpu"]["cores"], list(range(32)))
    ck.eq("sanitize: NaN core dropped", sp({"cpu": {"cores": [True, 5]}})["cpu"]["cores"], [5])
    neg_ts = sp({"ts": -1, "seq": -2})
    ck.check("sanitize: negative ts/seq dropped", "ts" not in neg_ts and "seq" not in neg_ts, repr(neg_ts))
    float_ts = sp({"ts": 1.5, "seq": True})
    ck.check("sanitize: float ts and bool seq dropped", "ts" not in float_ts and "seq" not in float_ts,
             repr(float_ts))
    kept = sp({"ts": 1700000000123, "seq": 7})
    ck.eq("sanitize: valid ts/seq kept", (kept["ts"], kept["seq"]), (1700000000123, 7))

    p = bp(3, 1700000000123, {"cpu": {"total": 10.0, "cores": [5]}})
    ck.eq("build_payload: key order", list(p.keys()), ["v", "ts", "seq", "cpu", "mem", "disk", "net"])
    ck.eq("build_payload: v/ts/seq", (p["v"], p["ts"], p["seq"]), (1, 1700000000123, 3))
    ck.check("build_payload: missing groups become None",
             p["mem"] is None and p["disk"] is None and p["net"] is None)
    p = bp(0, 0, None)
    ck.eq("build_payload: groups None -> all groups None",
          (p["cpu"], p["mem"], p["disk"], p["net"]), (None, None, None, None))

    # synthetic extremes through build/sanitize/encode, checked by both validators
    max_body = ep(bp(0, 1700000000000, FS.make_max_payload()))
    ck.check("encode: synthetic max payload <= 1024 bytes", len(max_body) <= 1024, "len=%d" % len(max_body))
    ck.eq("encode: synthetic max passes collector.validate_payload", collector.validate_payload(max_body), [])
    ck.eq("encode: synthetic max passes fake_sender.validate_strict_payload",
          FS.validate_strict_payload(max_body), [])

    zeros_body = ep(bp(0, 1700000000000, FS.make_zeros_payload()))
    ck.eq("encode: synthetic zeros passes strict validation", FS.validate_strict_payload(zeros_body), [])
    zeros_obj = json.loads(zeros_body)
    ck.check("encode: measured zeros survive (0.0, 0, en0)",
             zeros_obj["cpu"]["total"] == 0.0 and zeros_obj["mem"]["pct"] == 0
             and zeros_obj["disk"]["total"] == 0 and zeros_obj["net"]["if"] == "en0")

    messy_body = ep(sp(messy))
    ck.eq("encode: sanitized messy payload passes strict validation",
          FS.validate_strict_payload(messy_body), [])
    ck.eq("encode: sanitized messy payload passes collector validation",
          collector.validate_payload(messy_body), [])

    missing_body = ep(bp(0, 5, {}))
    ck.eq("encode: all-missing groups still strict-valid",
          FS.validate_strict_payload(missing_body), [])

    raised = False
    try:
        ep({"v": 1, "pad": "x" * 1100})
    except ValueError:
        raised = True
    ck.check("encode_payload: body over 1024 bytes raises ValueError", raised)

    raised = False
    try:
        ep({"v": 1, "cpu": {"total": float("nan")}})
    except ValueError:
        raised = True
    ck.check("encode_payload: NaN raises ValueError", raised)

    # sender-side validator rejection table
    vp = collector.validate_payload
    ck.eq("validate_payload: non-bytes -> error", vp("{}"), ["payload must be bytes"])
    ck.check("validate_payload: non-compact JSON rejected",
             any("compact" in e for e in vp(b'{"v": 1}')))
    ck.check("validate_payload: v=2 rejected", vp(b'{"v":2}') != [])
    ck.check("validate_payload: v=1.0 rejected", vp(b'{"v":1.0}') != [])
    ck.check("validate_payload: top-level array rejected", vp(b"[]") == ["top-level must be an object"])
    ck.check("validate_payload: unknown top-level key rejected",
             any("unknown top-level" in e for e in vp(b'{"v":1,"x":1}')))
    ck.check("validate_payload: cpu.total with 2 decimals rejected",
             any("1 decimal" in e for e in vp(b'{"v":1,"cpu":{"total":10.25}}')))
    ck.check("validate_payload: empty cores rejected",
             any("empty" in e for e in vp(b'{"v":1,"cpu":{"cores":[]}}')))
    ck.check("validate_payload: cores beyond 32 rejected",
             any(">32" in e for e in vp(json.dumps(
                 {"v": 1, "cpu": {"cores": list(range(40))}}, separators=(",", ":")).encode())))
    ck.check("validate_payload: mem.pct out of range rejected",
             any("out of range" in e for e in vp(b'{"v":1,"mem":{"pct":101}}')))
    ck.check("validate_payload: float in int field rejected",
             any("must be an integer" in e for e in vp(b'{"v":1,"mem":{"pct":5.0}}')))
    ck.check("validate_payload: net.if over 15 chars rejected",
             any("net.if length" in e for e in vp(b'{"v":1,"net":{"if":"' + b"a" * 16 + b'"}}')))
    ck.check("validate_payload: oversize body rejected",
             vp(b'{"v":1,"pad":"' + b"x" * 1200 + b'"}') != [])


# ---------------------------------------------------------------------------
# Section 2: network selection / routing parse helpers
# ---------------------------------------------------------------------------

def _iface(name, idx, counters, flags=0x41, iftype=6):
    return {"index": idx, "name": name, "type": iftype, "flags": flags, "counters": counters}


class _FakeNet(collector.NetSampler):
    def __init__(self, readings, route_index=None):
        super().__init__(sysctl=object())
        self._readings = list(readings)
        self._route_index = route_index

    def read_interfaces(self):
        if not self._readings:
            return None
        return self._readings.pop(0)

    def read_route_index(self):
        return self._route_index


def test_net_sampler(ck):
    curry = [
        [_iface("en0", 14, (1000, 5000, 10, 20))],
        [_iface("en0", 14, (1500, 5200, 15, 25))],
        [_iface("en1", 12, (50, 60, 5, 6))],
        [_iface("en1", 12, (250, 460, 15, 16))],
        [_iface("en1", 12, (250, 460, 15, 16))],
    ]
    s = _FakeNet(curry)
    ck.eq("net sampler: first sample baseline with interface name",
          s.sample(0.0), {"if": "en0", "rx": None, "tx": None, "rpk": None, "tpk": None})
    ck.eq("net sampler: rates after 1 s on the same interface",
          s.sample(1.0), {"if": "en0", "rx": 500, "tx": 200, "rpk": 5, "tpk": 5})
    ck.eq("net sampler: interface change resets baseline and emits the new if",
          s.sample(2.0), {"if": "en1", "rx": None, "tx": None, "rpk": None, "tpk": None})
    ck.eq("net sampler: rates measured on the new interface after a valid interval",
          s.sample(3.0), {"if": "en1", "rx": 200, "tx": 400, "rpk": 10, "tpk": 10})
    ck.eq("net sampler: zero deltas -> measured zeros",
          s.sample(4.0), {"if": "en1", "rx": 0, "tx": 0, "rpk": 0, "tpk": 0})

    s = _FakeNet([[_iface("en0", 14, (1, 1, 1, 1))], None])
    ck.check("net sampler: unreadable interfaces -> None", s.sample(0.0)["if"] == "en0" and s.sample(1.0) is None)

    s = _FakeNet([[_iface("", 14, (1, 1, 1, 1))]])
    ck.check("net sampler: empty interface name -> None", s.sample(0.0) is None)

    # selection rules
    ck.eq("select_primary_interface: route index wins over name preference",
          collector.select_primary_interface(12, [_iface("en0", 14, (0, 0, 0, 0)),
                                                  _iface("en1", 12, (0, 0, 0, 0))])["name"], "en1")
    ck.eq("select_primary_interface: unknown route index falls back to en0",
          collector.select_primary_interface(99, [_iface("en5", 15, (0, 0, 0, 0)),
                                                  _iface("en0", 14, (0, 0, 0, 0))])["name"], "en0")
    ck.eq("select_primary_interface: interface not up/running skipped",
          collector.select_primary_interface(None, [_iface("en0", 14, (0, 0, 0, 0), flags=0x1)]), None)
    ck.eq("select_primary_interface: non-ethernet skipped",
          collector.select_primary_interface(None, [_iface("utun0", 20, (0, 0, 0, 0), iftype=24)]), None)
    ck.eq("select_primary_interface: empty list -> None",
          collector.select_primary_interface(None, []), None)

    ck.eq("clean_ifname: normal", collector.clean_ifname("en0"), "en0")
    ck.eq("clean_ifname: empty -> None", collector.clean_ifname(""), None)
    ck.eq("clean_ifname: non-ASCII -> None", collector.clean_ifname("e\u00f10"), None)
    ck.eq("clean_ifname: long name truncated to 15", collector.clean_ifname("b" * 20), "b" * 15)
    ck.eq("clean_ifname: non-string -> None", collector.clean_ifname(None), None)

    # ifmibdata blob layout (ifmd_name, ifmd_flags, ifmd_data at 52)
    blob = bytearray(52 + 128)
    blob[0:3] = b"en0"
    struct.pack_into("<I", blob, 20, 0x8863)
    data = 52
    blob[data + 0] = 6
    struct.pack_into("<Q", blob, data + 24, 1234)     # ipackets
    struct.pack_into("<Q", blob, data + 40, 5678)     # opackets
    struct.pack_into("<Q", blob, data + 64, 11000)    # ibytes
    struct.pack_into("<Q", blob, data + 72, 22000)    # obytes
    ent = collector.parse_ifmib_entry(bytes(blob), 14)
    ck.eq("parse_ifmib_entry: name/type/flags/counters",
          ent, {"index": 14, "name": "en0", "type": 6, "flags": 0x8863,
                "counters": (11000, 22000, 1234, 5678)})
    ck.eq("parse_ifmib_entry: short blob -> None", collector.parse_ifmib_entry(b"\x00" * 40, 1), None)
    ck.eq("parse_ifmib_entry: None -> None", collector.parse_ifmib_entry(None, 1), None)


def _route_msg(index, flags, addrs, dest=b"\x00\x00\x00\x00", family=2, mtype=4, version=5):
    """One RTM_GET routing message in the real Darwin rt_msghdr layout."""
    dst = struct.pack("<BBH", 16, family, 0) + dest + b"\x00" * 8
    gw = struct.pack("<BBH", 16, 2, 0) + b"\x0a\x00\x00\x01" + b"\x00" * 8
    mask = struct.pack("<BBH", 16, 2, 0) + b"\x00" * 12
    body = dst + gw + mask
    # rtm_msglen (H), version, type, rtm_index (H), 2 pad bytes, rtm_flags (i), rtm_addrs (i)
    head = struct.pack("<HBBHxxii", 92 + len(body), version, mtype, index, flags, addrs)
    return head + b"\x00" * (92 - len(head)) + body


def test_parse_default_route(ck):
    UP, GW, IFSCOPE = 0x1, 0x2, 0x1000000
    ADDRS = 0x27  # RTA_DST | RTA_GATEWAY | RTA_NETMASK | RTA_IFA

    ck.eq("parse_default_route: global IPv4 default route (real rt_msghdr offsets)",
          collector.parse_default_route(_route_msg(14, UP | GW, ADDRS)), 14)

    blob = _route_msg(3, UP, ADDRS, dest=b"\x0a\x00\x00\x00") + _route_msg(14, UP | GW, ADDRS)
    ck.eq("parse_default_route: skips non-default destinations", collector.parse_default_route(blob), 14)

    blob = _route_msg(5, UP | GW | IFSCOPE, ADDRS) + _route_msg(14, UP | GW, ADDRS)
    ck.eq("parse_default_route: global default preferred over RTF_IFSCOPE default",
          collector.parse_default_route(blob), 14)

    ck.eq("parse_default_route: scoped default route used as fallback",
          collector.parse_default_route(_route_msg(5, UP | GW | IFSCOPE, ADDRS)), 5)

    ck.eq("parse_default_route: IPv6 destination skipped",
          collector.parse_default_route(_route_msg(20, UP, ADDRS, dest=b"\x00" * 16, family=30)), None)
    ck.eq("parse_default_route: route without RTA_DST skipped",
          collector.parse_default_route(_route_msg(14, UP | GW, 0x26)), None)
    ck.eq("parse_default_route: empty bytes -> None", collector.parse_default_route(b""), None)
    ck.eq("parse_default_route: None -> None", collector.parse_default_route(None), None)
    ck.eq("parse_default_route: truncated message -> None",
          collector.parse_default_route(_route_msg(14, UP | GW, ADDRS)[:100]), None)


def test_disk_sampler(ck):
    class _FakeIOKit:
        def __init__(self, readings):
            self.readings = list(readings)

        def read_counters(self):
            if not self.readings:
                return None
            return self.readings.pop(0)

    d = collector.DiskSampler(iokit=_FakeIOKit([
        (1000, 2000, 10, 20),
        (3000, 2500, 30, 45),
        None,
        (3000, 2500, 30, 45),
        (4000, 2500, 40, 45),
    ]))
    s0 = d.sample(0.0)
    ck.check("disk sampler: first sample rates None; free/total from statvfs",
             s0["r"] is None and s0["w"] is None and s0["rops"] is None and s0["wops"] is None
             and type(s0["free"]) is int and type(s0["total"]) is int and s0["total"] > 0,
             repr(s0))
    s1 = d.sample(1.0)
    ck.eq("disk sampler: 1 s deltas give rates and ops",
          (s1["r"], s1["w"], s1["rops"], s1["wops"]), (2000, 500, 20, 25))
    s2 = d.sample(2.0)
    ck.check("disk sampler: counters None -> rate fields None, space still present",
             s2["r"] is None and s2["w"] is None and s2["free"] is not None, repr(s2))
    s3 = d.sample(3.0)
    ck.check("disk sampler: reading after None is a baseline", s3["r"] is None and s3["w"] is None)
    s4 = d.sample(4.0)
    ck.eq("disk sampler: rates after rebaseline (zero write = measured zero)",
          (s4["r"], s4["w"], s4["rops"], s4["wops"]), (1000, 0, 10, 0))

    s = collector.DiskSampler(iokit=_FakeIOKit([None]))
    out = s.sample(0.0)
    ck.check("disk sampler: no disk counters -> still returns space fields",
             out is not None and out["r"] is None and out["free"] is not None, repr(out))


# ---------------------------------------------------------------------------
# Section 3: POST, SenderState and the send loop with injected fakes
# ---------------------------------------------------------------------------

class _FakeResponse:
    def __init__(self, status):
        self.status = status

    def read(self):
        return b"{}"


class _FakeConn:
    def __init__(self, outcome):
        self.outcome = outcome
        self.requests = []
        self.closed = False

    def request(self, method, path, body=None, headers=None):
        self.requests.append((method, path, body, headers or {}))
        if self.outcome == "raise_connect":
            raise OSError("connection refused")

    def getresponse(self):
        if self.outcome == "raise_timeout":
            raise TimeoutError("timed out")
        if self.outcome == "raise_conn":
            raise ConnectionResetError("connection reset")
        if self.outcome == "raise_badstatus":
            raise http.client.HTTPException("bad status line")
        return _FakeResponse(self.outcome)

    def close(self):
        self.closed = True


class _ConnScript:
    """Connection factory that hands out one _FakeConn per call."""

    def __init__(self, script):
        self.script = list(script)
        self.calls = []
        self.conns = []

    def __call__(self, host, port, timeout=None):
        self.calls.append((host, port, timeout))
        outcome = self.script.pop(0) if self.script else 200
        conn = _FakeConn(outcome)
        self.conns.append(conn)
        return conn


def test_post_once(ck):
    body = b'{"v":1}'

    fac = _ConnScript([200])
    r = collector.post_once("127.0.0.1", 8086, "/metrics", body, timeout=0.5, connection_factory=fac)
    ck.eq("post_once: 200 accepted", r, {"ok": True, "status": 200, "error": None})
    ck.eq("post_once: factory opened host/port/timeout", fac.calls,
          [("127.0.0.1", 8086, 0.5)])
    conn = fac.conns[0]
    req = conn.requests[0] if conn.requests else (None, None, None, {})
    ck.check("post_once: POST path, body and JSON headers",
             req[0] == "POST" and req[1] == "/metrics" and req[2] == body
             and req[3].get("Content-Type") == "application/json"
             and req[3].get("Content-Length") == str(len(body))
             and req[3].get("Connection") == "close", repr(req))
    ck.check("post_once: connection closed after the POST", conn.closed)

    for status in (201, 204, 299):
        r = collector.post_once("127.0.0.1", 1, "/p", body, connection_factory=_ConnScript([status]))
        ck.check("post_once: HTTP %d (2xx) accepted" % status, r == {"ok": True, "status": status, "error": None},
                 repr(r))

    for status in (300, 400, 404, 413, 500, 503):
        r = collector.post_once("127.0.0.1", 1, "/p", body, connection_factory=_ConnScript([status]))
        ck.check("post_once: HTTP %d is a failed POST (no raise)" % status,
                 r["ok"] is False and r["status"] == status
                 and isinstance(r["error"], str) and ("HTTP %d" % status) in r["error"],
                 repr(r))

    for outcome, label in (("raise_connect", "connection error"),
                           ("raise_timeout", "timeout"),
                           ("raise_conn", "connection reset in getresponse"),
                           ("raise_badstatus", "HTTPException in getresponse")):
        r = collector.post_once("127.0.0.1", 1, "/p", body, connection_factory=_ConnScript([outcome]))
        ck.check("post_once: %s -> ok False, error set, no raise" % label,
                 r["ok"] is False and r["status"] is None
                 and isinstance(r["error"], str) and len(r["error"]) > 0, repr(r))

    r = collector.post_once("127.0.0.1", 1, "/metrics", body, timeout=0.2)
    ck.check("post_once: real refused loopback port fails without raising",
             r["ok"] is False and r["status"] is None and isinstance(r["error"], str), repr(r))

    fac = _ConnScript([200, 200])
    collector.post_once("127.0.0.1", 1, "/p", body, connection_factory=fac)
    collector.post_once("127.0.0.1", 1, "/p", body, connection_factory=fac)
    ck.eq("post_once: each call opens a fresh connection", len(fac.conns), 2)
    ck.check("post_once: the two connections are distinct objects", fac.conns[0] is not fac.conns[1])


class _FakeDNS:
    """Patch socket.getaddrinfo for the duration of a with-block."""

    def __init__(self, answer="127.0.0.1", error=None):
        self.answer = answer
        self.error = error
        self.calls = []

    def __call__(self, host, port, family=0, *args, **kwargs):
        self.calls.append((host, port, family))
        if self.error is not None:
            raise self.error
        return [(socket.AF_INET, socket.SOCK_STREAM, socket.IPPROTO_TCP, "",
                 (self.answer, port))]

    def __enter__(self):
        self._real = collector.socket.getaddrinfo
        collector.socket.getaddrinfo = self
        return self

    def __exit__(self, *exc):
        collector.socket.getaddrinfo = self._real
        return False


def test_post_local_ipv4(ck):
    body = b'{"v":1}'

    # .local: AF_INET resolution, connect to IPv4 literal, Host header keeps hostname
    with _FakeDNS("127.0.0.1") as dns:
        fac = _ConnScript([200])
        r = collector.post_once("board.local", 80, "/metrics", body, timeout=0.5,
                                connection_factory=fac)
        ck.eq("post_once .local: 200 accepted via resolved address",
              r, {"ok": True, "status": 200, "error": None})
        ck.eq("post_once .local: resolver queried with AF_INET",
              dns.calls, [("board.local", 80, socket.AF_INET)])
        ck.eq("post_once .local: factory connects to the IPv4 literal",
              fac.calls, [("127.0.0.1", 80, 0.5)])
        req = fac.conns[0].requests[0]
        ck.check("post_once .local: Host header keeps the hostname, JSON headers intact",
                 req[3].get("Host") == "board.local"
                 and req[3].get("Content-Type") == "application/json"
                 and req[3].get("Content-Length") == str(len(body))
                 and req[3].get("Connection") == "close", repr(req))
        ck.check("post_once .local: connection closed after the POST", fac.conns[0].closed)

    with _FakeDNS("127.0.0.1") as dns:
        fac = _ConnScript([200])
        collector.post_once("BOARD.LOCAL", 8086, "/metrics", body, connection_factory=fac)
        ck.eq("post_once .local: suffix match is case-insensitive",
              dns.calls, [("BOARD.LOCAL", 8086, socket.AF_INET)])
        ck.eq("post_once .local: non-default port kept on the connection",
              fac.calls, [("127.0.0.1", 8086, collector.DEFAULT_TIMEOUT)])
        ck.eq("post_once .local: Host header carries host:port for non-80",
              fac.conns[0].requests[0][3].get("Host"), "BOARD.LOCAL:8086")

    # .local resolution failure -> failed POST dict, no raise, no connection attempt
    with _FakeDNS(error=socket.gaierror(-2, "Name or service not known")) as dns:
        fac = _ConnScript([200])
        r = collector.post_once("board.local", 80, "/metrics", body, connection_factory=fac)
        ck.check("post_once .local: resolution failure -> ok False, error set, no raise",
                 r["ok"] is False and r["status"] is None
                 and isinstance(r["error"], str) and "gaierror" in r["error"], repr(r))
        ck.eq("post_once .local: resolution failure opens no connection", fac.calls, [])

    # .local: one fresh connection per POST, resolved per call
    with _FakeDNS("127.0.0.1") as dns:
        fac = _ConnScript([200, 200])
        collector.post_once("board.local", 80, "/p", body, connection_factory=fac)
        collector.post_once("board.local", 80, "/p", body, connection_factory=fac)
        ck.eq("post_once .local: each POST opens a fresh connection", len(fac.conns), 2)
        ck.check("post_once .local: the two connections are distinct objects",
                 fac.conns[0] is not fac.conns[1])
        ck.eq("post_once .local: resolution happens per POST", len(dns.calls), 2)

    # non-.local hosts are never resolved and get no explicit Host header
    with _FakeDNS("127.0.0.1", error=AssertionError("must not resolve")) as dns:
        fac = _ConnScript([200])
        r = collector.post_once("127.0.0.1", 8086, "/metrics", body, timeout=0.5,
                                connection_factory=fac)
        ck.eq("post_once non-.local: no resolver call", dns.calls, [])
        ck.eq("post_once non-.local: factory still gets the original host",
              fac.calls, [("127.0.0.1", 8086, 0.5)])
        ck.check("post_once non-.local: no Host header added",
                 "Host" not in fac.conns[0].requests[0][3]
                 and r == {"ok": True, "status": 200, "error": None},
                 repr((r, fac.conns[0].requests)))

    # run() with a .local URL goes through the IPv4-only path
    with _FakeDNS("127.0.0.1") as dns:
        code, out, err, fac, clock = _run_url("http://board.local/metrics", 1, 1.0, 0.5, [200])
        ck.eq("run(url .local): exit 0 after accepted POST", code, 0)
        ck.eq("run(url .local): resolver queried with AF_INET",
              dns.calls, [("board.local", 80, socket.AF_INET)])
        ck.eq("run(url .local): connection opened to the IPv4 literal",
              fac.calls, [("127.0.0.1", 80, 0.5)])
        ck.eq("run(url .local): Host header keeps the hostname",
              fac.conns[0].requests[0][3].get("Host"), "board.local")


def test_sender_state(ck):
    st = collector.SenderState()
    ck.check("SenderState: never received -> offline at any time",
             st.is_online(0) is False and st.is_online(10 ** 9) is False)
    ck.eq("SenderState: observe never-received -> no transition", st.observe(0), (False, None))

    st.record_accepted(10_000)
    ck.check("SenderState: +0 ms online", st.is_online(10_000) is True)
    ck.check("SenderState: +2999 ms online (boundary)", st.is_online(12_999) is True)
    ck.check("SenderState: +3000 ms offline (boundary)", st.is_online(13_000) is False)
    ck.eq("SenderState: observe while online logs one 'online' event", st.observe(12_999), (True, "online"))
    ck.eq("SenderState: observe again while online -> no event", st.observe(12_999), (True, None))
    ck.eq("SenderState: observe at +3000 ms -> 'offline' event", st.observe(13_000), (False, "offline"))
    ck.eq("SenderState: observe again offline -> no event", st.observe(13_100), (False, None))

    st = collector.SenderState()
    st.record_accepted(0xFFFFFF00)
    ck.check("SenderState: uint32 wrap, +2999 ms online",
             st.is_online((0xFFFFFF00 + 2999) & 0xFFFFFFFF) is True)
    ck.check("SenderState: uint32 wrap, +3000 ms offline",
             st.is_online((0xFFFFFF00 + 3000) & 0xFFFFFFFF) is False)
    ck.eq("millis_diff_u32: wrap-around difference",
          collector.millis_diff_u32(0x00000100, 0xFFFFFF00), 0x200)
    ck.eq("millis_diff_u32: normal difference", collector.millis_diff_u32(5000, 2000), 3000)

    st = collector.SenderState()
    st.record_accepted((1 << 32) + 1234)
    ck.eq("SenderState: record_accepted masks to uint32", st.last_seen_ms, 1234)

    st = collector.SenderState(offline_ms=500)
    st.record_accepted(1000)
    ck.check("SenderState: custom offline_ms honoured",
             st.is_online(1499) is True and st.is_online(1500) is False)

    st = collector.SenderState()
    ck.eq("SenderState: recovery after offline logs 'online' again",
          (st.observe(0), st.record_accepted(100) or st.observe(200), st.observe(3200),
           st.record_accepted(3300) or st.observe(3400)),
          ((False, None), (True, "online"), (False, "offline"), (True, "online")))


class _FakeClock:
    def __init__(self, start=5000.0):
        self.t = float(start)
        self.sleeps = []

    def monotonic(self):
        return self.t

    def wallclock(self):
        return 1_700_000_000.0 + (self.t - 5000.0)

    def sleep(self, seconds):
        self.sleeps.append(seconds)
        if seconds > 0:
            self.t += seconds


class _StubCollector:
    def __init__(self):
        self.calls = []

    def sample(self, now=None):
        self.calls.append(now)
        return {
            "cpu": {"total": 12.3, "cores": [10, 20]},
            "mem": {"pct": 40, "level": 0, "app": 100, "wired": 50, "compressed": 25,
                    "swap_used": 0, "swap_total": 1024},
            "disk": {"r": 100, "w": 200, "rops": 1, "wops": 2, "free": 1000, "total": 2000},
            "net": {"if": "en0", "rx": 10, "tx": 20, "rpk": 1, "tpk": 2},
        }


class _SlowFailScript(_ConnScript):
    """_ConnScript whose failed POSTs take time: the clock advances in getresponse.

    Simulates a timeout-scale failed POST so the post-POST observe happens
    later than the pre-POST observe.
    """

    def __init__(self, script, clock, delay):
        super().__init__(script)
        self._clock = clock
        self._delay = delay

    def __call__(self, host, port, timeout=None):
        conn = super().__call__(host, port, timeout)
        if conn.outcome != 200:
            orig = conn.getresponse

            def slow_getresponse():
                self._clock.t += self._delay
                return orig()

            conn.getresponse = slow_getresponse
        return conn


def _run_url(url, samples, interval, timeout, script, clock=None, fac=None):
    parser = collector.build_arg_parser()
    args = parser.parse_args(["--url", url, "--samples", str(samples),
                              "--interval", str(interval), "--timeout", str(timeout)])
    out, err = io.StringIO(), io.StringIO()
    clock = clock if clock is not None else _FakeClock()
    fac = fac if fac is not None else _ConnScript(script)
    code = collector.run(args, stdout=out, stderr=err, monotonic=clock.monotonic,
                         wallclock=clock.wallclock, sleep=clock.sleep,
                         connection_factory=fac, collector=_StubCollector())
    return code, out.getvalue(), err.getvalue(), fac, clock


def test_run_loop(ck):
    # all POSTs fail: loop continues, seq increments, fresh connection per attempt, exit 1
    code, out, err, fac, clock = _run_url("http://127.0.0.1:9/metrics", 3, 1.0, 0.5,
                                          ["raise_connect", 500, 400])
    ck.eq("run(url): exit 1 when the last POST failed", code, 1)
    ck.eq("run(url): stdout stays empty in url mode", out, "")
    ck.eq("run(url): one connection per attempted POST (loop never stops)", len(fac.conns), 3)
    ck.check("run(url): each attempt uses a fresh connection object",
             len({id(c) for c in fac.conns}) == 3)
    bodies = [c.requests[0][2] for c in fac.conns if c.requests]
    seqs = [json.loads(b)["seq"] for b in bodies]
    ck.eq("run(url): seq increments for every attempted POST (0,1,2)", seqs, [0, 1, 2])
    ck.check("run(url): every body strict-valid and <= 1024 bytes",
             len(bodies) == 3 and all(len(b) <= 1024 and FS.validate_strict_payload(b) == []
                                      for b in bodies))
    lines = err.splitlines()
    ck.eq("run(url): three POST failed stderr lines",
          sum(1 for l in lines if l.startswith("POST failed seq=")), 3)
    ck.check("run(url): failure lines carry seq/status/error",
             len(lines) == 3
             and lines[0].startswith("POST failed seq=0 status=none error=")
             and lines[1] == "POST failed seq=1 status=500 error=HTTP 500"
             and lines[2] == "POST failed seq=2 status=400 error=HTTP 400",
             repr(lines))
    ck.check("run(url): no 'board online' when never accepted", "board online" not in err, repr(err))
    ck.check("run(url): loop ticked once per interval",
             len(clock.sleeps) == 3 and all(abs(d - 1.0) < 1e-6 for d in clock.sleeps),
             repr(clock.sleeps))

    # fail, fail, recover: retries next tick, logs 'board online', exit 0
    code, out, err, fac, clock = _run_url("http://127.0.0.1:9/metrics", 3, 1.0, 0.5, [500, 200, 204])
    ck.eq("run(url): exit 0 when the last POST succeeded after earlier failures", code, 0)
    ck.eq("run(url): seq still 0,1,2 across failures and recovery",
          [json.loads(c.requests[0][2])["seq"] for c in fac.conns], [0, 1, 2])
    lines = err.splitlines()
    ck.check("run(url): failure logged first, then 'board online' once",
             lines == ["POST failed seq=0 status=500 error=HTTP 500", "board online"], repr(lines))

    # accepted, then a 4 s gap: offline logged at the next tick, exit 1
    code, out, err, fac, clock = _run_url("http://127.0.0.1:9/metrics", 2, 4.0, 0.5, [200, 500])
    ck.eq("run(url): exit 1 when last POST failed after an online period", code, 1)
    lines = err.splitlines()
    ck.check("run(url): 'board online', 'board offline', then the failure line",
             lines == ["board online", "board offline",
                       "POST failed seq=1 status=500 error=HTTP 500"], repr(lines))

    # Regression: a failed POST takes timeout-scale time, so the 3000 ms offline
    # boundary falls inside it. The pre-POST observe sees online (~1 s after the
    # accepted POST), the post-POST observe (~3.2 s after) sees offline: that
    # transition must still be logged once, and recovery logs 'board online' once.
    clock = _FakeClock()
    fac = _SlowFailScript([200, "raise_timeout", 200], clock, 2.2)
    code, out, err, fac, clock = _run_url("http://127.0.0.1:9/metrics", 3, 1.0, 0.5,
                                          [], clock=clock, fac=fac)
    ck.eq("run(url offline across POST): exit 0 when the last POST recovered", code, 0)
    lines = err.splitlines()
    transitions = [l for l in lines if l in ("board online", "board offline")]
    ck.eq("run(url offline across POST): offline logged once, online on recovery",
          transitions, ["board online", "board offline", "board online"])
    ck.eq("run(url offline across POST): exactly one 'board offline' line",
          lines.count("board offline"), 1)
    ck.check("run(url offline across POST): failure line precedes 'board offline'",
             len(lines) == 4
             and lines[1].startswith("POST failed seq=1 status=none error=")
             and lines[2] == "board offline", repr(lines))

    # The pre-POST observe already catches the offline boundary: the post-POST
    # observe must not log a duplicate 'board offline'.
    clock = _FakeClock()
    fac = _SlowFailScript([200, 500, 500], clock, 0.5)
    code, out, err, fac, clock = _run_url("http://127.0.0.1:9/metrics", 3, 4.0, 0.5,
                                          [], clock=clock, fac=fac)
    ck.eq("run(url offline pre-POST): exit 1 when the last POST failed", code, 1)
    lines = err.splitlines()
    ck.eq("run(url offline pre-POST): exactly one 'board offline' line",
          lines.count("board offline"), 1)
    ck.check("run(url offline pre-POST): online, offline, then two failure lines",
             lines == ["board online", "board offline",
                       "POST failed seq=1 status=500 error=HTTP 500",
                       "POST failed seq=2 status=500 error=HTTP 500"], repr(lines))

    # --print mode through run(): no network, exit 0
    parser = collector.build_arg_parser()
    args = parser.parse_args(["--print", "--samples", "2", "--interval", "1.0"])
    out, err = io.StringIO(), io.StringIO()
    clock = _FakeClock()
    fac = _ConnScript([])
    code = collector.run(args, stdout=out, stderr=err, monotonic=clock.monotonic,
                         wallclock=clock.wallclock, sleep=clock.sleep,
                         connection_factory=fac, collector=_StubCollector())
    ck.eq("run(--print): exit 0", code, 0)
    ck.eq("run(--print): stderr empty", err.getvalue(), "")
    ck.eq("run(--print): no connection opened", len(fac.calls), 0)
    plines = out.getvalue().splitlines()
    ck.eq("run(--print): two JSON lines with seq 0 and 1",
          [json.loads(l)["seq"] for l in plines], [0, 1])
    ck.check("run(--print): lines are strict-valid compact JSON",
             all(FS.validate_strict_payload(l.encode("utf-8")) == [] for l in plines))

    # collect_samples(): generator of sanitized payloads
    clock = _FakeClock()
    samples = list(collector.collect_samples(2, interval=1.0, collector=_StubCollector(),
                                             monotonic=clock.monotonic, sleep=clock.sleep))
    ck.eq("collect_samples: seq 0,1", [s["seq"] for s in samples], [0, 1])
    ck.check("collect_samples: ts int > 0 and payloads strict-valid",
             all(type(s["ts"]) is int and s["ts"] > 0 for s in samples)
             and all(FS.validate_strict_payload(json.dumps(s, separators=(",", ":")).encode()) == []
                     for s in samples))

    # MetricsCollector.sample isolates sampler failures
    class _Boom:
        def sample(self, now=None):
            raise RuntimeError("boom")

    class _Rec:
        def __init__(self, tag):
            self.tag = tag

        def sample(self, now=None):
            return {"ok": self.tag}

    col = collector.MetricsCollector(cpu=_Boom(), mem=_Rec("mem"), disk=_Boom(), net=_Rec("net"))
    groups = col.sample(1.0)
    ck.check("MetricsCollector: failing samplers become None without raising",
             groups["cpu"] is None and groups["disk"] is None, repr(groups))
    ck.eq("MetricsCollector: healthy samplers kept",
          (groups["mem"], groups["net"]), ({"ok": "mem"}, {"ok": "net"}))

    ck.eq("parse_url: explicit port and path",
          collector.parse_url("http://127.0.0.1:8086/metrics"), ("127.0.0.1", 8086, "/metrics"))
    ck.eq("parse_url: defaults to port 80 and /metrics",
          collector.parse_url("http://board.local"), ("board.local", 80, "/metrics"))
    ck.eq("parse_url: query preserved",
          collector.parse_url("http://board.local/m?x=1"), ("board.local", 80, "/m?x=1"))
    for bad in ("https://board.local/metrics", "board.local/metrics", "http:///metrics"):
        raised = False
        try:
            collector.parse_url(bad)
        except ValueError:
            raised = True
        ck.check("parse_url: %r rejected" % bad, raised)


# ---------------------------------------------------------------------------
# Section 4: live CLI subprocess checks (print mode, mock server, unreachable)
# ---------------------------------------------------------------------------

EXPECTED_FIELDS = {
    "cpu": ["cores", "total"],
    "mem": ["app", "compressed", "level", "pct", "swap_total", "swap_used", "wired"],
    "disk": ["free", "r", "rops", "total", "w", "wops"],
    "net": ["if", "rpk", "rx", "tpk", "tx"],
}


def _default_route_if():
    try:
        proc = subprocess.run(["route", "-n", "get", "default"], capture_output=True,
                              text=True, timeout=5)
    except Exception:
        return None
    for line in proc.stdout.splitlines():
        if line.strip().startswith("interface:"):
            return line.split(":", 1)[1].strip() or None
    return None


def _int_field_problems(obj):
    problems = []
    if type(obj.get("v")) is not int:
        problems.append("v not int")
    if type(obj.get("ts")) is not int:
        problems.append("ts not int")
    if type(obj.get("seq")) is not int:
        problems.append("seq not int")
    cpu = obj.get("cpu")
    if isinstance(cpu, dict):
        total = cpu.get("total")
        if total is not None and (type(total) is bool or type(total) not in (int, float)):
            problems.append("cpu.total not number")
        cores = cpu.get("cores")
        if isinstance(cores, list) and not all(type(v) is int for v in cores):
            problems.append("cpu.cores not all int")
        elif cores is not None and not isinstance(cores, list):
            problems.append("cpu.cores not list")
    for group_name, fields in (("mem", ("pct", "level", "app", "wired", "compressed",
                                        "swap_used", "swap_total")),
                               ("disk", ("r", "w", "rops", "wops", "free", "total")),
                               ("net", ("rx", "tx", "rpk", "tpk"))):
        grp = obj.get(group_name)
        if not isinstance(grp, dict):
            continue
        for field in fields:
            val = grp.get(field)
            if val is not None and type(val) is not int:
                problems.append("%s.%s=%r not int" % (group_name, field, val))
    net = obj.get("net")
    if isinstance(net, dict) and net.get("if") is not None and type(net.get("if")) is not str:
        problems.append("net.if not str")
    return problems


def _range_problems(obj):
    problems = []
    cpu = obj.get("cpu") or {}
    total = cpu.get("total")
    if total is not None:
        if not (0 <= total <= 100):
            problems.append("cpu.total=%r out of range" % (total,))
        if abs(total * 10 - round(total * 10)) > 1e-9:
            problems.append("cpu.total=%r has >1 decimal" % (total,))
    for v in cpu.get("cores") or []:
        if not (0 <= v <= 100):
            problems.append("core %r out of range" % (v,))
    mem = obj.get("mem") or {}
    for field, lo, hi in (("pct", 0, 100), ("level", 0, 2), ("app", 0, FS.BYTES_MAX),
                          ("wired", 0, FS.BYTES_MAX), ("compressed", 0, FS.BYTES_MAX),
                          ("swap_used", 0, FS.BYTES_MAX), ("swap_total", 0, FS.BYTES_MAX)):
        val = mem.get(field)
        if val is not None and not (lo <= val <= hi):
            problems.append("mem.%s=%r out of range" % (field, val))
    disk = obj.get("disk") or {}
    for field, lo, hi in (("r", 0, FS.DISK_RATE_MAX), ("w", 0, FS.DISK_RATE_MAX),
                          ("rops", 0, FS.DISK_OPS_MAX), ("wops", 0, FS.DISK_OPS_MAX),
                          ("free", 0, FS.BYTES_MAX), ("total", 0, FS.BYTES_MAX)):
        val = disk.get(field)
        if val is not None and not (lo <= val <= hi):
            problems.append("disk.%s=%r out of range" % (field, val))
    net = obj.get("net") or {}
    for field, lo, hi in (("rx", 0, FS.NET_RATE_MAX), ("tx", 0, FS.NET_RATE_MAX),
                          ("rpk", 0, FS.NET_PKT_MAX), ("tpk", 0, FS.NET_PKT_MAX)):
        val = net.get(field)
        if val is not None and not (lo <= val <= hi):
            problems.append("net.%s=%r out of range" % (field, val))
    ifname = net.get("if")
    if ifname is not None:
        if not isinstance(ifname, str) or not (1 <= len(ifname) <= FS.NET_IF_MAX) \
                or any(ord(ch) >= 128 for ch in ifname):
            problems.append("net.if=%r invalid" % (ifname,))
    return problems


def test_cli_print_schema(ck):
    proc = subprocess.run([sys.executable, COLLECTOR_PATH, "--print", "--samples", "3",
                           "--interval", "1.0"],
                          capture_output=True, text=True, timeout=25, env=_child_env())
    ck.eq("cli --print: exit 0", proc.returncode, 0)
    ck.eq("cli --print: stderr empty", proc.stderr, "")
    lines = [l for l in proc.stdout.splitlines() if l]
    ck.eq("cli --print: three JSON lines on stdout", len(lines), 3)
    if len(lines) != 3:
        return

    objs = []
    all_int_problems = []
    all_range_problems = []
    all_fs_problems = []
    all_self_problems = []
    for idx, line in enumerate(lines):
        raw = line.encode("utf-8")
        fs_errs = FS.validate_strict_payload(raw)
        self_errs = collector.validate_payload(raw)
        if fs_errs:
            all_fs_problems.append((idx, fs_errs))
        if self_errs:
            all_self_problems.append((idx, self_errs))
        ck.check("cli --print: sample %d <= 1024 bytes" % idx, len(raw) <= 1024, "len=%d" % len(raw))
        ck.check("cli --print: sample %d has no trailing whitespace" % idx, line == line.strip())
        try:
            obj = json.loads(line)
        except ValueError as exc:
            ck.check("cli --print: sample %d parses as JSON" % idx, False, str(exc))
            continue
        objs.append(obj)
        ck.eq("cli --print: sample %d top-level key order" % idx,
              list(obj.keys()), ["v", "ts", "seq", "cpu", "mem", "disk", "net"])
        ck.eq("cli --print: sample %d v == 1" % idx, obj.get("v"), 1)
        ck.check("cli --print: sample %d ts int > 0" % idx,
                 type(obj.get("ts")) is int and obj["ts"] > 0, repr(obj.get("ts")))
        ck.eq("cli --print: sample %d seq" % idx, obj.get("seq"), idx)
        for group in ("cpu", "mem", "disk", "net"):
            grp = obj.get(group)
            ck.check("cli --print: sample %d %s group is an object" % (idx, group),
                     isinstance(grp, dict), repr(grp))
            if isinstance(grp, dict):
                ck.eq("cli --print: sample %d %s field set" % (idx, group),
                      sorted(grp.keys()), EXPECTED_FIELDS[group])
        all_int_problems.extend((idx, p) for p in _int_field_problems(obj))
        all_range_problems.extend((idx, p) for p in _range_problems(obj))

    ck.eq("cli --print: every line strict-valid (fake_sender.validate_strict_payload)",
          all_fs_problems, [])
    ck.eq("cli --print: every line passes collector.validate_payload", all_self_problems, [])
    ck.eq("cli --print: every int field is a real int (no float/bool)", all_int_problems, [])
    ck.eq("cli --print: every value inside protocol ranges", all_range_problems, [])

    if len(objs) == 3:
        ck.check("cli --print: cpu.total present (measured, not None) on all samples",
                 all(isinstance(o["cpu"], dict) and o["cpu"].get("total") is not None for o in objs),
                 repr([o.get("cpu") for o in objs]))
        expected_cores = os.cpu_count()
        ck.check("cli --print: cpu.cores per logical core (%s on this host)" % expected_cores,
                 all(isinstance(o["cpu"], dict) and isinstance(o["cpu"].get("cores"), list)
                     and len(o["cpu"]["cores"]) == expected_cores for o in objs),
                 repr([o.get("cpu", {}).get("cores") for o in objs]))
        ck.eq("cli --print: cpu.cores length is 10 on this Mac", expected_cores, 10)
        ck.check("cli --print: every mem field present on all samples",
                 all(all(o["mem"].get(f) is not None for f in EXPECTED_FIELDS["mem"]) for o in objs),
                 repr([o.get("mem") for o in objs]))
        ck.check("cli --print: disk.free and disk.total present, 0 < free <= total",
                 all(isinstance(o["disk"], dict) and isinstance(o["disk"].get("free"), int)
                     and isinstance(o["disk"].get("total"), int)
                     and 0 < o["disk"]["free"] <= o["disk"]["total"] for o in objs),
                 repr([o.get("disk") for o in objs]))
        ck.check("cli --print: disk rate/ops fields are ints when present",
                 all(all(o["disk"].get(f) is None or type(o["disk"].get(f)) is int
                         for f in ("r", "w", "rops", "wops")) for o in objs),
                 repr([o.get("disk") for o in objs]))
        expected_if = _default_route_if()
        if expected_if:
            ck.check("cli --print: net.if is the default-route interface (%s)" % expected_if,
                     all(isinstance(o["net"], dict) and o["net"].get("if") == expected_if for o in objs),
                     repr([o.get("net", {}).get("if") for o in objs]))
        else:
            ck.check("cli --print: net.if is a 1..15 char ASCII name",
                     all(isinstance(o["net"], dict) and isinstance(o["net"].get("if"), str)
                         and 1 <= len(o["net"]["if"]) <= 15 for o in objs),
                     repr([o.get("net", {}).get("if") for o in objs]))
        ck.check("cli --print: ts increases between samples",
                 all(objs[i]["ts"] <= objs[i + 1]["ts"] for i in range(len(objs) - 1)),
                 repr([o["ts"] for o in objs]))


def test_cli_broken_pipe(ck):
    proc = subprocess.Popen([sys.executable, COLLECTOR_PATH, "--print", "--samples", "3",
                             "--interval", "0.3"],
                            stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                            text=True, env=_child_env())
    first = proc.stdout.readline()
    proc.stdout.close()
    try:
        rc = proc.wait(timeout=20)
    except subprocess.TimeoutExpired:
        proc.kill()
        proc.wait()
        proc.stderr.close()
        ck.check("cli broken pipe: collector exits after reader closes stdout", False, "timeout")
        return
    err = proc.stderr.read()
    proc.stderr.close()
    ck.eq("cli broken pipe: exit 0", rc, 0)
    ck.check("cli broken pipe: no Traceback on stderr", "Traceback" not in err, err[:400])
    ck.check("cli broken pipe: no BrokenPipe on stderr", "BrokenPipe" not in err, err[:400])
    ck.check("cli broken pipe: no 'Exception ignored' on stderr",
             "Exception ignored" not in err, err[:400])
    ok_json = False
    try:
        obj = json.loads(first)
        ok_json = isinstance(obj, dict) and obj.get("v") == 1
    except ValueError:
        pass
    ck.check("cli broken pipe: first stdout line is valid JSON", ok_json, repr(first[:200]))


def test_live_default_route(ck):
    net = collector.NetSampler()
    try:
        ifaces = net.read_interfaces() or []
        raw = net._sysctl.raw([collector.CTL_NET, collector.PF_ROUTE, 0, collector.AF_INET,
                               collector.NET_RT_DUMP, 0], 16384)
    except Exception as exc:  # pragma: no cover - platform dependent
        ck.check("live: route dump readable", False, repr(exc))
        return
    expected_if = _default_route_if()
    if expected_if is None:
        ck.check("live: default route interface discoverable", False, "route -n get default failed")
        return
    expected_entry = [e for e in ifaces if e["name"] == expected_if]
    ck.check("live: default-route interface present in IFMIB entries",
             len(expected_entry) == 1, repr(expected_if))
    route_index = collector.parse_default_route(raw)
    ck.eq("live: parse_default_route finds the index of %s" % expected_if,
          route_index, expected_entry[0]["index"] if expected_entry else None)
    selected = collector.select_primary_interface(route_index, ifaces)
    ck.check("live: select_primary_interface picks %s" % expected_if,
             selected is not None and selected["name"] == expected_if,
             repr(selected and selected["name"]))
    if selected is not None:
        rx, tx, rpk, tpk = selected["counters"]
        ck.check("live: IFMIB counters are non-negative 64-bit ints",
                 all(type(v) is int and v >= 0 for v in (rx, tx, rpk, tpk)), repr(selected["counters"]))


def test_loopback_end_to_end(ck):
    records = []
    state = FS.MockState(on_record=records.append)
    server, state, url = FS.start_mock_server(state=state)
    try:
        proc = subprocess.run([sys.executable, COLLECTOR_PATH, "--url", url,
                               "--samples", "3", "--interval", "1.0"],
                              capture_output=True, text=True, timeout=25, env=_child_env())
    finally:
        FS.stop_mock_server(server)

    ck.eq("e2e loopback: collector exit 0", proc.returncode, 0)
    ck.eq("e2e loopback: collector stdout empty", proc.stdout, "")
    ck.eq("e2e loopback: mock recorded three POSTs", len(records), 3)
    ck.eq("e2e loopback: all three accepted with 200",
          [r["status"] for r in records], [200, 200, 200])
    ck.eq("e2e loopback: seq 0,1,2", [r["seq"] for r in records], [0, 1, 2])
    ck.eq("e2e loopback: mock counters", (state.requests, state.accepted, state.rejected), (3, 3, 0))

    body_problems = []
    for r in records:
        raw = r["raw"].encode("utf-8")
        errs = FS.validate_strict_payload(raw)
        if errs:
            body_problems.append((r["seq"], "strict", errs))
        if len(raw) > 1024:
            body_problems.append((r["seq"], "size", len(raw)))
        if r["bytes"] != len(raw):
            body_problems.append((r["seq"], "byte count", (r["bytes"], len(raw))))
        if FS.validate_strict_payload(raw) == [] and json.loads(raw).get("seq") != r["seq"]:
            body_problems.append((r["seq"], "seq mismatch", r["seq"]))
    ck.eq("e2e loopback: every raw body strict-valid, <= 1024 bytes, byte count matches",
          body_problems, [])
    ck.eq("e2e loopback: stderr is only the one 'board online' line",
          proc.stderr.splitlines(), ["board online"])

    now_ms = state.last_seen_ms
    cpu_series = state.history.get_series(now_ms, "cpu.total", n=1)
    mem_series = state.history.get_series(now_ms, "mem.pct", n=1)
    ck.check("e2e loopback: history slot holds non-None cpu.total",
             cpu_series and cpu_series[0] is not None, repr(cpu_series))
    ck.check("e2e loopback: history slot holds non-None mem.pct",
             mem_series and mem_series[0] is not None, repr(mem_series))

    # unreachable loopback port: failures reported on stderr, exit 1, no traceback
    proc = subprocess.run([sys.executable, COLLECTOR_PATH,
                           "--url", "http://127.0.0.1:1/metrics",
                           "--samples", "2", "--interval", "0.5", "--timeout", "0.2"],
                          capture_output=True, text=True, timeout=20, env=_child_env())
    ck.eq("e2e unreachable: collector exit 1", proc.returncode, 1)
    ck.eq("e2e unreachable: stdout empty", proc.stdout, "")
    ck.check("e2e unreachable: no traceback on stderr", "Traceback" not in proc.stderr,
             proc.stderr[:400])
    lines = proc.stderr.splitlines()
    failed = [l for l in lines if l.startswith("POST failed seq=")]
    ck.eq("e2e unreachable: two POST failed lines", len(failed), 2)
    ck.check("e2e unreachable: failure lines carry seq 0 and 1",
             any(l.startswith("POST failed seq=0 ") for l in failed)
             and any(l.startswith("POST failed seq=1 ") for l in failed), repr(lines))
    ck.check("e2e unreachable: no 'board online' when never accepted",
             "board online" not in proc.stderr, repr(lines))


# ---------------------------------------------------------------------------
# main
# ---------------------------------------------------------------------------

SECTIONS = (
    ("rate guards", test_rate_tracker),
    ("cpu tick logic", test_cpu_ticks),
    ("cpu sampler guards", test_cpu_sampler),
    ("sanitizer and payloads", test_sanitize_and_payload),
    ("net sampler / interface change", test_net_sampler),
    ("default-route parse", test_parse_default_route),
    ("disk sampler", test_disk_sampler),
    ("post_once", test_post_once),
    ("post_once .local IPv4 path", test_post_local_ipv4),
    ("SenderState", test_sender_state),
    ("run loop with injected fakes", test_run_loop),
    ("CLI --print schema", test_cli_print_schema),
    ("CLI broken pipe", test_cli_broken_pipe),
    ("live default route", test_live_default_route),
    ("loopback HTTP end-to-end", test_loopback_end_to_end),
)


def main():
    t0 = time.monotonic()
    ck = Checks()
    for name, fn in SECTIONS:
        before_p, before_f = ck.passed, ck.failed
        try:
            fn(ck)
        except Exception as exc:  # a crash in one section is a failure, keep going
            ck.check("section %r raised" % name, False, "%s: %s" % (type(exc).__name__, exc))
        print("section %-32s %3d passed, %d failed" % (
            name, ck.passed - before_p, ck.failed - before_f), flush=True)
    elapsed = time.monotonic() - t0
    print("collector tests: %d passed, %d failed, %d checks in %.1f s" % (
        ck.passed, ck.failed, ck.passed + ck.failed, elapsed))
    if ck.failures:
        print("failures:")
        for name, detail in ck.failures:
            print("  - %s%s" % (name, (": " + detail) if detail else ""))
    return 0 if ck.failed == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
