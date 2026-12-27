#!/usr/bin/env python3
"""Wire contract v1 fake sender, mock receiver and self-test for cheap-mac-monitor.

Public file: Python 3 standard library only.
"""
import argparse
import http.client
import json
import math
import os
import sys
import tempfile
import threading
import time
from http.client import HTTPConnection, HTTPException
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import urlparse

MAX_BODY = 1024
HISTORY_SLOTS = 300
OFFLINE_MS = 3000
CORES_MAX = 32
BYTES_MAX = 2 ** 53
DISK_RATE_MAX = 10 ** 12
DISK_OPS_MAX = 10 ** 9
NET_RATE_MAX = 10 ** 12
NET_PKT_MAX = 10 ** 9
NET_IF_MAX = 15
SCENARIOS = ("normal", "zeros", "max", "missing", "gap", "reconnect")
ALLOWED_TOP = {"v", "ts", "seq", "cpu", "mem", "disk", "net"}

SERIES_KEYS = (
    "cpu.total", "cpu.cores",
    "mem.pct", "mem.level", "mem.app", "mem.wired", "mem.compressed",
    "mem.swap_used", "mem.swap_total",
    "disk.r", "disk.w", "disk.rops", "disk.wops", "disk.free", "disk.total",
    "net.if", "net.rx", "net.tx", "net.rpk", "net.tpk",
)


# ---------------------------------------------------------------------------
# Receiver-side parsing and normalization (lenient; structural errors only)
# ---------------------------------------------------------------------------

def _reject_json_constant(token):
    raise ValueError("invalid JSON constant %s" % token)


def _is_int(value):
    return type(value) is int


def _clamp_int(value, lo, hi):
    if type(value) is not int:
        return None
    if value < lo:
        return lo
    if value > hi:
        return hi
    return value


def _norm_cpu_total(value):
    if type(value) is bool:
        return None
    if type(value) not in (int, float):
        return None
    if type(value) is float and not math.isfinite(value):
        return None
    value = float(value)
    if value < 0:
        value = 0.0
    if value > 100:
        value = 100.0
    return round(value, 1)


def _norm_cores(value):
    if not isinstance(value, list) or not value:
        return None
    out = []
    for item in value[:CORES_MAX]:
        out.append(_clamp_int(item, 0, 100))
    return out


def _norm_net_if(value):
    if type(value) is not str or not value:
        return None
    if any(ord(ch) >= 128 for ch in value):
        return None
    return value[:NET_IF_MAX]


def _norm_cpu(group):
    if not isinstance(group, dict):
        return None
    return {
        "total": _norm_cpu_total(group.get("total")),
        "cores": _norm_cores(group.get("cores")),
    }


def _norm_mem(group):
    if not isinstance(group, dict):
        return None
    return {
        "pct": _clamp_int(group.get("pct"), 0, 100),
        "level": _clamp_int(group.get("level"), 0, 2),
        "app": _clamp_int(group.get("app"), 0, BYTES_MAX),
        "wired": _clamp_int(group.get("wired"), 0, BYTES_MAX),
        "compressed": _clamp_int(group.get("compressed"), 0, BYTES_MAX),
        "swap_used": _clamp_int(group.get("swap_used"), 0, BYTES_MAX),
        "swap_total": _clamp_int(group.get("swap_total"), 0, BYTES_MAX),
    }


def _norm_disk(group):
    if not isinstance(group, dict):
        return None
    return {
        "r": _clamp_int(group.get("r"), 0, DISK_RATE_MAX),
        "w": _clamp_int(group.get("w"), 0, DISK_RATE_MAX),
        "rops": _clamp_int(group.get("rops"), 0, DISK_OPS_MAX),
        "wops": _clamp_int(group.get("wops"), 0, DISK_OPS_MAX),
        "free": _clamp_int(group.get("free"), 0, BYTES_MAX),
        "total": _clamp_int(group.get("total"), 0, BYTES_MAX),
    }


def _norm_net(group):
    if not isinstance(group, dict):
        return None
    return {
        "if": _norm_net_if(group.get("if")),
        "rx": _clamp_int(group.get("rx"), 0, NET_RATE_MAX),
        "tx": _clamp_int(group.get("tx"), 0, NET_RATE_MAX),
        "rpk": _clamp_int(group.get("rpk"), 0, NET_PKT_MAX),
        "tpk": _clamp_int(group.get("tpk"), 0, NET_PKT_MAX),
    }


def parse_metrics_body(body):
    """Parse one POST body. Returns (200, normalized_sample) or (400|413, error_string)."""
    if not isinstance(body, (bytes, bytearray)):
        return 400, "body must be bytes"
    if len(body) > MAX_BODY:
        return 413, "body too large"
    try:
        text = bytes(body).decode("utf-8")
    except UnicodeDecodeError:
        return 400, "malformed JSON"
    try:
        obj = json.loads(text, parse_constant=_reject_json_constant)
    except (ValueError, RecursionError):
        return 400, "malformed JSON"
    if not isinstance(obj, dict):
        return 400, "top-level value must be a JSON object"
    v = obj.get("v")
    if type(v) is not int:
        return 400, "missing or non-integer v"
    if v != 1:
        return 400, "unsupported v"
    ts_raw = obj.get("ts")
    ts = ts_raw if (type(ts_raw) is int and ts_raw >= 0) else None
    seq_raw = obj.get("seq")
    seq = (seq_raw if seq_raw >= 0 else 0) if type(seq_raw) is int else None
    sample = {
        "ts": ts,
        "seq": seq,
        "cpu": _norm_cpu(obj.get("cpu")),
        "mem": _norm_mem(obj.get("mem")),
        "disk": _norm_disk(obj.get("disk")),
        "net": _norm_net(obj.get("net")),
    }
    return 200, sample


def flatten(sample):
    out = {}
    for key in SERIES_KEYS:
        group, field = key.split(".", 1)
        grp = sample.get(group)
        out[key] = grp.get(field) if isinstance(grp, dict) else None
    return out


# ---------------------------------------------------------------------------
# Offline tracking and history ring
# ---------------------------------------------------------------------------

def millis_diff_u32(now_ms, then_ms):
    """Wrap-safe unsigned 32-bit millisecond difference."""
    return (now_ms - then_ms) & 0xFFFFFFFF


class History:
    """300 one-second slots; unwritten slot or null metric is a gap (None)."""

    def __init__(self, slots=HISTORY_SLOTS):
        self.slots_n = slots
        self.slots = [None] * slots

    def record(self, now_ms, sample, seq=None):
        t_s = now_ms // 1000
        idx = t_s % self.slots_n
        self.slots[idx] = {
            "t_s": t_s,
            "t_ms": now_ms,
            "seq": seq,
            "sample": sample,
            "series": flatten(sample),
        }

    def get_slot(self, now_ms, offset=0):
        target_s = now_ms // 1000 - offset
        slot = self.slots[target_s % self.slots_n]
        if slot is not None and slot["t_s"] == target_s:
            return slot
        return None

    def get_series(self, now_ms, key, n=None):
        n = self.slots_n if n is None else n
        cur_s = now_ms // 1000
        out = []
        for back in range(n - 1, -1, -1):
            out.append(self.get_slot_of_second(cur_s - back, key))
        return out

    def get_slot_of_second(self, t_s, key):
        slot = self.slots[t_s % self.slots_n]
        if slot is not None and slot["t_s"] == t_s:
            return slot["series"].get(key)
        return None


