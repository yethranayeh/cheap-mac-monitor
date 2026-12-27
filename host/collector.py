#!/usr/bin/env python3
"""macOS metrics host collector for cheap-mac-monitor (wire contract v1).

Samples CPU, memory, disk I/O, disk space and network counters at ~1 Hz
using only the Python standard library and ctypes (Mach, sysctl, IOKit,
CoreFoundation, libc). No subprocesses are spawned and nothing needs root.

Samples are printed as compact JSON lines to stdout (--print, the default)
or POSTed to a display board (--url). See --help for modes, rate rules and
exit status.

Reusable pieces for tests:
    RateTracker            monotonic counter-to-rate tracker with gap guards
    SenderState            wrap-safe online/offline bookkeeping (injected clock)
    build_payload          ordered v1 sample object from groups
    sanitize_payload       clamp and type-normalize a v1 sample object
    encode_payload         compact UTF-8 JSON body, at most 1024 bytes
    validate_payload       strict sender-side validation, returns error list
    post_once              one fresh HTTP POST, returns a result dict
    MetricsCollector       live sampler; sample(now) returns the four groups
    collect_samples        generator of sanitized samples without network
"""

import argparse
import ctypes
import errno
import http.client
import json
import math
import os
import plistlib
import socket
import struct
import sys
import time
from ctypes import (POINTER, byref, c_char_p, c_int, c_int32, c_long, c_size_t,
                    c_ubyte, c_uint, c_uint32, c_uint64, c_void_p)
from urllib.parse import urlparse

# ---------------------------------------------------------------------------
# Wire contract constants (v1)
# ---------------------------------------------------------------------------

PROTOCOL_VERSION = 1
MAX_BODY = 1024
CORES_MAX = 32
BYTES_MAX = 2 ** 53
DISK_RATE_MAX = 10 ** 12
DISK_OPS_MAX = 10 ** 9
NET_RATE_MAX = 10 ** 12
NET_PKT_MAX = 10 ** 9
NET_IF_MAX = 15
OFFLINE_MS = 3000
MIN_RATE_INTERVAL = 0.5
MAX_RATE_INTERVAL = 3.0
DEFAULT_INTERVAL = 1.0
DEFAULT_TIMEOUT = 0.8

ALLOWED_TOP_KEYS = ("v", "ts", "seq", "cpu", "mem", "disk", "net")
GROUP_KEYS = {
    "cpu": ("total", "cores"),
    "mem": ("pct", "level", "app", "wired", "compressed", "swap_used", "swap_total"),
    "disk": ("r", "w", "rops", "wops", "free", "total"),
    "net": ("if", "rx", "tx", "rpk", "tpk"),
}

# Mach / BSD / IOKit constants (from the system SDK headers).
KERN_SUCCESS = 0
PROCESSOR_CPU_LOAD_INFO = 2
CPU_STATE_MAX = 4
HOST_VM_INFO64 = 4
HOST_VM_INFO64_COUNT = 40
VM_STATISTICS64_SIZE = 160
CTL_NET = 4
PF_ROUTE = 17
PF_LINK = 18
AF_INET = 2
NET_RT_DUMP = 1
RTM_GET = 4
RTF_IFSCOPE = 0x1000000
IFF_UP = 0x1
IFF_RUNNING = 0x40
IFT_ETHER = 6
NETLINK_GENERIC = 0
IFMIB_SYSTEM = 1
IFMIB_IFDATA = 2
IFMIB_IFCOUNT = 1
IFDATA_GENERAL = 1
RT_MSG_HDR_LEN = 92
IFMIB_NAME_OFF = 0
IFMIB_FLAGS_OFF = 20
IFMIB_DATA_OFF = 52
IFD_IF_TYPE_OFF = 0
IFD_IPACKETS_OFF = 24
IFD_OPACKETS_OFF = 40
IFD_IBYTES_OFF = 64
IFD_OBYTES_OFF = 72
PRESSURE_LEVEL_MAP = {1: 0, 2: 1, 4: 2}
CF_PROPERTY_LIST_XML = 100
CF_STRING_ENCODING_UTF8 = 0x08000100
U32_MASK = 0xFFFFFFFF


class VmStatistics64(ctypes.Structure):
    """struct vm_statistics64 (macOS, 64-bit)."""

    _fields_ = [
        ("free_count", c_uint32),
        ("active_count", c_uint32),
        ("inactive_count", c_uint32),
        ("wire_count", c_uint32),
        ("zero_fill_count", c_uint64),
        ("reactivations", c_uint64),
        ("pageins", c_uint64),
        ("pageouts", c_uint64),
        ("faults", c_uint64),
        ("cow_faults", c_uint64),
        ("lookups", c_uint64),
        ("hits", c_uint64),
        ("purges", c_uint64),
        ("purgeable_count", c_uint32),
        ("speculative_count", c_uint32),
        ("decompressions", c_uint64),
        ("compressions", c_uint64),
        ("swapins", c_uint64),
        ("swapouts", c_uint64),
        ("compressor_page_count", c_uint32),
        ("throttled_count", c_uint32),
        ("external_page_count", c_uint32),
        ("internal_page_count", c_uint32),
        ("total_uncompressed_pages_in_compressor", c_uint64),
        ("swapped_count", c_uint64),
    ]


# ---------------------------------------------------------------------------
# Small helpers
# ---------------------------------------------------------------------------

def _load_library(path):
    try:
        return ctypes.CDLL(path, use_errno=True)
    except OSError:
        return None


_mach_lib = None
_mach_loaded = False


def _mach():
    """Load and configure libSystem symbols for the Mach host calls."""
    global _mach_lib, _mach_loaded
    if _mach_loaded:
        return _mach_lib
    _mach_loaded = True
    lib = _load_library("/usr/lib/libSystem.B.dylib")
    if lib is None:
        return None
    try:
        lib.mach_host_self.restype = c_uint32
        lib.mach_host_self.argtypes = []
        lib.host_processor_info.restype = c_int32
        lib.host_processor_info.argtypes = [
            c_uint32, c_int32, POINTER(c_uint32), POINTER(c_void_p), POINTER(c_uint32)]
        lib.host_statistics64.restype = c_int32
        lib.host_statistics64.argtypes = [c_uint32, c_int32, c_void_p, POINTER(c_uint32)]
        lib.mach_vm_deallocate.restype = c_int32
        lib.mach_vm_deallocate.argtypes = [c_uint32, c_uint64, c_uint64]
        try:
            lib.mach_task_self.restype = c_uint32
            lib.mach_task_self.argtypes = []
        except AttributeError:
            pass
    except AttributeError:
        _mach_lib = None
        return None
    _mach_lib = lib
    return _mach_lib