class MockState:
    """Shared receiver state: last_seen, observed online transitions, 300-slot history."""

    def __init__(self, clock_ms=None, record_fp=None, on_record=None):
        self.clock_ms = clock_ms or (lambda: int(time.monotonic() * 1000))
        self.received = False
        self.last_seen_ms = None
        self.last_online = False
        self.transitions = []
        self.history = History()
        self.requests = 0
        self.accepted = 0
        self.rejected = 0
        self.record_fp = record_fp
        self.on_record = on_record
        self.lock = threading.Lock()

    def is_online(self, now_ms=None):
        if not self.received:
            return False
        now = self.clock_ms() if now_ms is None else now_ms
        return millis_diff_u32(now, self.last_seen_ms) < OFFLINE_MS

    def observe(self, now_ms=None):
        now = self.clock_ms() if now_ms is None else now_ms
        cur = self.is_online(now)
        if cur != self.last_online:
            self.last_online = cur
            to = "online" if cur else "offline"
            self.transitions.append({"t_ms": now, "to": to})
            return to
        return None


def process_post(state, body):
    """Handle one POST body; returns (status, response_payload, record_entry)."""
    with state.lock:
        now = state.clock_ms()
        state.requests += 1
        status, result = parse_metrics_body(body)
        pre = state.observe(now)
        parts = [pre] if pre else []
        if status == 200:
            state.received = True
            state.last_seen_ms = now
            state.history.record(now, result, seq=result.get("seq"))
            state.accepted += 1
            post = state.observe(now)
            if post:
                parts.append(post)
            payload = {"ok": True}
            seq = result.get("seq")
        else:
            state.rejected += 1
            payload = {"ok": False, "err": result}
            seq = None
        entry = {
            "t_ms": now,
            "status": status,
            "bytes": len(body),
            "raw": bytes(body).decode("utf-8", "replace"),
            "seq": seq,
            "online": state.last_online,
            "transition": "->".join(parts) if parts else None,
        }
        if state.record_fp is not None:
            state.record_fp.write(json.dumps(entry, separators=(",", ":"), ensure_ascii=False) + "\n")
            state.record_fp.flush()
        if state.on_record is not None:
            state.on_record(entry)
        return status, payload, entry


# ---------------------------------------------------------------------------
# Mock HTTP receiver
# ---------------------------------------------------------------------------

class MockHTTPServer(ThreadingHTTPServer):
    daemon_threads = True
    allow_reuse_address = True


class MockHandler(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.0"
    server_version = "MockMetrics/1.0"

    def log_message(self, fmt, *args):
        pass

    def _send_json(self, status, payload):
        data = json.dumps(payload, separators=(",", ":")).encode("utf-8")
        self.send_response(status)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)

    def _not_found(self):
        self._send_json(404, {"ok": False, "err": "not found"})

    def do_HEAD(self):
        data = json.dumps({"ok": False, "err": "not found"}, separators=(",", ":")).encode("utf-8")
        self.send_response(404)
        self.send_header("Content-Type", "application/json")
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()

    def do_GET(self):
        self._not_found()

    do_PUT = do_GET
    do_DELETE = do_GET
    do_PATCH = do_GET
    do_OPTIONS = do_GET

    def do_POST(self):
        if self.path.split("?", 1)[0] != "/metrics":
            return self._not_found()
        state = self.server.state
        try:
            length = int(self.headers.get("Content-Length", "0"))
        except (TypeError, ValueError):
            length = 0
        if length < 0:
            length = 0
        body = self.rfile.read(length) if length > 0 else b""
        status, payload, _entry = process_post(state, body)
        self._send_json(status, payload)


def start_mock_server(state=None, record_path=None):
    if state is None:
        state = MockState()
    if record_path is not None:
        state.record_fp = open(record_path, "a", encoding="utf-8")
    server = MockHTTPServer(("127.0.0.1", 0), MockHandler)
    server.state = state
    thread = threading.Thread(target=server.serve_forever, kwargs={"poll_interval": 0.05}, daemon=True)
    thread.start()
    port = server.server_address[1]
    return server, state, "http://127.0.0.1:%d/metrics" % port


def stop_mock_server(server):
    server.shutdown()
    server.server_close()
    state = getattr(server, "state", None)
    if state is not None and state.record_fp is not None:
        state.record_fp.flush()
        state.record_fp.close()
        state.record_fp = None


def run_mock_server(port, record_path):
    fp = None
    if record_path:
        fp = open(record_path, "a", encoding="utf-8")
    state = MockState(record_fp=fp, on_record=lambda e: print(
        "status=%s bytes=%s seq=%s online=%s transition=%s" % (
            e["status"], e["bytes"], e["seq"],
            "online" if e["online"] else "offline",
            e["transition"] or "-",
        ), flush=True))
    server = MockHTTPServer(("127.0.0.1", port), MockHandler)
    server.state = state
    print("mock receiver listening on http://127.0.0.1:%d/metrics" % server.server_address[1], flush=True)
    try:
        server.serve_forever(poll_interval=0.1)
    except KeyboardInterrupt:
        pass
    finally:
        server.server_close()
        if fp is not None:
            fp.flush()
            fp.close()
    return 0


# ---------------------------------------------------------------------------
# Payload scenarios (deterministic; no randomness)
# ---------------------------------------------------------------------------

def _clamp_cores(cores):
    return max(1, min(CORES_MAX, int(cores)))


def make_normal_payload(i, cores=8):
    cores = _clamp_cores(cores)
    total = round((10 + (i * 7) % 70) + 0.3, 1)
    core_list = [(i * 13 + j * 7 + 5) % 101 for j in range(cores)]
    pct = 40 + (i * 3) % 40
    level = 0 if pct < 60 else 1
    return {
        "cpu": {"total": total, "cores": core_list},
        "mem": {
            "pct": pct,
            "level": level,
            "app": 12_345_678_901 + i * 1_048_576,
            "wired": 3_456_789_012 + i * 262_144,
            "compressed": 1_234_567_890 + i * 524_288,
            "swap_used": 123_456_789 + i * 1_048_576,
            "swap_total": 4_294_967_296,
        },
        "disk": {
            "r": 1_234_567 + i * 111_111,
            "w": 2_345_678 + i * 222_222,
            "rops": 120 + i * 3,
            "wops": 340 + i * 5,
            "free": 123_456_789_012 - i * 1_048_576,
            "total": 494_384_795_648,
        },
        "net": {
            "if": "en0",
            "rx": 123_456 + i * 10_000,
            "tx": 234_567 + i * 20_000,
            "rpk": 120 + i * 2,
            "tpk": 230 + i * 4,
        },
    }


def make_zeros_payload(cores=8):
    cores = _clamp_cores(cores)
    return {
        "cpu": {"total": 0.0, "cores": [0] * cores},
        "mem": {
            "pct": 0, "level": 0, "app": 0, "wired": 0, "compressed": 0,
            "swap_used": 0, "swap_total": 0,
        },
        "disk": {"r": 0, "w": 0, "rops": 0, "wops": 0, "free": 0, "total": 0},
        "net": {"if": "en0", "rx": 0, "tx": 0, "rpk": 0, "tpk": 0},
    }


def make_max_payload():
    return {
        "cpu": {"total": 100.0, "cores": [100] * CORES_MAX},
        "mem": {
            "pct": 100, "level": 2, "app": BYTES_MAX, "wired": BYTES_MAX,
            "compressed": BYTES_MAX, "swap_used": BYTES_MAX, "swap_total": BYTES_MAX,
        },
        "disk": {
            "r": DISK_RATE_MAX, "w": DISK_RATE_MAX,
            "rops": DISK_OPS_MAX, "wops": DISK_OPS_MAX,
            "free": BYTES_MAX, "total": BYTES_MAX,
        },
        "net": {
            "if": "en0123456789xyz",
            "rx": NET_RATE_MAX, "tx": NET_RATE_MAX,
            "rpk": NET_PKT_MAX, "tpk": NET_PKT_MAX,
        },
    }


def make_missing_payload(i, cores=8):
    variant = i % 7
    base = make_normal_payload(i, cores)
    if variant == 0:
        del base["cpu"]
    elif variant == 1:
        base["cpu"]["cores"] = None
    elif variant == 2:
        del base["mem"]
    elif variant == 3:
        del base["disk"]
    elif variant == 4:
        del base["net"]
    elif variant == 5:
        base = {}
    else:
        base["mem"]["pct"] = None
        base["disk"]["r"] = None
        base["net"]["rpk"] = None
    return base


def build_groups(scenario, i, cores=8):
    if scenario == "zeros":
        return make_zeros_payload(cores)
    if scenario == "max":
        return make_max_payload()
    if scenario == "missing":
        return make_missing_payload(i, cores)
    return make_normal_payload(i, cores)


# ---------------------------------------------------------------------------
# Sender
# ---------------------------------------------------------------------------

class Sender:
    """One sender session: seq starts at 0 and increments per attempted POST."""

    def __init__(self, url, timeout=1.0):
        parsed = urlparse(url)
        if parsed.scheme != "http":
            raise ValueError("URL must use http://")
        if not parsed.hostname:
            raise ValueError("URL must include a host")
        self.host = parsed.hostname
        self.port = parsed.port or 80
        self.path = parsed.path if parsed.path and parsed.path != "/" else "/metrics"
        self.timeout = timeout
        self.seq = 0

    def post(self, groups, i, scenario):
        seq = self.seq
        self.seq += 1
        ts = int(time.time() * 1000)
        obj = {"v": 1, "ts": ts, "seq": seq}
        obj.update(groups)
        raw = json.dumps(obj, separators=(",", ":"), allow_nan=False).encode("utf-8")
        status = None
        try:
            conn = HTTPConnection(self.host, self.port, timeout=self.timeout)
            try:
                conn.request("POST", self.path, body=raw, headers={
                    "Content-Type": "application/json",
                    "Content-Length": str(len(raw)),
                    "Connection": "close",
                })
                resp = conn.getresponse()
                status = resp.status
                resp.read()
            finally:
                conn.close()
        except (OSError, HTTPException):
            status = None
        ok = status is not None and 200 <= status < 300
        return {
            "scenario": scenario,
            "i": i,
            "seq": seq,
            "ts": ts,
            "status": status,
            "bytes": len(raw),
            "raw": raw,
            "ok": ok,
        }


def run_sender(url, scenario="normal", interval=1.0, seconds=30, cores=8,
               gap_seconds=None, pre=None, post=None, timeout=1.0, log=None):
    results = []

    def record(res):
        results.append(res)
        if log is not None:
            log(res)

    if scenario in ("gap", "reconnect"):
        gap = gap_seconds if gap_seconds is not None else (10.0 if scenario == "gap" else 5.0)
        n_pre = pre if pre is not None else (5 if scenario == "gap" else 3)
        n_post = post if post is not None else 5
        if gap <= 0 or n_pre < 1 or n_post < 1:
            raise ValueError("gap-seconds, pre and post must be positive for %s" % scenario)
        first = Sender(url, timeout=timeout)
        for i in range(n_pre):
            record(first.post(build_groups("normal", i, cores), i, scenario))
            if i < n_pre - 1 and interval > 0:
                time.sleep(interval)
        time.sleep(gap)
        if scenario == "reconnect":
            second = Sender(url, timeout=timeout)
            for j in range(n_post):
                record(second.post(build_groups("normal", j, cores), j, scenario))
                if j < n_post - 1 and interval > 0:
                    time.sleep(interval)
        else:
            for k in range(n_post):
                idx = n_pre + k
                record(first.post(build_groups("normal", idx, cores), idx, scenario))
                if k < n_post - 1 and interval > 0:
                    time.sleep(interval)
    else:
        if seconds < 1:
            raise ValueError("seconds must be >= 1")
        sender = Sender(url, timeout=timeout)
        for i in range(seconds):
            record(sender.post(build_groups(scenario, i, cores), i, scenario))
            if i < seconds - 1 and interval > 0:
                time.sleep(interval)
    return results


# ---------------------------------------------------------------------------
# Strict schema validation of emitted payloads
# ---------------------------------------------------------------------------

def validate_strict_payload(raw):
    """Validate an emitted body against the strict sender-side contract. Returns errors."""
    errs = []
    if not isinstance(raw, (bytes, bytearray)):
        return ["raw payload must be bytes"]
    if len(raw) > MAX_BODY:
        errs.append("payload %d bytes exceeds %d" % (len(raw), MAX_BODY))
    try:
        text = bytes(raw).decode("utf-8")
    except UnicodeDecodeError:
        return ["payload is not valid UTF-8"]
    try:
        obj = json.loads(text, parse_constant=_reject_json_constant)
    except (ValueError, RecursionError):
        return ["payload is not strict JSON"]
    if not isinstance(obj, dict):
        return ["top-level must be an object"]
    try:
        compact = json.dumps(obj, separators=(",", ":"), allow_nan=False)
    except ValueError:
        return ["payload contains non-finite numbers"]
    if compact != text:
        errs.append("payload is not compact JSON (separators ',' ':' and no extra whitespace)")
    extra = set(obj) - ALLOWED_TOP
    if extra:
        errs.append("unknown top-level keys: %s" % sorted(extra))
    if type(obj.get("v")) is not int or obj["v"] != 1:
        errs.append("v must be integer 1")
    if "ts" in obj and (type(obj["ts"]) is not int or obj["ts"] < 0):
        errs.append("ts must be int >= 0")
    if "seq" in obj and (type(obj["seq"]) is not int or obj["seq"] < 0):
        errs.append("seq must be int >= 0")

    def check_int_field(group_name, group, field, lo, hi):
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

    def check_group(name, allowed):
        if name not in obj or obj[name] is None:
            return None
        grp = obj[name]
        if not isinstance(grp, dict):
            errs.append("%s must be an object" % name)
            return None
        extra_keys = set(grp) - allowed
        if extra_keys:
            errs.append("%s has unknown keys %s" % (name, sorted(extra_keys)))
        return grp

    cpu = check_group("cpu", {"total", "cores"})
    if cpu is not None:
        if "total" in cpu and cpu["total"] is not None:
            total = cpu["total"]
            if type(total) is bool or type(total) not in (int, float) or not math.isfinite(total):
                errs.append("cpu.total must be a number")
            elif not (0 <= total <= 100):
                errs.append("cpu.total=%s out of range 0..100" % total)
            elif abs(total * 10 - round(total * 10)) > 1e-9:
                errs.append("cpu.total=%s has more than 1 decimal" % total)
        if "cores" in cpu and cpu["cores"] is not None:
            cores = cpu["cores"]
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

    mem = check_group("mem", {"pct", "level", "app", "wired", "compressed",
                              "swap_used", "swap_total"})
    if mem is not None:
        check_int_field("mem", mem, "pct", 0, 100)
        check_int_field("mem", mem, "level", 0, 2)
        for field in ("app", "wired", "compressed", "swap_used", "swap_total"):
            check_int_field("mem", mem, field, 0, BYTES_MAX)

    disk = check_group("disk", {"r", "w", "rops", "wops", "free", "total"})
    if disk is not None:
        check_int_field("disk", disk, "r", 0, DISK_RATE_MAX)
        check_int_field("disk", disk, "w", 0, DISK_RATE_MAX)
        check_int_field("disk", disk, "rops", 0, DISK_OPS_MAX)
        check_int_field("disk", disk, "wops", 0, DISK_OPS_MAX)
        check_int_field("disk", disk, "free", 0, BYTES_MAX)
        check_int_field("disk", disk, "total", 0, BYTES_MAX)

    net = check_group("net", {"if", "rx", "tx", "rpk", "tpk"})
    if net is not None:
        if "if" in net and net["if"] is not None:
            ifname = net["if"]
            if type(ifname) is not str:
                errs.append("net.if must be a string")
            elif not (1 <= len(ifname) <= NET_IF_MAX):
                errs.append("net.if length %d not in 1..15" % len(ifname))
            elif any(ord(ch) >= 128 for ch in ifname):
                errs.append("net.if must be ASCII")
        check_int_field("net", net, "rx", 0, NET_RATE_MAX)
        check_int_field("net", net, "tx", 0, NET_RATE_MAX)
        check_int_field("net", net, "rpk", 0, NET_PKT_MAX)
        check_int_field("net", net, "tpk", 0, NET_PKT_MAX)

    return errs