def _task_self(lib):
    try:
        return lib.mach_task_self()
    except AttributeError:
        return c_uint32.in_dll(lib, "mach_task_self_").value


class _Sysctl:
    """Thin ctypes wrapper around sysctl(3) / sysctlbyname(3)."""

    def __init__(self):
        self._lib = _load_library("/usr/lib/libSystem.B.dylib")
        if self._lib is not None:
            try:
                self._lib.sysctl.restype = c_int
                self._lib.sysctl.argtypes = [
                    POINTER(c_int), c_uint, c_void_p, POINTER(c_size_t), c_void_p, c_size_t]
                self._lib.sysctlbyname.restype = c_int
                self._lib.sysctlbyname.argtypes = [
                    c_char_p, c_void_p, POINTER(c_size_t), c_void_p, c_size_t]
            except AttributeError:
                self._lib = None

    def raw(self, mib, bufsize=4096):
        """Return raw bytes for a MIB, or None on any failure."""
        lib = self._lib
        if lib is None:
            return None
        mib_arr = (c_int * len(mib))(*mib)
        size = max(1, int(bufsize))
        for _ in range(4):
            buf = ctypes.create_string_buffer(size)
            sz = c_size_t(size)
            rc = lib.sysctl(mib_arr, len(mib), buf, byref(sz), None, 0)
            if rc == 0:
                return buf.raw[:sz.value]
            if ctypes.get_errno() == errno.ENOMEM and size < (8 << 20):
                size *= 4
                continue
            return None
        return None

    def by_name(self, name, bufsize=256):
        """Return raw bytes for a sysctl name, or None on any failure."""
        lib = self._lib
        if lib is None:
            return None
        key = name.encode("ascii")
        size = max(1, int(bufsize))
        for _ in range(4):
            buf = ctypes.create_string_buffer(size)
            sz = c_size_t(size)
            rc = lib.sysctlbyname(key, buf, byref(sz), None, 0)
            if rc == 0:
                return buf.raw[:sz.value]
            if ctypes.get_errno() == errno.ENOMEM and size < (1 << 20):
                size *= 4
                continue
            return None
        return None

    def int_by_name(self, name):
        raw = self.by_name(name, 4)
        if raw is None or len(raw) < 4:
            return None
        return struct.unpack_from("<i", raw, 0)[0]


def _clamp_int(value, lo, hi):
    if type(value) is not int:
        return None
    if value < lo:
        return lo
    if value > hi:
        return hi
    return value


def _clamp_cpu_total(value):
    if type(value) is bool or type(value) not in (int, float):
        return None
    try:
        value = float(value)
    except OverflowError:
        # An int too large to be a float clamps by sign, like the receiver.
        return 100.0 if value > 0 else 0.0
    if not math.isfinite(value):
        return None
    if value < 0.0:
        value = 0.0
    if value > 100.0:
        value = 100.0
    return round(value, 1)


def clean_ifname(name):
    """Return a contract-valid interface name (1..15 ASCII chars) or None."""
    if not isinstance(name, str) or not name:
        return None
    if any(ord(ch) > 127 for ch in name):
        return None
    return name[:NET_IF_MAX]


def _rate_to_int(rates, index, hi):
    if rates is None or index >= len(rates):
        return None
    value = rates[index]
    if value is None:
        return None
    try:
        value = float(value)
    except (TypeError, ValueError):
        return None
    except OverflowError:
        # An int too large to be a float: positive clamps to hi, negative is
        # rejected like any other negative rate.
        return hi if value > 0 else None
    if not math.isfinite(value) or value < 0.0:
        return None
    return _clamp_int(int(round(value)), 0, hi)


# ---------------------------------------------------------------------------
# Rate hygiene
# ---------------------------------------------------------------------------

class RateTracker:
    """Turn cumulative counters into per-second rates with gap guards.

    update(now, counters) takes a monotonic time in seconds and a sequence of
    cumulative non-negative counters (or None when the reading failed) and
    returns a tuple of rates parallel to counters, or None when counters is
    None. Rate entries are None when no valid measurement exists:

      * the first reading only sets the baseline;
      * an interval shorter than min_interval keeps the old baseline and
        yields None rates;
      * an interval longer than max_interval resets the baseline and yields
        None rates (the next sample measures again);
      * a negative delta means the counters reset: baseline is replaced and
        all rates for that sample are None;
      * a zero delta over a valid interval is a measured 0.0, not None.
    """

    def __init__(self, min_interval=MIN_RATE_INTERVAL, max_interval=MAX_RATE_INTERVAL):
        self.min_interval = float(min_interval)
        self.max_interval = float(max_interval)
        self._time = None
        self._counters = None

    def reset(self):
        self._time = None
        self._counters = None

    def update(self, now, counters):
        if counters is None:
            self.reset()
            return None
        try:
            vals = tuple(counters)
        except TypeError:
            self.reset()
            return None
        n = len(vals)
        none_rates = (None,) * n
        if n == 0:
            self.reset()
            return none_rates
        if self._counters is None or self._time is None or len(self._counters) != n:
            self._time = now
            self._counters = vals
            return none_rates
        dt = now - self._time
        if not isinstance(dt, (int, float)) or not math.isfinite(dt) or dt <= 0:
            self._time = now
            self._counters = vals
            return none_rates
        if dt < self.min_interval:
            return none_rates
        if dt > self.max_interval:
            self._time = now
            self._counters = vals
            return none_rates
        deltas = []
        for cur, prev in zip(vals, self._counters):
            if cur is None or prev is None or type(cur) is bool or type(prev) is bool:
                self._time = now
                self._counters = vals
                return none_rates
            try:
                delta = cur - prev
            except TypeError:
                self._time = now
                self._counters = vals
                return none_rates
            if delta < 0:
                self._time = now
                self._counters = vals
                return none_rates
            deltas.append(delta)
        self._time = now
        self._counters = vals
        return tuple(delta / dt for delta in deltas)


# ---------------------------------------------------------------------------
# Payload assembly, clamping, encoding and validation
# ---------------------------------------------------------------------------

def _sanitize_cpu(group):
    if not isinstance(group, dict):
        return None
    total = _clamp_cpu_total(group.get("total"))
    cores = None
    raw_cores = group.get("cores")
    if isinstance(raw_cores, (list, tuple)) and raw_cores:
        vals = []
        for item in raw_cores[:CORES_MAX]:
            value = _clamp_int(item, 0, 100)
            if value is not None:
                vals.append(value)
        if vals:
            cores = vals
    if total is None and cores is None:
        return None
    return {"total": total, "cores": cores}