# ---------------------------------------------------------------------------
# Self-test
# ---------------------------------------------------------------------------

class Checks:
    def __init__(self):
        self.passed = 0
        self.failed = 0
        self.failures = []

    def check(self, name, cond, detail=""):
        if cond:
            self.passed += 1
            print("PASS %s" % name)
        else:
            self.failed += 1
            self.failures.append((name, detail))
            print("FAIL %s%s" % (name, (": " + detail) if detail else ""))

    def eq(self, name, got, want):
        self.check(name, got == want, "got %r, want %r" % (got, want))


def jbytes(obj):
    return json.dumps(obj, separators=(",", ":"), allow_nan=False).encode("utf-8")


def run_self_test():
    t0 = time.monotonic()
    ck = Checks()
    PAYLOAD_SIZES = {}

    def post_body(state, obj_or_bytes):
        body = obj_or_bytes if isinstance(obj_or_bytes, (bytes, bytearray)) else jbytes(obj_or_bytes)
        return process_post(state, body)

    # ---------------- offline clock / boundary / wrap ----------------
    clock = {"t": 0}

    def clock_ms():
        return clock["t"]

    st = MockState(clock_ms=clock_ms)
    ck.check("boot: never received => offline", st.is_online() is False and st.last_online is False)

    clock["t"] = 10_000
    status, payload, entry = post_body(st, {"v": 1})
    ck.eq("valid minimal sample -> 200 ok:true", (status, payload), (200, {"ok": True}))
    ck.check("online immediately after first accepted POST", st.is_online() is True)
    ck.eq("first accepted POST logs online transition", [x["to"] for x in st.transitions], ["online"])
    clock["t"] = 10_000 + 2999
    ck.check("2999 ms after accepted POST: online", st.is_online() is True)
    clock["t"] = 10_000 + 3000
    ck.check("3000 ms after accepted POST: offline", st.is_online() is False)

    wrap = {"t": 0}

    def wrap_ms():
        return wrap["t"]

    stw = MockState(clock_ms=wrap_ms)
    wrap["t"] = 0xFFFFFF00
    post_body(stw, {"v": 1})
    wrap["t"] = (0xFFFFFF00 + 2999) & 0xFFFFFFFF
    ck.check("uint32 millis wrap: +2999 ms online", stw.is_online() is True)
    wrap["t"] = (0xFFFFFF00 + 3000) & 0xFFFFFFFF
    ck.check("uint32 millis wrap: +3000 ms offline", stw.is_online() is False)
    ck.eq("millis_diff_u32 wrap helper", millis_diff_u32(0x00000100, 0xFFFFFF00), 512)

    # rejected does not refresh
    clock["t"] = 20_000
    st = MockState(clock_ms=clock_ms)
    post_body(st, {"v": 1})
    clock["t"] = 21_000
    status400, payload400, entry400 = post_body(st, b"{broken")
    ck.check("malformed JSON -> 400 ok:false err string",
             status400 == 400 and payload400.get("ok") is False and isinstance(payload400.get("err"), str))
    ck.eq("400 does not refresh last_seen", st.last_seen_ms, 20_000)
    clock["t"] = 21_500
    big_oversize = b'{"v":1,"pad":"' + b"x" * 1009 + b'"}'
    status413, payload413, entry413 = post_body(st, big_oversize)
    ck.check("oversize body (>1024) -> 413 ok:false",
             status413 == 413 and payload413.get("ok") is False and entry413["bytes"] == 1025)
    ck.eq("413 does not refresh last_seen", st.last_seen_ms, 20_000)
    clock["t"] = 20_000 + 2999
    ck.check("after rejected POSTs: 2999 ms boundary still online", st.is_online() is True)
    clock["t"] = 20_000 + 3000
    ck.check("after rejected POSTs: 3000 ms boundary offline", st.is_online() is False)

    # missing-field sample still refreshes
    clock["t"] = 30_000
    st = MockState(clock_ms=clock_ms)
    status, payload, entry = post_body(st, {"v": 1, "seq": 4})
    ck.eq("all-metrics-missing sample accepted 200", status, 200)
    ck.eq("all-metrics-missing sample refreshes last_seen", st.last_seen_ms, 30_000)
    clock["t"] = 32_999
    ck.check("missing-field sample keeps online at +2999 ms", st.is_online() is True)
    clock["t"] = 33_000
    ck.check("missing-field sample offline at +3000 ms", st.is_online() is False)
    _s, sample_min = parse_metrics_body(b'{"v":1}')
    ck.eq("all-metrics-missing sample stores every series as None",
          flatten(sample_min), {k: None for k in SERIES_KEYS})

    # observe transition offline then online
    clock["t"] = 40_000
    st = MockState(clock_ms=clock_ms)
    post_body(st, {"v": 1})
    clock["t"] = 44_000
    st.observe()
    ck.eq("time passing without POST logs offline transition", [x["to"] for x in st.transitions], ["online", "offline"])
    clock["t"] = 45_000
    post_body(st, {"v": 1})
    ck.eq("next accepted POST after silence logs online again", [x["to"] for x in st.transitions], ["online", "offline", "online"])

    # ---------------- history semantics ----------------
    hist = History()
    now = 1_000_000
    ck.eq("empty history is all gaps", hist.get_series(now, "mem.pct", n=5), [None] * 5)
    zeros_obj = {"v": 1, "ts": 0, "seq": 0}
    zeros_obj.update(make_zeros_payload(8))
    st_z, zeros_sample = parse_metrics_body(jbytes(zeros_obj))
    ck.eq("zeros payload parses 200", st_z, 200)
    hist.record(now, zeros_sample, seq=0)
    ck.eq("unwritten slots before sample are gaps, sample slot is 0", hist.get_series(now, "mem.pct", n=3), [None, None, 0])
    ck.eq("zeros are distinct from gaps (measured zero, not None)",
          [hist.get_series(now, k, n=1)[0] for k in ("mem.pct", "disk.total", "mem.swap_total", "net.if", "cpu.total")],
          [0, 0, 0, "en0", 0.0])
    ck.eq("unwritten next slot is a gap", hist.get_series(now + 1000, "mem.pct", n=3), [None, 0, None])

    now2 = 2_000_000
    null_obj = {"v": 1, "cpu": {"total": 10.0},
                "mem": {"pct": None, "level": 1, "app": 5},
                "disk": {"r": None, "w": 7},
                "net": {"if": "en0", "rpk": None, "rx": 9}}
    st_n, null_sample = parse_metrics_body(jbytes(null_obj))
    hist.record(now2, null_sample)
    ck.check("null mem.pct gaps only mem.pct series",
             hist.get_series(now2, "mem.pct", n=1)[0] is None
             and hist.get_series(now2, "mem.level", n=1)[0] == 1
             and hist.get_series(now2, "mem.app", n=1)[0] == 5)
    ck.check("null disk.r gaps only disk.r series",
             hist.get_series(now2, "disk.r", n=1)[0] is None
             and hist.get_series(now2, "disk.w", n=1)[0] == 7)
    ck.check("null net.rpk gaps only net.rpk series",
             hist.get_series(now2, "net.rpk", n=1)[0] is None
             and hist.get_series(now2, "net.rx", n=1)[0] == 9)

    now3 = 3_000_000
    absent_obj = {"v": 1, "mem": {"pct": 55}}
    st_a, absent_sample = parse_metrics_body(jbytes(absent_obj))
    hist.record(now3, absent_sample)
    ck.check("absent groups yield gaps for their series only",
             hist.get_series(now3, "cpu.total", n=1)[0] is None
             and hist.get_series(now3, "cpu.cores", n=1)[0] is None
             and hist.get_series(now3, "disk.r", n=1)[0] is None
             and hist.get_series(now3, "net.rx", n=1)[0] is None
             and hist.get_series(now3, "mem.pct", n=1)[0] == 55)

    # 300 s wrap / expiry
    def hsample(val):
        return parse_metrics_body(jbytes({"v": 1, "mem": {"pct": val}}))[1]

    h2 = History()
    h2.record(0, hsample(7))
    ck.eq("slot at t=0 still visible at t=299 s (oldest slot)", h2.get_series(299_000, "mem.pct", n=300)[0], 7)
    ck.eq("slot at t=0 expires at t=300 s (gap)", h2.get_series(300_000, "mem.pct", n=300)[0], None)
    h2.record(300_000, hsample(9))
    ck.check("ring wraps at 300 slots (t=300 s lands in slot 0)",
             h2.slots[0]["t_s"] == 300 and h2.get_series(300_000, "mem.pct", n=1)[0] == 9)
    ck.check("expired sample gone from full window",
             h2.get_slot(300_000, offset=299) is None)

    # latest-in-slot wins
    h3 = History()
    h3.record(1_500_000, hsample(10))
    h3.record(1_500_900, hsample(20))
    ck.eq("latest sample in same slot wins", h3.get_series(1_500_900, "mem.pct", n=2), [None, 20])
    ck.eq("only one sample per second slot", h3.get_series(1_500_900, "mem.pct", n=300).count(20), 1)

    # ---------------- leniency: clamping, wrong types, unknown, cores ----------------
    big_payload = {
        "v": 1,
        "cpu": {"total": 250.5, "cores": [-5, 150, 50, "x", True]},
        "mem": {"pct": 150, "level": 9, "app": -10, "wired": BYTES_MAX + 100,
                "compressed": 5, "swap_used": 0, "swap_total": 0},
        "disk": {"r": 10 ** 15, "w": -1, "rops": 10 ** 12, "wops": 5,
                 "free": BYTES_MAX + 5, "total": 0},
        "net": {"if": "a" * 20, "rx": 10 ** 15, "tx": -3, "rpk": 10 ** 12, "tpk": 7},
    }
    status, clamped = parse_metrics_body(jbytes(big_payload))
    ck.eq("range-overflow payload still accepted 200", status, 200)
    ck.eq("cpu.total clamped to 100.0", clamped["cpu"]["total"], 100.0)
    ck.eq("cores clamped to 0..100, wrong-typed entries null", clamped["cpu"]["cores"], [0, 100, 50, None, None])
    ck.eq("mem.pct clamped to 100", clamped["mem"]["pct"], 100)
    ck.eq("mem.level clamped to 2", clamped["mem"]["level"], 2)
    ck.eq("negative mem.app clamped to 0", clamped["mem"]["app"], 0)
    ck.eq("mem.wired clamped to 2^53", clamped["mem"]["wired"], BYTES_MAX)
    ck.eq("disk.r clamped to 1e12", clamped["disk"]["r"], DISK_RATE_MAX)
    ck.eq("negative disk.w clamped to 0", clamped["disk"]["w"], 0)
    ck.eq("disk.rops clamped to 1e9", clamped["disk"]["rops"], DISK_OPS_MAX)
    ck.eq("disk.free clamped to 2^53", clamped["disk"]["free"], BYTES_MAX)
    ck.eq("net.if truncated to 15 chars", clamped["net"]["if"], "a" * 15)
    ck.eq("net.rx clamped to 1e12", clamped["net"]["rx"], NET_RATE_MAX)
    ck.eq("negative net.tx clamped to 0", clamped["net"]["tx"], 0)
    ck.eq("net.rpk clamped to 1e9", clamped["net"]["rpk"], NET_PKT_MAX)
    status, neg_level = parse_metrics_body(jbytes({"v": 1, "mem": {"level": -2}}))
    ck.eq("negative mem.level clamped to 0", neg_level["mem"]["level"], 0)

    wrong = {"v": 1,
             "cpu": {"total": "50", "cores": "notalist"},
             "mem": {"pct": "55", "app": True, "level": None, "swap_total": 1.5},
             "disk": {"r": 1.5, "w": False},
             "net": {"if": 123, "rx": None, "tx": 5}}
    status, w = parse_metrics_body(jbytes(wrong))
    ck.eq("wrong-typed fields: sample still accepted 200", status, 200)
    ck.check("wrong-typed cpu.total/cores -> unavailable", w["cpu"]["total"] is None and w["cpu"]["cores"] is None)
    ck.check("wrong-typed mem fields -> unavailable, null level unavailable",
             w["mem"]["pct"] is None and w["mem"]["app"] is None
             and w["mem"]["swap_total"] is None and w["mem"]["level"] is None)
    ck.check("float/bool in int field -> unavailable", w["disk"]["r"] is None and w["disk"]["w"] is None)
    ck.check("wrong-typed net.if unavailable, rx null unavailable, good tx kept",
             w["net"]["if"] is None and w["net"]["rx"] is None and w["net"]["tx"] == 5)
    status, nonobj = parse_metrics_body(jbytes({"v": 1, "mem": 5, "cpu": [], "disk": "x", "net": 0}))
    ck.check("non-object groups accepted and stored unavailable",
             status == 200 and nonobj["mem"] is None and nonobj["cpu"] is None
             and nonobj["disk"] is None and nonobj["net"] is None)

    status, n50 = parse_metrics_body(jbytes({"v": 1, "cpu": {"total": 50}}))
    ck.eq("cpu.total integer 50 normalized to 50.0", n50["cpu"]["total"], 50.0)
    status, n123 = parse_metrics_body(jbytes({"v": 1, "cpu": {"total": 12.34}}))
    ck.eq("cpu.total rounded to 1 decimal (12.34 -> 12.3)", n123["cpu"]["total"], 12.3)

    unknown = {"v": 1, "foo": {"bar": 1}, "cpu": {"total": 10.0, "bogus": 5},
               "mem": {"pct": 50, "extra": "x"}, "gpu": {"pct": 99}}
    status, u = parse_metrics_body(jbytes(unknown))
    ck.eq("unknown fields ignored (accepted 200)", status, 200)
    ck.eq("unknown fields not stored",
          (sorted(u.keys()), sorted(u["cpu"].keys()), sorted(u["mem"].keys())),
          (["cpu", "disk", "mem", "net", "seq", "ts"], ["cores", "total"],
           ["app", "compressed", "level", "pct", "swap_total", "swap_used", "wired"]))

    forty = {"v": 1, "cpu": {"total": 1.0, "cores": list(range(1, 41))}}
    status, c40 = parse_metrics_body(jbytes(forty))
    ck.eq("cores beyond 32 ignored (first 32 kept)", c40["cpu"]["cores"], list(range(1, 33)))

    # net.if edge cases
    for name, val, want in (
        ("empty net.if -> unavailable", "", None),
        ("non-ASCII net.if -> unavailable", "e\u00f10", None),
        ("non-ASCII at 16th char -> unavailable", "a" * 15 + "\u00f1", None),
        ("20-char net.if truncated to 15", "b" * 20, "b" * 15),
        ("short net.if kept", "en1", "en1"),
        ("15-char net.if kept", "c" * 15, "c" * 15),
        ("null net.if -> unavailable", None, None),
    ):
        status, nn = parse_metrics_body(jbytes({"v": 1, "net": {"if": val}}))
        ck.check(name, status == 200 and nn["net"]["if"] == want, "got %r" % (nn["net"]["if"],))

    # ts / seq leniency
    status, m = parse_metrics_body(jbytes({"v": 1, "ts": "now", "seq": True}))
    ck.check("wrong-typed ts ignored, boolean seq ignored (not structural error)",
             status == 200 and m["ts"] is None and m["seq"] is None)
    status, m = parse_metrics_body(jbytes({"v": 1, "ts": 1234567890123, "seq": 0}))
    ck.check("integer ts and seq kept", status == 200 and m["ts"] == 1234567890123 and m["seq"] == 0)
    status, m = parse_metrics_body(jbytes({"v": 1, "seq": -5}))
    ck.check("negative seq clamped to 0", status == 200 and m["seq"] == 0)
    status, m = parse_metrics_body(jbytes({"v": 1, "seq": 1.5}))
    ck.check("float seq ignored", status == 200 and m["seq"] is None)

    # structural 400 table
    bad_cases = (
        ("malformed JSON", b"{not json"),
        ("empty body", b""),
        ("invalid UTF-8", b"\xff\xfe"),
        ("two JSON values", b'{"v":1}{"v":1}'),
        ("NaN token", b'{"v":1,"cpu":{"total":NaN}}'),
        ("Infinity token", b'{"v":1,"cpu":{"total":Infinity}}'),
        ("top-level array", b"[1,2]"),
        ("top-level string", b'"v"'),
        ("top-level null", b"null"),
        ("top-level number", b"1"),
        ("missing v", b'{"seq":1}'),
        ("v=2", b'{"v":2}'),
        ("v=0", b'{"v":0}'),
        ("v=1.0 float", b'{"v":1.0}'),
        ("v=true bool", b'{"v":true}'),
        ("v=\"1\" string", b'{"v":"1"}'),
        ("v=null", b'{"v":null}'),
    )
    for name, body in bad_cases:
        status, result = parse_metrics_body(body)
        ck.check("%s -> 400" % name, status == 400 and isinstance(result, str), "got %r %r" % (status, result))
    status, result = parse_metrics_body(b'{"v":1}')
    ck.check('minimal {"v":1} accepted', status == 200 and isinstance(result, dict))

    # ---------------- HTTP-level structural checks ----------------
    server, hstate, url = start_mock_server()
    try:
        parsed = urlparse(url)
        host, port = parsed.hostname, parsed.port

        def http_call(path, body=None, method="POST"):
            conn = HTTPConnection(host, port, timeout=2.0)
            try:
                conn.request(method, path, body=body, headers={"Content-Type": "application/json"})
                resp = conn.getresponse()
                data = resp.read()
                return resp.status, resp.getheader("Content-Type"), data
            finally:
                conn.close()

        s, ct, data = http_call("/metrics", b"{bad")
        obj = json.loads(data)
        ck.check("HTTP malformed JSON -> 400 application/json ok:false",
                 s == 400 and ct == "application/json" and obj.get("ok") is False and "err" in obj)
        s, _, data = http_call("/metrics", b'{"v":2}')
        ck.check("HTTP v=2 -> 400", s == 400 and json.loads(data).get("ok") is False)
        s, _, data = http_call("/metrics", jbytes({"v": 1}))
        ck.check("HTTP minimal sample -> 200 ok:true",
                 s == 200 and json.loads(data) == {"ok": True})
        exact = b'{"v":1,"pad":"' + b"x" * 1008 + b'"}'
        s_exact, _, _ = http_call("/metrics", exact)
        ck.check("HTTP body exactly 1024 bytes accepted", len(exact) == 1024 and s_exact == 200)
        over = b'{"v":1,"pad":"' + b"x" * 1009 + b'"}'
        s_over, _, data_over = http_call("/metrics", over)
        ck.check("HTTP body 1025 bytes -> 413 ok:false",
                 len(over) == 1025 and s_over == 413 and json.loads(data_over).get("ok") is False)
        s, _, _ = http_call("/other", b'{"v":1}')
        ck.eq("HTTP POST /other -> 404", s, 404)
        s, _, _ = http_call("/metrics", None, method="GET")
        ck.eq("HTTP GET /metrics -> 404", s, 404)
    finally:
        stop_mock_server(server)

    # ---------------- HTTP integration: every scenario ----------------
    all_sizes = []

    def collect(res):
        all_sizes.extend(r["bytes"] for r in res)

    def strict_all(res):
        errs = []
        for r in res:
            errs.extend("seq=%s: %s" % (r["seq"], e) for e in validate_strict_payload(r["raw"]))
        return errs

    # normal (with JSONL record file)
    with tempfile.TemporaryDirectory() as td:
        rec_path = os.path.join(td, "normal.jsonl")
        nstate = MockState()
        server, nstate, url = start_mock_server(state=nstate, record_path=rec_path)
        try:
            res_normal = run_sender(url, scenario="normal", interval=0.0, seconds=4, cores=8, timeout=2.0)
        finally:
            stop_mock_server(server)
        with open(rec_path, encoding="utf-8") as fh:
            rec_lines = [json.loads(line) for line in fh if line.strip()]
    collect(res_normal)
    ck.check("integration normal: every POST 200", all(r["status"] == 200 for r in res_normal),
             str([r["status"] for r in res_normal]))
    errs = strict_all(res_normal)
    ck.check("integration normal: strict schema valid", not errs, "; ".join(errs[:3]))
    size_normal = res_normal[0]["bytes"]
    PAYLOAD_SIZES["normal"] = size_normal
    ck.check("integration normal: payload 300..500 bytes (8 cores)",
             300 <= size_normal <= 500, "size=%d" % size_normal)
    p0 = json.loads(res_normal[0]["raw"])
    ck.check("normal payload has all groups/fields and 8 cores",
             sorted(p0.keys()) == ["cpu", "disk", "mem", "net", "seq", "ts", "v"]
             and sorted(p0["cpu"].keys()) == ["cores", "total"] and len(p0["cpu"]["cores"]) == 8
             and sorted(p0["mem"].keys()) == ["app", "compressed", "level", "pct", "swap_total", "swap_used", "wired"]
             and sorted(p0["disk"].keys()) == ["free", "r", "rops", "total", "w", "wops"]
             and sorted(p0["net"].keys()) == ["if", "rpk", "rx", "tpk", "tx"])
    ck.check("normal: ts/seq present, seq 0..3, v=1",
             p0["v"] == 1 and p0["ts"] > 0 and [r["seq"] for r in res_normal] == [0, 1, 2, 3])
    last_slot = nstate.history.get_series(nstate.last_seen_ms, "cpu.total", n=1)[0]
    ck.check("normal: accepted sample stored in history (cpu.total not None)", last_slot is not None)
    ck.check("normal: JSONL record has one object per POST with required keys",
             len(rec_lines) == 4 and all(
                 r["status"] == 200 and r["bytes"] == len(r["raw"].encode("utf-8"))
                 and {"t_ms", "status", "bytes", "raw"} <= set(r)
                 for r in rec_lines))

    # zeros
    zstate = MockState()
    server, zstate, url = start_mock_server(state=zstate)
    try:
        res_zeros = run_sender(url, scenario="zeros", interval=0.0, seconds=2, cores=8, timeout=2.0)
    finally:
        stop_mock_server(server)
    collect(res_zeros)
    ck.check("integration zeros: every POST 200", all(r["status"] == 200 for r in res_zeros))
    errs = strict_all(res_zeros)
    ck.check("integration zeros: strict schema valid", not errs, "; ".join(errs[:3]))
    zs = zstate.history.get_slot(zstate.last_seen_ms)
    zser = zs["series"] if zs else {}
    ck.check("zeros stored as measured zeros (not gaps): mem.pct/disk.total/swap_total/level 0, net.if en0",
             zser.get("mem.pct") == 0 and zser.get("disk.total") == 0
             and zser.get("mem.swap_total") == 0 and zser.get("mem.level") == 0
             and zser.get("cpu.total") == 0.0 and zser.get("net.if") == "en0"
             and all(v is not None for v in zser.values()))
    ck.eq("zeros: cores all zero, 8 entries", zser.get("cpu.cores"), [0] * 8)
    PAYLOAD_SIZES["zeros"] = res_zeros[0]["bytes"]

    # max
    mstate = MockState()
    server, mstate, url = start_mock_server(state=mstate)
    try:
        res_max = run_sender(url, scenario="max", interval=0.0, seconds=1, timeout=2.0)
    finally:
        stop_mock_server(server)
    collect(res_max)
    ck.check("integration max: every POST 200", all(r["status"] == 200 for r in res_max))
    errs = strict_all(res_max)
    ck.check("integration max: strict schema valid", not errs, "; ".join(errs[:3]))
    PAYLOAD_SIZES["max"] = res_max[0]["bytes"]
    mx = mstate.history.get_slot(mstate.last_seen_ms)["sample"]
    ck.check("max stored at documented caps",
             mx["cpu"]["total"] == 100.0 and mx["cpu"]["cores"] == [100] * 32
             and mx["mem"]["pct"] == 100 and mx["mem"]["level"] == 2
             and mx["mem"]["app"] == BYTES_MAX and mx["mem"]["swap_total"] == BYTES_MAX
             and mx["disk"]["r"] == DISK_RATE_MAX and mx["disk"]["rops"] == DISK_OPS_MAX
             and mx["disk"]["free"] == BYTES_MAX and mx["disk"]["total"] == BYTES_MAX
             and len(mx["net"]["if"]) == 15 and mx["net"]["rx"] == NET_RATE_MAX
             and mx["net"]["rpk"] == NET_PKT_MAX)

    # missing (7 variants)
    mistate = MockState()
    server, mistate, url = start_mock_server(state=mistate)
    try:
        res_missing = run_sender(url, scenario="missing", interval=0.0, seconds=7, cores=8, timeout=2.0)
    finally:
        stop_mock_server(server)
    collect(res_missing)
    ck.check("integration missing: every POST 200", all(r["status"] == 200 for r in res_missing))
    errs = strict_all(res_missing)
    ck.check("integration missing: strict schema valid", not errs, "; ".join(errs[:3]))
    mi = []
    for r in res_missing:
        _s, norm = parse_metrics_body(r["raw"])
        mi.append((json.loads(r["raw"]), norm, flatten(norm)))
    ck.check("missing v1: cpu group absent stored unavailable (None, not 0)",
             "cpu" not in mi[0][0] and mi[0][2]["cpu.total"] is None and mi[0][2]["cpu.cores"] is None)
    ck.check("missing v2: cpu.cores null, cpu.total present",
             mi[1][0]["cpu"]["cores"] is None and mi[1][2]["cpu.cores"] is None and mi[1][2]["cpu.total"] is not None)
    ck.check("missing v3: mem group absent stored unavailable",
             "mem" not in mi[2][0] and all(mi[2][2][k] is None for k in ("mem.pct", "mem.level", "mem.app")))
    ck.check("missing v4: disk group absent stored unavailable",
             "disk" not in mi[3][0] and all(mi[3][2][k] is None for k in ("disk.r", "disk.w", "disk.free", "disk.total")))
    ck.check("missing v5: net group absent stored unavailable",
             "net" not in mi[4][0] and all(mi[4][2][k] is None for k in ("net.if", "net.rx", "net.rpk")))
    ck.check("missing v6: only v,ts,seq; every series unavailable",
             set(mi[5][0].keys()) == {"v", "ts", "seq"} and all(v is None for v in mi[5][2].values()))
    ck.check("missing v7: mixed nulls gap only their series",
             mi[6][2]["mem.pct"] is None and mi[6][2]["disk.r"] is None and mi[6][2]["net.rpk"] is None
             and mi[6][2]["mem.level"] is not None and mi[6][2]["disk.w"] is not None and mi[6][2]["net.rx"] is not None)
    hm = History()
    for idx, (_raw, norm, _flat) in enumerate(mi):
        hm.record((10 + idx) * 1000, norm)
    ck.check("missing variants stored in history slots: absent series gaps, present series intact",
             hm.get_series(10_000, "cpu.total", n=1)[0] is None
             and hm.get_series(11_000, "cpu.total", n=1)[0] is not None
             and hm.get_series(16_000, "mem.pct", n=1)[0] is None
             and hm.get_series(16_000, "disk.r", n=1)[0] is None
             and hm.get_series(16_000, "net.rpk", n=1)[0] is None
             and hm.get_series(16_000, "mem.level", n=1)[0] is not None)

    # gap scenario: same session, seq continues, online -> offline
    gstate = MockState()
    server, gstate, url = start_mock_server(state=gstate)
    try:
        res_gap = run_sender(url, scenario="gap", interval=0.05, gap_seconds=3.2, pre=2, post=2,
                             cores=8, timeout=2.0)
    finally:
        stop_mock_server(server)
    collect(res_gap)
    ck.check("integration gap: every POST 200", all(r["status"] == 200 for r in res_gap))
    errs = strict_all(res_gap)
    ck.check("integration gap: strict schema valid", not errs, "; ".join(errs[:3]))
    ck.eq("gap: same session seq continues across silence", [r["seq"] for r in res_gap], [0, 1, 2, 3])
    trans = [t["to"] for t in gstate.transitions]
    ck.check("gap episode produces online->offline",
             trans == ["online", "offline", "online"],
             "transitions=%s" % trans)
    ck.check("gap: post-gap posts are >= 3000 ms newer than last pre-gap post",
             res_gap[2]["ts"] - res_gap[1]["ts"] >= 3000)
    offline_t = [t["t_ms"] for t in gstate.transitions if t["to"] == "offline"]
    ck.check("gap: offline transition observed >= 3000 ms after first online sample",
             len(offline_t) == 1 and offline_t[0] - gstate.transitions[0]["t_ms"] >= 3000)

    # reconnect scenario: fresh session, seq resets to 0, offline -> online
    rstate = MockState()
    server, rstate, url = start_mock_server(state=rstate)
    try:
        res_rec = run_sender(url, scenario="reconnect", interval=0.05, gap_seconds=3.2, pre=2, post=2,
                             cores=8, timeout=2.0)
    finally:
        stop_mock_server(server)
    collect(res_rec)
    ck.check("integration reconnect: every POST 200", all(r["status"] == 200 for r in res_rec))
    errs = strict_all(res_rec)
    ck.check("integration reconnect: strict schema valid", not errs, "; ".join(errs[:3]))
    ck.eq("reconnect: fresh session seq resets to 0", [r["seq"] for r in res_rec], [0, 1, 0, 1])
    ck.check("reconnect: new ts after silence", res_rec[2]["ts"] - res_rec[1]["ts"] >= 3000
             and res_rec[2]["ts"] > res_rec[0]["ts"])
    trans_r = [t["to"] for t in rstate.transitions]
    ck.check("reconnect produces offline->online",
             trans_r == ["online", "offline", "online"],
             "transitions=%s" % trans_r)
    ck.check("reconnect: offline transition logged before the post-gap online transition",
             len(rstate.transitions) == 3
             and rstate.transitions[1]["to"] == "offline"
             and rstate.transitions[2]["to"] == "online"
             and rstate.transitions[2]["t_ms"] - rstate.transitions[0]["t_ms"] >= 3000)

    # every emitted payload across all scenarios <= 1024 bytes
    ck.check("every emitted payload <= 1024 bytes",
             len(all_sizes) > 0 and max(all_sizes) <= MAX_BODY,
             "count=%d max=%s" % (len(all_sizes), max(all_sizes) if all_sizes else None))

    print("INFO payload sizes: normal=%s zeros=%s max=%s min=%s max_all=%s" % (
        PAYLOAD_SIZES.get("normal"), PAYLOAD_SIZES.get("zeros"), PAYLOAD_SIZES.get("max"),
        min(all_sizes) if all_sizes else None, max(all_sizes) if all_sizes else None))

    elapsed = time.monotonic() - t0
    print("self-test: %d passed, %d failed, %d checks in %.1f s" % (
        ck.passed, ck.failed, ck.passed + ck.failed, elapsed))
    if ck.failures:
        print("failures:")
        for name, detail in ck.failures:
            print("  - %s%s" % (name, (": " + detail) if detail else ""))
    return 0 if ck.failed == 0 else 1


# ---------------------------------------------------------------------------
# CLI
# ---------------------------------------------------------------------------

SCENARIO_HELP = (
    ("normal", "plausible varying values over post index i, all fields present, 8 cores (--cores)"),
    ("zeros", "every numeric 0 (disk.total 0, swap_total 0, level 0, if \"en0\")"),
    ("max", "every numeric at documented max, 32 cores all 100, 15-char net.if"),
    ("missing", "cycles 7 variants: absent group, null field, v/ts/seq only, mixed nulls"),
    ("gap", "pre normal posts, silence, normal posts; same session, seq continues"),
    ("reconnect", "pre normal posts, silence, fresh session, seq resets to 0"),
)


def print_scenarios():
    for name, text in SCENARIO_HELP:
        print("%-9s %s" % (name, text))


def make_arg_parser():
    p = argparse.ArgumentParser(
        description="Send or receive contract-v1 metrics payloads (HTTP POST /metrics).")
    p.add_argument("--url", help="receiver URL, e.g. http://127.0.0.1:8086/metrics")
    p.add_argument("--scenario", choices=SCENARIOS, default="normal")
    p.add_argument("--interval", type=float, default=1.0,
                   help="seconds between posts; first post is immediate (default 1.0)")
    p.add_argument("--seconds", type=int, default=30,
                   help="number of POSTs for normal/zeros/max/missing (default 30); ignored for gap/reconnect")
    p.add_argument("--cores", type=int, default=8,
                   help="logical core count for normal/zeros/missing (default 8, range 1..32)")
    p.add_argument("--gap-seconds", type=float, default=None,
                   help="silence between pre and post phases (gap default 10, reconnect default 5)")
    p.add_argument("--pre", type=int, default=None,
                   help="normal posts before silence (gap default 5, reconnect default 3)")
    p.add_argument("--post", type=int, default=None,
                   help="normal posts after silence (default 5)")
    p.add_argument("--timeout", type=float, default=1.0, help="per-POST HTTP timeout in seconds (default 1.0)")
    p.add_argument("--list", action="store_true", help="list scenarios and exit")
    p.add_argument("--self-test", action="store_true", help="run unit and loopback HTTP checks and exit")
    p.add_argument("--mock-server", action="store_true",
                   help="run the mock receiver on 127.0.0.1 and log one line per POST")
    p.add_argument("--port", type=int, default=8086, help="mock server port (default 8086)")
    p.add_argument("--record", default=None, metavar="FILE",
                   help="with --mock-server: append one JSON object per POST to FILE")
    return p