def _sanitize_mem(group):
    if not isinstance(group, dict):
        return None
    out = {
        "pct": _clamp_int(group.get("pct"), 0, 100),
        "level": _clamp_int(group.get("level"), 0, 2),
        "app": _clamp_int(group.get("app"), 0, BYTES_MAX),
        "wired": _clamp_int(group.get("wired"), 0, BYTES_MAX),
        "compressed": _clamp_int(group.get("compressed"), 0, BYTES_MAX),
        "swap_used": _clamp_int(group.get("swap_used"), 0, BYTES_MAX),
        "swap_total": _clamp_int(group.get("swap_total"), 0, BYTES_MAX),
    }
    return out if any(v is not None for v in out.values()) else None


def _sanitize_disk(group):
    if not isinstance(group, dict):
        return None
    out = {
        "r": _clamp_int(group.get("r"), 0, DISK_RATE_MAX),
        "w": _clamp_int(group.get("w"), 0, DISK_RATE_MAX),
        "rops": _clamp_int(group.get("rops"), 0, DISK_OPS_MAX),
        "wops": _clamp_int(group.get("wops"), 0, DISK_OPS_MAX),
        "free": _clamp_int(group.get("free"), 0, BYTES_MAX),
        "total": _clamp_int(group.get("total"), 0, BYTES_MAX),
    }
    return out if any(v is not None for v in out.values()) else None


def _sanitize_net(group):
    if not isinstance(group, dict):
        return None
    out = {
        "if": clean_ifname(group.get("if")),
        "rx": _clamp_int(group.get("rx"), 0, NET_RATE_MAX),
        "tx": _clamp_int(group.get("tx"), 0, NET_RATE_MAX),
        "rpk": _clamp_int(group.get("rpk"), 0, NET_PKT_MAX),
        "tpk": _clamp_int(group.get("tpk"), 0, NET_PKT_MAX),
    }
    return out if any(v is not None for v in out.values()) else None


def sanitize_payload(obj):
    """Return a new v1 sample object with keys in protocol order and clamped values."""
    if not isinstance(obj, dict):
        obj = {}
    out = {"v": PROTOCOL_VERSION}
    ts = obj.get("ts")
    if type(ts) is int and ts >= 0:
        out["ts"] = ts
    seq = obj.get("seq")
    if type(seq) is int and seq >= 0:
        out["seq"] = seq
    out["cpu"] = _sanitize_cpu(obj.get("cpu"))
    out["mem"] = _sanitize_mem(obj.get("mem"))
    out["disk"] = _sanitize_disk(obj.get("disk"))
    out["net"] = _sanitize_net(obj.get("net"))
    return out


def build_payload(seq, ts_ms, groups):
    """Assemble and sanitize one v1 sample. `groups` maps cpu/mem/disk/net to dicts or None."""
    obj = {"v": PROTOCOL_VERSION, "ts": int(ts_ms), "seq": int(seq)}
    if isinstance(groups, dict):
        for key in ("cpu", "mem", "disk", "net"):
            obj[key] = groups.get(key)
    else:
        for key in ("cpu", "mem", "disk", "net"):
            obj[key] = None
    return sanitize_payload(obj)


def encode_payload(obj):
    """Compact UTF-8 JSON body, at most MAX_BODY bytes. Raises ValueError otherwise."""
    body = json.dumps(obj, separators=(",", ":"), allow_nan=False).encode("utf-8")
    if len(body) > MAX_BODY:
        raise ValueError("payload %d bytes exceeds %d" % (len(body), MAX_BODY))
    return body


def _reject_json_constant(token):
    raise ValueError("invalid JSON constant %s" % token)


def validate_payload(raw):
    """Strict sender-side validation of an encoded payload. Returns a list of errors."""
    errs = []
    if not isinstance(raw, (bytes, bytearray)):
        return ["payload must be bytes"]
    if len(raw) > MAX_BODY:
        errs.append("payload %d bytes exceeds %d" % (len(raw), MAX_BODY))
    try:
        text = bytes(raw).decode("utf-8")
    except UnicodeDecodeError:
        return ["payload is not valid UTF-8"]
    try:
        obj = json.loads(text, parse_constant=_reject_json_constant)
    except (ValueError, RecursionError):
        return ["payload is not valid JSON"]
    if not isinstance(obj, dict):
        return ["top-level must be an object"]
    try:
        compact = json.dumps(obj, separators=(",", ":"), allow_nan=False)
    except ValueError:
        return ["payload contains non-finite numbers"]
    if compact != text:
        errs.append("payload is not compact JSON")
    extra = set(obj) - set(ALLOWED_TOP_KEYS)
    if extra:
        errs.append("unknown top-level keys: %s" % sorted(extra))
    if type(obj.get("v")) is not int or obj["v"] != PROTOCOL_VERSION:
        errs.append("v must be integer 1")
    if "ts" in obj and (type(obj["ts"]) is not int or obj["ts"] < 0):
        errs.append("ts must be int >= 0")
    if "seq" in obj and (type(obj["seq"]) is not int or obj["seq"] < 0):
        errs.append("seq must be int >= 0")

    def check_int(group_name, group, field, lo, hi):
        if field not in group:
            return
        val = group[field]
        if val is None:
            return
        if type(val) is not int:
            errs.append("%s.%s must be an integer" % (group_name, field))
            return
        if not (lo <= val <= hi):
            errs.append("%s.%s=%s out of range %s..%s" % (group_name, field, val, lo, hi))

    def check_group(name):
        if name not in obj or obj[name] is None:
            return None
        grp = obj[name]
        if not isinstance(grp, dict):
            errs.append("%s must be an object" % name)
            return None
        extra_keys = set(grp) - set(GROUP_KEYS[name])
        if extra_keys:
            errs.append("%s has unknown keys %s" % (name, sorted(extra_keys)))
        return grp

    cpu = check_group("cpu")
    if cpu is not None:
        total = cpu.get("total")
        if total is not None:
            if type(total) is bool or type(total) not in (int, float) or not math.isfinite(total):
                errs.append("cpu.total must be a number")
            elif not (0 <= total <= 100):
                errs.append("cpu.total=%s out of range 0..100" % total)
            elif abs(total * 10 - round(total * 10)) > 1e-9:
                errs.append("cpu.total=%s has more than 1 decimal" % total)
        cores = cpu.get("cores")
        if cores is not None:
            if not isinstance(cores, list):
                errs.append("cpu.cores must be an array")
            else:
                if len(cores) > CORES_MAX:
                    errs.append("cpu.cores has %d entries (>32)" % len(cores))
                if len(cores) == 0:
                    errs.append("cpu.cores must not be empty")
                for idx, val in enumerate(cores):
                    if type(val) is not int:
                        errs.append("cpu.cores[%d] must be an integer" % idx)
                    elif not (0 <= val <= 100):
                        errs.append("cpu.cores[%d]=%s out of range 0..100" % (idx, val))

    mem = check_group("mem")
    if mem is not None:
        check_int("mem", mem, "pct", 0, 100)
        check_int("mem", mem, "level", 0, 2)
        for field in ("app", "wired", "compressed", "swap_used", "swap_total"):
            check_int("mem", mem, field, 0, BYTES_MAX)

    disk = check_group("disk")
    if disk is not None:
        check_int("disk", disk, "r", 0, DISK_RATE_MAX)
        check_int("disk", disk, "w", 0, DISK_RATE_MAX)
        check_int("disk", disk, "rops", 0, DISK_OPS_MAX)
        check_int("disk", disk, "wops", 0, DISK_OPS_MAX)
        check_int("disk", disk, "free", 0, BYTES_MAX)
        check_int("disk", disk, "total", 0, BYTES_MAX)

    net = check_group("net")
    if net is not None:
        ifname = net.get("if")
        if ifname is not None:
            if type(ifname) is not str:
                errs.append("net.if must be a string")
            elif not (1 <= len(ifname) <= NET_IF_MAX):
                errs.append("net.if length %d not in 1..15" % len(ifname))
            elif any(ord(ch) >= 128 for ch in ifname):
                errs.append("net.if must be ASCII")
        check_int("net", net, "rx", 0, NET_RATE_MAX)
        check_int("net", net, "tx", 0, NET_RATE_MAX)
        check_int("net", net, "rpk", 0, NET_PKT_MAX)
        check_int("net", net, "tpk", 0, NET_PKT_MAX)
    return errs