def main(argv=None):
    parser = make_arg_parser()
    args = parser.parse_args(argv)
    if args.self_test:
        return run_self_test()
    if args.list:
        print_scenarios()
        return 0
    if args.mock_server:
        return run_mock_server(args.port, args.record)
    if not args.url:
        parser.error("--url is required unless --self-test, --list or --mock-server is given")
    if args.interval < 0:
        parser.error("--interval must be >= 0")
    if args.timeout <= 0:
        parser.error("--timeout must be > 0")
    if not (1 <= args.cores <= CORES_MAX):
        parser.error("--cores must be in 1..32")
    if args.scenario in ("gap", "reconnect"):
        gap = args.gap_seconds if args.gap_seconds is not None else (10.0 if args.scenario == "gap" else 5.0)
        pre = args.pre if args.pre is not None else (5 if args.scenario == "gap" else 3)
        post = args.post if args.post is not None else 5
        if gap <= 0 or pre < 1 or post < 1:
            parser.error("--gap-seconds, --pre and --post must be positive")
    else:
        if args.seconds < 1:
            parser.error("--seconds must be >= 1")
    try:
        results = run_sender(
            args.url, scenario=args.scenario, interval=args.interval, seconds=args.seconds,
            cores=args.cores, gap_seconds=args.gap_seconds, pre=args.pre, post=args.post,
            timeout=args.timeout,
            log=lambda r: print("scenario=%s seq=%d status=%s bytes=%d ok=%s" % (
                r["scenario"], r["seq"], r["status"], r["bytes"], r["ok"]), flush=True))
    except ValueError as exc:
        parser.error(str(exc))
    failed = sum(1 for r in results if not r["ok"])
    print("sent %d posts, %d failed" % (len(results), failed), flush=True)
    return 0 if failed == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