# ---------------------------------------------------------------------------
# CPU sampler (Mach host_processor_info)
# ---------------------------------------------------------------------------

def cpu_usage(prev, cur):
    """Compute {"total": float, "cores": [int]} from two tick snapshots.

    Each snapshot is a sequence of per-core (user, system, idle, nice) 32-bit
    tick tuples. Deltas are computed modulo 2^32. Returns None when the core
    counts differ or are empty.
    """
    if not prev or not cur or len(prev) != len(cur):
        return None
    core_pcts = []
    total_active = 0
    total_all = 0
    for p, c in zip(prev, cur):
        du = (c[0] - p[0]) & U32_MASK
        ds = (c[1] - p[1]) & U32_MASK
        di = (c[2] - p[2]) & U32_MASK
        dn = (c[3] - p[3]) & U32_MASK
        active = du + ds + dn
        all_ticks = active + di
        total_active += active
        total_all += all_ticks
        pct = (100.0 * active / all_ticks) if all_ticks > 0 else 0.0
        core_pcts.append(_clamp_int(int(round(pct)), 0, 100))
    total = (100.0 * total_active / total_all) if total_all > 0 else 0.0
    total = _clamp_cpu_total(total)
    return {"total": total, "cores": core_pcts[:CORES_MAX]}


class CpuSampler:
    def __init__(self, mach=None, min_interval=MIN_RATE_INTERVAL, max_interval=MAX_RATE_INTERVAL):
        self._mach = mach if mach is not None else _mach()
        self.min_interval = float(min_interval)
        self.max_interval = float(max_interval)
        self._prev = None
        self._prev_time = None

    def read(self):
        lib = self._mach
        if lib is None:
            return None
        arr = c_void_p()
        ncpu = c_uint32(0)
        count = c_uint32(0)
        try:
            host = lib.mach_host_self()
            kr = lib.host_processor_info(host, PROCESSOR_CPU_LOAD_INFO,
                                         byref(ncpu), byref(arr), byref(count))
            if kr != KERN_SUCCESS or not arr.value or ncpu.value == 0 or count.value < CPU_STATE_MAX:
                return None
            per_cpu = min(int(ncpu.value), int(count.value) // CPU_STATE_MAX)
            buf = ctypes.cast(arr, POINTER(c_uint32))
            ticks = []
            try:
                for i in range(per_cpu):
                    base = i * CPU_STATE_MAX
                    ticks.append((int(buf[base]), int(buf[base + 1]),
                                  int(buf[base + 2]), int(buf[base + 3])))
            finally:
                try:
                    lib.mach_vm_deallocate(_task_self(lib), arr.value, int(count.value) * 4)
                except Exception:
                    pass
            return tuple(ticks)
        except Exception:
            return None

    def sample(self, now):
        cur = self.read()
        if cur is None:
            return None
        prev = self._prev
        prev_time = self._prev_time
        if prev is None or prev_time is None:
            self._prev = cur
            self._prev_time = now
            return None
        dt = now - prev_time
        if not math.isfinite(dt) or dt <= 0:
            self._prev = cur
            self._prev_time = now
            return None
        if dt < self.min_interval:
            return None
        if dt > self.max_interval or len(cur) != len(prev):
            self._prev = cur
            self._prev_time = now
            return None
        self._prev = cur
        self._prev_time = now
        return cpu_usage(prev, cur)


# ---------------------------------------------------------------------------
# Memory sampler (sysctl + host_statistics64)
# ---------------------------------------------------------------------------

class MemSampler:
    def __init__(self, sysctl=None, mach=None):
        self._sysctl = sysctl if sysctl is not None else _Sysctl()
        self._mach = mach if mach is not None else _mach()

    def _vm_stats(self):
        lib = self._mach
        if lib is None or ctypes.sizeof(VmStatistics64) != VM_STATISTICS64_SIZE:
            return None
        vm = VmStatistics64()
        count = c_uint32(HOST_VM_INFO64_COUNT)
        try:
            kr = lib.host_statistics64(lib.mach_host_self(), HOST_VM_INFO64,
                                       ctypes.byref(vm), byref(count))
        except Exception:
            return None
        if kr != KERN_SUCCESS:
            return None
        return vm

    def sample(self):
        out = {"pct": None, "level": None, "app": None, "wired": None,
               "compressed": None, "swap_used": None, "swap_total": None}
        try:
            raw_level = self._sysctl.int_by_name("kern.memorystatus_vm_pressure_level")
            out["level"] = PRESSURE_LEVEL_MAP.get(raw_level)
        except Exception:
            out["level"] = None
        try:
            free_level = self._sysctl.int_by_name("kern.memorystatus_level")
            if free_level is not None:
                out["pct"] = _clamp_int(100 - free_level, 0, 100)
        except Exception:
            out["pct"] = None
        try:
            vm = self._vm_stats()
            page_size = self._sysctl.int_by_name("hw.pagesize")
            if vm is not None and page_size is not None and page_size > 0:
                pages_app = int(vm.internal_page_count) - int(vm.purgeable_count)
                out["app"] = _clamp_int(pages_app * int(page_size), 0, BYTES_MAX)
                out["wired"] = _clamp_int(int(vm.wire_count) * int(page_size), 0, BYTES_MAX)
                out["compressed"] = _clamp_int(int(vm.compressor_page_count) * int(page_size), 0, BYTES_MAX)
        except Exception:
            out["app"] = out["wired"] = out["compressed"] = None
        try:
            raw = self._sysctl.by_name("vm.swapusage", 32)
            if raw is not None and len(raw) >= 24:
                total, _avail, used = struct.unpack_from("<QQQ", raw, 0)
                out["swap_total"] = _clamp_int(int(total), 0, BYTES_MAX)
                out["swap_used"] = _clamp_int(int(used), 0, BYTES_MAX)
        except Exception:
            out["swap_used"] = out["swap_total"] = None
        if all(v is None for v in out.values()):
            return None
        return out


# ---------------------------------------------------------------------------
# Disk sampler (IOKit IOBlockStorageDriver + statvfs)
# ---------------------------------------------------------------------------

class _IOKit:
    def __init__(self):
        self._iokit = None
        self._cf = None
        iokit = _load_library("/System/Library/Frameworks/IOKit.framework/IOKit")
        cf = _load_library("/System/Library/Frameworks/CoreFoundation.framework/CoreFoundation")
        if iokit is None or cf is None:
            return
        try:
            iokit.IOServiceMatching.restype = c_void_p
            iokit.IOServiceMatching.argtypes = [c_char_p]
            iokit.IOServiceGetMatchingServices.restype = c_int32
            iokit.IOServiceGetMatchingServices.argtypes = [
                c_uint32, c_void_p, POINTER(c_uint32)]
            iokit.IOIteratorNext.restype = c_uint32
            iokit.IOIteratorNext.argtypes = [c_uint32]
            iokit.IOObjectRelease.restype = c_int32
            iokit.IOObjectRelease.argtypes = [c_uint32]
            iokit.IORegistryEntryCreateCFProperties.restype = c_int32
            iokit.IORegistryEntryCreateCFProperties.argtypes = [
                c_uint32, POINTER(c_void_p), c_void_p, c_uint32]
            iokit.IORegistryEntryGetParentEntry.restype = c_int32
            iokit.IORegistryEntryGetParentEntry.argtypes = [
                c_uint32, c_char_p, POINTER(c_uint32)]
            iokit.IORegistryEntryCreateCFProperty.restype = c_void_p
            iokit.IORegistryEntryCreateCFProperty.argtypes = [
                c_uint32, c_void_p, c_void_p, c_uint32]
            cf.CFPropertyListCreateData.restype = c_void_p
            cf.CFPropertyListCreateData.argtypes = [
                c_void_p, c_void_p, c_long, c_long, c_void_p]
            cf.CFDataGetLength.restype = c_long
            cf.CFDataGetLength.argtypes = [c_void_p]
            cf.CFDataGetBytePtr.restype = POINTER(c_ubyte)
            cf.CFDataGetBytePtr.argtypes = [c_void_p]
            cf.CFRelease.restype = None
            cf.CFRelease.argtypes = [c_void_p]
            cf.CFStringCreateWithCString.restype = c_void_p
            cf.CFStringCreateWithCString.argtypes = [c_void_p, c_char_p, c_uint32]
        except AttributeError:
            return
        self._iokit = iokit
        self._cf = cf

    def _cf_to_python(self, cfref):
        data_ref = self._cf.CFPropertyListCreateData(
            None, cfref, CF_PROPERTY_LIST_XML, 0, None)
        if not data_ref:
            return None
        try:
            length = int(self._cf.CFDataGetLength(data_ref))
            if length <= 0:
                raw = b""
            else:
                ptr = self._cf.CFDataGetBytePtr(data_ref)
                raw = ctypes.string_at(ptr, length)
        finally:
            self._cf.CFRelease(data_ref)
        try:
            return plistlib.loads(raw)
        except Exception:
            return None

    def _parent_product_name(self, service):
        parent = c_uint32(0)
        kr = self._iokit.IORegistryEntryGetParentEntry(service, b"IOService", byref(parent))
        if kr != KERN_SUCCESS or not parent.value:
            return None
        try:
            key = self._cf.CFStringCreateWithCString(
                None, b"Device Characteristics", CF_STRING_ENCODING_UTF8)
            if not key:
                return None
            try:
                ref = self._iokit.IORegistryEntryCreateCFProperty(parent.value, key, None, 0)
            finally:
                self._cf.CFRelease(key)
            if not ref:
                return None
            try:
                chars = self._cf_to_python(ref)
            finally:
                self._cf.CFRelease(ref)
            if not isinstance(chars, dict):
                return None
            name = chars.get("Product Name")
            if isinstance(name, bytes):
                name = name.decode("utf-8", "replace")
            return name if isinstance(name, str) else None
        finally:
            self._iokit.IOObjectRelease(parent.value)

    def _service_stats(self, service):
        props_ref = c_void_p()
        kr = self._iokit.IORegistryEntryCreateCFProperties(
            service, byref(props_ref), None, 0)
        if kr != KERN_SUCCESS or not props_ref.value:
            return None
        try:
            props = self._cf_to_python(props_ref)
        finally:
            self._cf.CFRelease(props_ref)
        stats = props.get("Statistics") if isinstance(props, dict) else None
        return stats if isinstance(stats, dict) else None

    def read_counters(self):
        """Return summed (bytes_read, bytes_written, ops_read, ops_written) or None."""
        iokit = self._iokit
        if iokit is None:
            return None
        matching = iokit.IOServiceMatching(b"IOBlockStorageDriver")
        if not matching:
            return None
        iterator = c_uint32(0)
        kr = iokit.IOServiceGetMatchingServices(0, matching, byref(iterator))
        if kr != KERN_SUCCESS or not iterator.value:
            return None
        totals = [0, 0, 0, 0]
        used = 0
        try:
            while True:
                service = iokit.IOIteratorNext(iterator)
                if not service:
                    break
                try:
                    if self._parent_product_name(service) == "Disk Image":
                        continue
                    stats = self._service_stats(service)
                    if stats is None:
                        continue
                    vals = (stats.get("Bytes (Read)"), stats.get("Bytes (Write)"),
                            stats.get("Operations (Read)"), stats.get("Operations (Write)"))
                    if not all(type(v) is int and v >= 0 for v in vals):
                        continue
                    for i in range(4):
                        totals[i] += vals[i]
                    used += 1
                finally:
                    iokit.IOObjectRelease(service)
        finally:
            iokit.IOObjectRelease(iterator.value)
        return tuple(totals) if used > 0 else None


class DiskSampler:
    def __init__(self, iokit=None, min_interval=MIN_RATE_INTERVAL, max_interval=MAX_RATE_INTERVAL):
        self._iokit = iokit if iokit is not None else _IOKit()
        self._tracker = RateTracker(min_interval, max_interval)

    def sample(self, now):
        counters = None
        try:
            counters = self._iokit.read_counters()
        except Exception:
            counters = None
        try:
            rates = self._tracker.update(now, counters)
        except Exception:
            self._tracker.reset()
            rates = None
        free = None
        total = None
        try:
            st = os.statvfs("/")
            free = _clamp_int(int(st.f_bavail) * int(st.f_frsize), 0, BYTES_MAX)
            total = _clamp_int(int(st.f_blocks) * int(st.f_frsize), 0, BYTES_MAX)
        except (OSError, AttributeError, ValueError):
            free = None
            total = None
        out = {
            "r": _rate_to_int(rates, 0, DISK_RATE_MAX),
            "w": _rate_to_int(rates, 1, DISK_RATE_MAX),
            "rops": _rate_to_int(rates, 2, DISK_OPS_MAX),
            "wops": _rate_to_int(rates, 3, DISK_OPS_MAX),
            "free": free,
            "total": total,
        }
        if all(v is None for v in out.values()):
            return None
        return out


# ---------------------------------------------------------------------------
# Network sampler (PF_ROUTE default route + IFMIB_IFDATA)
# ---------------------------------------------------------------------------

def parse_default_route(raw):
    """Return the interface index of the IPv4 default route, or None.

    Prefers a global default route (no RTF_IFSCOPE); otherwise falls back to
    the first scoped default route.
    """
    if not raw:
        return None
    off = 0
    scoped_index = None
    n = len(raw)
    while off + 4 <= n:
        msglen, _ver, mtype = struct.unpack_from("<HBB", raw, off)
        if msglen < 4 or off + msglen > n:
            break
        if mtype == RTM_GET and msglen >= RT_MSG_HDR_LEN + 8:
            # struct rt_msghdr: rtm_index (u_short) at +4, 2 bytes padding,
            # then int rtm_flags at +8 and int rtm_addrs at +12.
            index = struct.unpack_from("<H", raw, off + 4)[0]
            flags, addrs = struct.unpack_from("<ii", raw, off + 8)
            body = raw[off + RT_MSG_HDR_LEN: off + msglen]
            if ((addrs & 0x1) and len(body) >= 8 and body[1] == AF_INET
                    and body[4:8] == b"\x00\x00\x00\x00"):
                if not (flags & RTF_IFSCOPE) and index:
                    return int(index)
                if scoped_index is None and index:
                    scoped_index = int(index)
        off += msglen
    return scoped_index


def parse_ifmib_entry(raw, index=0):
    """Parse one ifmibdata blob into a dict, or None when too short."""
    if raw is None or len(raw) < IFMIB_DATA_OFF + IFD_OBYTES_OFF + 8:
        return None
    name_bytes = raw[IFMIB_NAME_OFF:IFMIB_NAME_OFF + 16].split(b"\x00", 1)[0]
    name = name_bytes.decode("ascii", "replace")
    flags = struct.unpack_from("<I", raw, IFMIB_FLAGS_OFF)[0]
    data = raw[IFMIB_DATA_OFF:]
    if_type = data[IFD_IF_TYPE_OFF]
    ipackets = struct.unpack_from("<Q", data, IFD_IPACKETS_OFF)[0]
    opackets = struct.unpack_from("<Q", data, IFD_OPACKETS_OFF)[0]
    ibytes = struct.unpack_from("<Q", data, IFD_IBYTES_OFF)[0]
    obytes = struct.unpack_from("<Q", data, IFD_OBYTES_OFF)[0]
    return {
        "index": int(index),
        "name": name,
        "type": int(if_type),
        "flags": int(flags),
        "counters": (int(ibytes), int(obytes), int(ipackets), int(opackets)),
    }


def select_primary_interface(route_index, interfaces):
    """Pick the default-route interface, else an up/running IFT_ETHER one."""
    if not interfaces:
        return None
    if route_index is not None:
        for ent in interfaces:
            if ent.get("index") == route_index:
                return ent
    candidates = []
    for ent in interfaces:
        flags = ent.get("flags", 0)
        if (ent.get("type") == IFT_ETHER
                and (flags & (IFF_UP | IFF_RUNNING)) == (IFF_UP | IFF_RUNNING)):
            candidates.append(ent)
    if not candidates:
        return None
    for ent in candidates:
        if ent.get("name") == "en0":
            return ent
    return candidates[0]


class NetSampler:
    def __init__(self, sysctl=None, min_interval=MIN_RATE_INTERVAL, max_interval=MAX_RATE_INTERVAL):
        self._sysctl = sysctl if sysctl is not None else _Sysctl()
        self._tracker = RateTracker(min_interval, max_interval)
        self._current_if = None

    def read_interfaces(self):
        raw = self._sysctl.raw(
            [CTL_NET, PF_LINK, NETLINK_GENERIC, IFMIB_SYSTEM, IFMIB_IFCOUNT], 4)
        if raw is None or len(raw) < 4:
            return None
        count = struct.unpack_from("<i", raw, 0)[0]
        if count <= 0:
            return []
        out = []
        for index in range(1, count + 1):
            blob = self._sysctl.raw(
                [CTL_NET, PF_LINK, NETLINK_GENERIC, IFMIB_IFDATA, index, IFDATA_GENERAL], 256)
            if blob is None:
                continue
            ent = parse_ifmib_entry(blob, index)
            if ent is not None:
                out.append(ent)
        return out

    def read_route_index(self):
        raw = self._sysctl.raw([CTL_NET, PF_ROUTE, 0, AF_INET, NET_RT_DUMP, 0], 16384)
        return parse_default_route(raw)

    def sample(self, now):
        try:
            interfaces = self.read_interfaces()
        except Exception:
            interfaces = None
        if interfaces is None:
            self._current_if = None
            self._tracker.reset()
            return None
        try:
            route_index = self.read_route_index()
        except Exception:
            route_index = None
        entry = select_primary_interface(route_index, interfaces)
        if entry is None:
            self._current_if = None
            self._tracker.reset()
            return None
        name = clean_ifname(entry.get("name"))
        if name is None:
            self._current_if = None
            self._tracker.reset()
            return None
        if name != self._current_if:
            self._current_if = name
            self._tracker.reset()
        try:
            rates = self._tracker.update(now, entry.get("counters"))
        except Exception:
            self._tracker.reset()
            rates = None
        return {
            "if": name,
            "rx": _rate_to_int(rates, 0, NET_RATE_MAX),
            "tx": _rate_to_int(rates, 1, NET_RATE_MAX),
            "rpk": _rate_to_int(rates, 2, NET_PKT_MAX),
            "tpk": _rate_to_int(rates, 3, NET_PKT_MAX),
        }


# ---------------------------------------------------------------------------
# Collector entry points
# ---------------------------------------------------------------------------

def _call_safe(fn, *args):
    try:
        return fn(*args)
    except Exception:
        return None


class MetricsCollector:
    """Live sampler. Call sample(now) once per tick with a monotonic clock.

    The first sample after construction (or after a long gap) only establishes
    baselines for the rate-based groups, so callers prime it once at startup.
    """

    def __init__(self, cpu=None, mem=None, disk=None, net=None, sysctl=None):
        sysctl = sysctl if sysctl is not None else _Sysctl()
        self.cpu = cpu if cpu is not None else CpuSampler()
        self.mem = mem if mem is not None else MemSampler(sysctl=sysctl)
        self.disk = disk if disk is not None else DiskSampler()
        self.net = net if net is not None else NetSampler(sysctl=sysctl)

    def sample(self, now=None):
        if now is None:
            now = time.monotonic()
        return {
            "cpu": _call_safe(self.cpu.sample, now),
            "mem": _call_safe(self.mem.sample),
            "disk": _call_safe(self.disk.sample, now),
            "net": _call_safe(self.net.sample, now),
        }


def collect_samples(count, interval=DEFAULT_INTERVAL, collector=None,
                    monotonic=time.monotonic, sleep=time.sleep):
    """Yield `count` sanitized sample objects (v, ts, seq, groups) without network."""
    col = collector if collector is not None else MetricsCollector()
    start = monotonic()
    col.sample(start)
    for seq in range(int(count)):
        target = start + float(interval) * (seq + 1)
        delay = target - monotonic()
        if delay > 0:
            sleep(delay)
        now = monotonic()
        groups = col.sample(now)
        yield build_payload(seq, int(time.time() * 1000), groups)


# ---------------------------------------------------------------------------
# Sender: online/offline state and one-shot POST
# ---------------------------------------------------------------------------

def millis_diff_u32(now_ms, then_ms):
    """Wrap-safe unsigned 32-bit millisecond difference."""
    return (int(now_ms) - int(then_ms)) & U32_MASK


class SenderState:
    """Sender-side online/offline bookkeeping with an injected millisecond clock.

    Online once a POST has been accepted and (now_ms - last_accepted_ms) mod
    2^32 < offline_ms. Never accepted means offline.
    """

    def __init__(self, offline_ms=OFFLINE_MS):
        self.offline_ms = int(offline_ms)
        self.last_seen_ms = None
        self.observed_online = False

    def is_online(self, now_ms):
        if self.last_seen_ms is None:
            return False
        return millis_diff_u32(now_ms, self.last_seen_ms) < self.offline_ms

    def record_accepted(self, now_ms):
        self.last_seen_ms = int(now_ms) & U32_MASK

    def observe(self, now_ms):
        """Return (online, event); event is None, 'online' or 'offline' on transition."""
        online = self.is_online(now_ms)
        event = None
        if online != self.observed_online:
            event = "online" if online else "offline"
            self.observed_online = online
        return online, event


def parse_url(url):
    """Return (host, port, path) for an http:// URL. Raises ValueError if invalid."""
    parsed = urlparse(url)
    if parsed.scheme != "http":
        raise ValueError("URL must use http://")
    if not parsed.hostname:
        raise ValueError("URL must include a host")
    port = parsed.port or 80
    path = parsed.path or "/metrics"
    if parsed.query:
        path += "?" + parsed.query
    return parsed.hostname, port, path


def resolve_ipv4(host, port):
    """Return the first IPv4 address for host from an AF_INET getaddrinfo.

    .local names stall for seconds on macOS when AAAA is queried, so callers
    resolve them IPv4-only. Raises OSError (gaierror) on failure.
    """
    infos = socket.getaddrinfo(host, port, socket.AF_INET)
    for info in infos:
        sockaddr = info[4]
        if isinstance(sockaddr, tuple) and sockaddr and sockaddr[0]:
            return sockaddr[0]
    raise OSError("no IPv4 address for %s" % host)


def post_once(host, port, path, body, timeout=DEFAULT_TIMEOUT, connection_factory=None):
    """POST one body on a fresh HTTP connection. Returns a result dict.

    Any 2xx status is accepted; anything else, a timeout or a connection error
    is a failed POST. Never raises for network problems. A host ending in
    .local is resolved IPv4-only and connected by address, while the Host
    header keeps the hostname.
    """
    factory = connection_factory or http.client.HTTPConnection
    status = None
    error = None
    conn = None
    try:
        connect_host = host
        extra_headers = {}
        if host.lower().endswith(".local"):
            connect_host = resolve_ipv4(host, port)
            extra_headers["Host"] = host if port == 80 else "%s:%d" % (host, port)
        conn = factory(connect_host, port, timeout=timeout)
        conn.request("POST", path, body=body, headers={
            "Content-Type": "application/json",
            "Content-Length": str(len(body)),
            "Connection": "close",
            **extra_headers,
        })
        resp = conn.getresponse()
        status = resp.status
        try:
            resp.read()
        except Exception:
            pass
    except Exception as exc:
        error = "%s: %s" % (type(exc).__name__, exc)
    finally:
        if conn is not None:
            try:
                conn.close()
            except Exception:
                pass
    ok = status is not None and 200 <= status < 300
    if not ok and error is None:
        error = "HTTP %d" % status if status is not None else "no response"
    return {"ok": ok, "status": status, "error": error}


# ---------------------------------------------------------------------------
# CLI loop
# ---------------------------------------------------------------------------

HELP_EPILOG = """\
modes:
  --print (default when --url is absent)
      Print one compact JSON line per sample to stdout and flush it. Nothing
      else is written to stdout. --url and --print are mutually exclusive.
  --url URL
      POST each sample to URL (for example http://HOST/metrics) as
      application/json with Connection: close, on a fresh HTTP connection per
      sample. Any 2xx response is accepted; any other status, timeout or
      connection error is a failed POST. seq starts at 0 and increments for
      every attempted POST (resets on process restart); ts is the wall-clock
      epoch in milliseconds taken per attempt. A failed POST never stops the
      loop; the next tick retries with a fresh connection. Failure lines and
      online/offline transitions go to stderr only. Online means an accepted
      2xx arrived less than 3000 ms ago (uint32 wrap-safe).

rate rules:
  The first reading at startup is a baseline only; the first emitted sample
  is taken one interval later, so rate fields are real measurements. Rates
  are null when the monotonic interval is under 0.5 s or over 3.0 s, when a
  counter decreases (the baseline resets), or on the first sample after an
  interface change. A measured zero is emitted as 0.

exit status:
  --print mode: 0.
  --url mode: 0 only if the last attempted POST was accepted, 1 otherwise.
  SIGINT (Ctrl-C): 0.
"""


def _positive_int(text):
    try:
        value = int(text)
    except ValueError:
        raise argparse.ArgumentTypeError("expected a positive integer")
    if value < 1:
        raise argparse.ArgumentTypeError("expected a positive integer")
    return value


def _positive_float(text):
    try:
        value = float(text)
    except ValueError:
        raise argparse.ArgumentTypeError("expected a positive number")
    if not math.isfinite(value) or value <= 0.0:
        raise argparse.ArgumentTypeError("expected a positive number")
    return value


def build_arg_parser():
    parser = argparse.ArgumentParser(
        prog="collector.py",
        description="macOS metrics host collector for the v1 wire contract: "
                    "samples CPU, memory, disk and network at ~1 Hz without root "
                    "or subprocesses.",
        epilog=HELP_EPILOG,
        formatter_class=argparse.RawDescriptionHelpFormatter,
    )
    parser.add_argument("--samples", type=_positive_int, default=None, metavar="N",
                        help="emit N samples then exit (default: run until interrupted)")
    parser.add_argument("--interval", type=_positive_float, default=DEFAULT_INTERVAL,
                        metavar="SECONDS", help="seconds between samples (default: 1.0)")
    parser.add_argument("--timeout", type=_positive_float, default=DEFAULT_TIMEOUT,
                        metavar="SECONDS", help="POST timeout in seconds (default: 0.8)")
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--print", dest="print_stdout", action="store_true",
                      help="print one compact JSON line per sample to stdout "
                           "(default when --url is not given)")
    mode.add_argument("--url", metavar="URL",
                      help="POST each sample to URL, e.g. http://HOST/metrics")
    return parser


def _redirect_stdout_to_devnull(stream=None):
    """Point stdout at devnull so the final interpreter flush cannot fail."""
    target = stream if stream is not None else sys.stdout
    try:
        fd = target.fileno()
    except Exception:
        fd = None
    if fd is None:
        try:
            sys.stdout = open(os.devnull, "w")
        except Exception:
            pass
        return
    try:
        devnull = os.open(os.devnull, os.O_WRONLY)
        try:
            os.dup2(devnull, fd)
        finally:
            os.close(devnull)
    except Exception:
        try:
            sys.stdout = open(os.devnull, "w")
        except Exception:
            pass


def run(args, stdout=None, stderr=None, monotonic=time.monotonic, wallclock=time.time,
        sleep=time.sleep, connection_factory=None, collector=None):
    """Run the sampling loop. Returns the process exit code (0 or 1)."""
    out = stdout if stdout is not None else sys.stdout
    err = stderr if stderr is not None else sys.stderr
    interval = float(args.interval)
    print_mode = bool(getattr(args, "print_stdout", False)) or not args.url
    target = None if print_mode else parse_url(args.url)
    col = collector if collector is not None else MetricsCollector()
    state = SenderState()

    def log_transition(event):
        """Write one online/offline transition line, if observe reported one."""
        if event == "online":
            err.write("board online\n")
            err.flush()
        elif event == "offline":
            err.write("board offline\n")
            err.flush()

    # Startup baseline: discarded, so the first emitted sample has real rates.
    start = monotonic()
    col.sample(start)
    next_tick = start + interval

    seq = 0
    emitted = 0
    limit = args.samples
    last_ok = True
    while limit is None or emitted < limit:
        delay = next_tick - monotonic()
        if delay > 0:
            sleep(delay)
        now = monotonic()
        now_ms = int(now * 1000)
        if not print_mode:
            _, event = state.observe(now_ms)
            log_transition(event)
        groups = col.sample(now)
        ts_ms = int(wallclock() * 1000)
        obj = build_payload(seq, ts_ms, groups)
        body = encode_payload(obj)
        if print_mode:
            try:
                out.write(body.decode("utf-8") + "\n")
                out.flush()
            except BrokenPipeError:
                # The reader closed stdout early: stop quietly.
                _redirect_stdout_to_devnull(out)
                return 0
        else:
            host, port, path = target
            result = post_once(host, port, path, body, timeout=args.timeout,
                               connection_factory=connection_factory)
            post_ms = int(monotonic() * 1000)
            if result["ok"]:
                state.record_accepted(post_ms)
            else:
                status = result["status"]
                err.write("POST failed seq=%d status=%s error=%s\n" % (
                    seq, status if status is not None else "none",
                    result["error"] or "unknown"))
                err.flush()
            # The POST can take up to the timeout, so the offline boundary may
            # fall inside it: log any transition this observe reports.
            _, event = state.observe(post_ms)
            log_transition(event)
            last_ok = bool(result["ok"])
        emitted += 1
        seq += 1
        next_tick += interval
        after = monotonic()
        if next_tick <= after:
            skip = int((after - next_tick) // interval) + 1
            next_tick += skip * interval
    return 0 if print_mode else (0 if last_ok else 1)


def main(argv=None):
    parser = build_arg_parser()
    args = parser.parse_args(argv)
    if args.url is not None:
        try:
            parse_url(args.url)
        except ValueError as exc:
            parser.error(str(exc))
    try:
        return run(args)
    except BrokenPipeError:
        _redirect_stdout_to_devnull()
        return 0
    except KeyboardInterrupt:
        return 0


if __name__ == "__main__":
    sys.exit(main())
