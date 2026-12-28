# Metrics wire contract v1

Normative contract between the host sender (macOS) and the display board
(ESP32-2432S028, "Cheap Yellow Display"). Version 1.

## Transport

- One HTTP `POST` per sample to `http://<board>/metrics` (port 80), or to the
  persistent HTTP/1.1 endpoint `http://<board>:81/metrics` described below.
- Port 80 `/metrics` behaviour is unchanged: `Connection: close` is allowed
  and all existing endpoints and responses keep their meaning.
- Header `Content-Type: application/json` (the board does not require an exact
  match, but the sender always sends it).
- Body: **compact JSON** (`separators` are `,` and `:`), UTF-8, one JSON
  object, **at most 1024 bytes**, no auth.
- Default rate: 1 Hz (1 sample per second).
- The board binds message history to **monotonic arrival time**, not to `ts`.

### Responses

| Status | Body | Meaning |
| --- | --- | --- |
| 200 | `{"ok":true}` | sample accepted |
| 400 | `{"ok":false,"err":"..."}` | malformed JSON, non-object top level, missing or non-integer `v`, or `v != 1` |
| 413 | `{"ok":false,"err":"..."}` | body larger than 1024 bytes |

Sender treats any `2xx` status as accepted; any non-`2xx` status, timeout or
connection error is a failed POST.

### Persistent endpoint (port 81)

`POST /metrics` on port 81 is an optional persistent transport. It accepts the
same JSON body, enforces the same 1024-byte limit and returns the same status
codes and JSON bodies as port 80.

- Request carries `Content-Length`; body is at most 1024 bytes.
- Response carries `Content-Length` and `Connection: keep-alive`. Requests on
  one connection are sequential (one response completes before the next
  request on that connection); no pipelining.
- Idle connections are closed by the board after 10 s.
- The board serves up to 4 simultaneous clients on port 81.
- A sender may keep up to 2 persistent connections (one per sender worker).
- The board may still send `Connection: close` or close a connection at any
  time; senders reconnect transparently. Receivers that only close after each
  response (`Connection: close` on port 80) remain compatible.

### Sender behaviour

- Default POST timeout is 1.5 s; the timeout applies to each POST.
- Sampling runs on a fixed 1 Hz monotonic tick independent of POST latency:
  each tick samples and queues one POST, and a slow or timed-out POST never
  delays the next tick. With `--samples N` the sender waits for all N
  attempts before returning; the exit status is 0 only if the last attempted
  POST (`seq` N-1) was accepted.
- POSTs run asynchronously on up to 2 persistent HTTP/1.1 keep-alive
  connections (`Connection: keep-alive`), each sending sequential requests
  and reusing the connection across responses.
- On server close, timeout or any error the connection is closed and
  reopened on the next POST. `.local` names are resolved IPv4-only and
  re-resolved on reconnect, while the `Host` header keeps the hostname.
- Failed POSTs are not retried; the next tick sends the next `seq`.
- The persistent URL is `http://HOST:81/metrics`; `http://HOST/metrics` on
  port 80 still works unchanged.

## Top-level object

| Field | Type | Required | Meaning |
| --- | --- | --- | --- |
| `v` | integer, exactly `1` | yes | schema version. JSON booleans (`true`, `false`) and floats (`1.0`) are rejected with 400 |
| `ts` | integer >= 0 | no | Unix epoch milliseconds. Wrong type is ignored (not a 400). Board does not use it for history |
| `seq` | integer >= 0 | no | per-session counter starting at 0, +1 per attempted POST, resets on sender restart. Booleans are rejected as a value (ignored, not a 400); wrong type ignored |

## Metric groups and fields

Every group and every field is optional. Absent group, `null` group, absent
field and `null` field all mean **unavailable** (a gap). `0` means a measured
zero.

### `cpu`

| Field | Type | Range | Meaning |
| --- | --- | --- | --- |
| `total` | number | 0..100 | percent active, rounded to 0.1, at most 1 decimal |
| `cores` | array of integers | each 0..100, at most 32 entries | per logical core, rounded |

### `mem`

| Field | Type | Range | Meaning |
| --- | --- | --- | --- |
| `pct` | integer | 0..100 | `100 - kern.memorystatus_level` |
| `level` | integer enum | 0, 1, 2 | 0 normal, 1 warning, 2 critical (kernel `1/2/4` mapped to `0/1/2`; `null` when unavailable) |
| `app` | integer | bytes, 0..2^53 | app memory |
| `wired` | integer | bytes, 0..2^53 | wired memory |
| `compressed` | integer | bytes, 0..2^53 | compressed memory |
| `swap_used` | integer | bytes, 0..2^53 | swap in use |
| `swap_total` | integer | bytes, 0..2^53 | swap capacity |

`app + wired + compressed` is the used memory used to normalize the stacked
bar. `swap_total: 0` is stored as numeric `0`, but the display treats the swap
ratio as unavailable (no division). `swap_used: 0` with `swap_total > 0` is a
measured zero.

### `disk`

| Field | Type | Range | Meaning |
| --- | --- | --- | --- |
| `r` | integer | bytes/s, 0..10^12 | read throughput |
| `w` | integer | bytes/s, 0..10^12 | write throughput |
| `rops` | integer | ops/s, 0..10^9 | read operations per second |
| `wops` | integer | ops/s, 0..10^9 | write operations per second |
| `free` | integer | bytes, 0..2^53 | free space |
| `total` | integer | bytes, 0..2^53 | capacity |

If `free > total` the bar clamps to 100%. `total: 0` makes the ratio
unavailable (numeric 0 is still stored as `0`).

### `net`

| Field | Type | Range | Meaning |
| --- | --- | --- | --- |
| `if` | string | 1..15 ASCII characters | interface name; empty or non-ASCII means unavailable; longer names are truncated to 15 |
| `rx` | integer | bytes/s, 0..10^12 | receive throughput |
| `tx` | integer | bytes/s, 0..10^12 | transmit throughput |
| `rpk` | integer | packets/s, 0..10^9 | received packets per second |
| `tpk` | integer | packets/s, 0..10^9 | transmitted packets per second |

## Units and numeric rules

- Display units are SI (1000-based): KB/MB/GB, not KiB/MiB.
- JSON integers carry no decimal point and no exponent (`1000`, not `1e3` or
  `1000.0`). `NaN` and `Infinity` are never valid.
- `cpu.total` is the only field that may carry a fractional value, with at
  most one decimal place.
- Byte counts reach 2^53 (9,007,199,254,740,992), which exceeds 32-bit.

## Receiver leniency

Only the structural errors above produce `400` (malformed JSON, non-object top
level, missing/non-integer `v`, `v != 1`); oversize produces `413`. Everything
else in an accepted sample is handled leniently:

- wrong-typed field or group: that field/group becomes unavailable (`null`),
  the sample is still accepted;
- values above or below the documented range: clamped into range;
- negative values: clamped to 0;
- unknown fields and groups: ignored;
- `cpu.cores` with more than 32 entries: entries beyond 32 are ignored.

Any `200` response refreshes the board's last-seen time and records a sample,
even when all metric fields are missing. Rejected `400`/`413` requests do not
refresh last-seen.

## Offline and gap semantics

- The board is **online** once at least one POST has been accepted and
  `elapsed = now - last_seen < 3000` monotonic milliseconds.
- It is **offline** at `elapsed >= 3000` ms. Use a wrap-safe unsigned 32-bit
  subtraction: `(uint32_t)(now_ms - last_seen_ms) < 3000`.
- Never received: offline from boot.
- Rejected (`400`/`413`) requests do not refresh `last_seen`; the next `200`
  brings it back online.
- Going offline does not clear the screen: after an accepted sample, the
  overview firmware keeps the last sample visible and shows a held/frozen
  state (see `firmware/README.md`). The wire states and endpoints above are
  unchanged.

### History ring

- 300 one-second slots (5 minutes).
- Slot index is `floor(monotonic_ms / 1000) mod 300`.
- An accepted POST writes the current slot; if several samples land in the
  same slot, the latest wins.
- An unwritten slot is a **gap**. A written slot with a `null` metric is a gap
  for that series only.
- Gaps are never zero-filled or interpolated. Line charts break at gaps.
  Measured zeros plot at zero.

## ESP32 parse notes

- Read the body into a fixed 1025-byte buffer and reject (413) anything larger
  than 1024 bytes. Do not accept truncated JSON.
- Parse into a fixed struct, not dynamic containers. Check only the structural
  rules above before accepting.
- Parse 64-bit byte counts (`mem.*`, `disk.free`, `disk.total`) as `int64_t`
  or `double`: values up to 2^53 do not fit in 32-bit. Rate and ops fields fit
  in unsigned 32-bit after clamping, but parsing as 64-bit is simpler.
- Clamp every field into its documented range; treat wrong JSON types as
  unavailable rather than rejecting the sample.
- Use the same fixed-size one-byte/slot ring for history; store slot seconds
  (or a validity flag) alongside the sample so stale and wrapped slots read as
  gaps.

## Example payloads

Real output from `tools/fake_sender.py`. `ts` and `seq` vary per run (so byte
sizes can shift by a byte or two when `ts`/`seq` digits change); the byte sizes
below are for the shown strings.

Normal (`normal`, 8 cores, index 0, 381 bytes):

```json
{"v":1,"ts":1798381668547,"seq":0,"cpu":{"total":10.3,"cores":[5,12,19,26,33,40,47,54]},"mem":{"pct":40,"level":0,"app":12345678901,"wired":3456789012,"compressed":1234567890,"swap_used":123456789,"swap_total":4294967296},"disk":{"r":1234567,"w":2345678,"rops":120,"wops":340,"free":123456789012,"total":494384795648},"net":{"if":"en0","rx":123456,"tx":234567,"rpk":120,"tpk":230}}
```

Zeros (`zeros`, 8 cores, 275 bytes):

```json
{"v":1,"ts":1798381668590,"seq":0,"cpu":{"total":0.0,"cores":[0,0,0,0,0,0,0,0]},"mem":{"pct":0,"level":0,"app":0,"wired":0,"compressed":0,"swap_used":0,"swap_total":0},"disk":{"r":0,"w":0,"rops":0,"wops":0,"free":0,"total":0},"net":{"if":"en0","rx":0,"tx":0,"rpk":0,"tpk":0}}
```

Maximum (`max`, 32 cores, 592 bytes):

```json
{"v":1,"ts":1798381668632,"seq":0,"cpu":{"total":100.0,"cores":[100,100,100,100,100,100,100,100,100,100,100,100,100,100,100,100,100,100,100,100,100,100,100,100,100,100,100,100,100,100,100,100]},"mem":{"pct":100,"level":2,"app":9007199254740992,"wired":9007199254740992,"compressed":9007199254740992,"swap_used":9007199254740992,"swap_total":9007199254740992},"disk":{"r":1000000000000,"w":1000000000000,"rops":1000000000,"wops":1000000000,"free":9007199254740992,"total":9007199254740992},"net":{"if":"en0123456789xyz","rx":1000000000000,"tx":1000000000000,"rpk":1000000000,"tpk":1000000000}}
```

Missing fields (`missing` cycles 7 variants; all return 200):

Variant 1, `cpu` group absent (327 bytes):

```json
{"v":1,"ts":1798381668674,"seq":0,"mem":{"pct":40,"level":0,"app":12345678901,"wired":3456789012,"compressed":1234567890,"swap_used":123456789,"swap_total":4294967296},"disk":{"r":1234567,"w":2345678,"rops":120,"wops":340,"free":123456789012,"total":494384795648},"net":{"if":"en0","rx":123456,"tx":234567,"rpk":120,"tpk":230}}
```

Variant 2, `cpu.cores: null` (361 bytes):

```json
{"v":1,"ts":1798381668676,"seq":1,"cpu":{"total":17.3,"cores":null},"mem":{"pct":43,"level":0,"app":12346727477,"wired":3457051156,"compressed":1235092178,"swap_used":124505365,"swap_total":4294967296},"disk":{"r":1345678,"w":2567900,"rops":123,"wops":345,"free":123455740436,"total":494384795648},"net":{"if":"en0","rx":133456,"tx":254567,"rpk":122,"tpk":234}}
```

Variant 3, `mem` absent (248 bytes); variant 4, `disk` absent (286 bytes);
variant 5, `net` absent (318 bytes);

Variant 6, only `v`, `ts`, `seq` (34 bytes):

```json
{"v":1,"ts":1798381668677,"seq":5}
```

Variant 7, mixed individual nulls `mem.pct`, `disk.r`, `net.rpk` (381 bytes):

```json
{"v":1,"ts":1798381668677,"seq":6,"cpu":{"total":52.3,"cores":[83,90,97,3,10,17,24,31]},"mem":{"pct":null,"level":0,"app":12351970357,"wired":3458361876,"compressed":1237713618,"swap_used":129748245,"swap_total":4294967296},"disk":{"r":null,"w":3679010,"rops":138,"wops":370,"free":123450497556,"total":494384795648},"net":{"if":"en0","rx":183456,"tx":354567,"rpk":null,"tpk":254}}
```

Measured emitted payload sizes: normal 381 bytes (8 cores), zeros 275, max 592,
smallest 34 (variant 6), largest 592; every emitted payload is <= 1024 bytes.

## Fake sender

`tools/fake_sender.py` is a public, Python 3 standard-library-only tool that
sends contract-v1 payloads and includes a mock receiver and self-test.

```sh
# list scenarios
python3 tools/fake_sender.py --list

# send normal samples to a board at 1 Hz for 30 s
python3 tools/fake_sender.py --url http://<board>/metrics --scenario normal --seconds 30

# run the mock receiver on loopback + log every POST
python3 tools/fake_sender.py --mock-server --port 8086

# record every received POST as one JSON object per line
python3 tools/fake_sender.py --mock-server --port 8086 --record post.jsonl

# in another terminal, send to the mock receiver
python3 tools/fake_sender.py --url http://127.0.0.1:8086/metrics --scenario zeros --seconds 5

# gap: 5 normal posts, 10 s silence, 5 normal posts (seq continues)
python3 tools/fake_sender.py --url http://127.0.0.1:8086/metrics --scenario gap

# reconnect: 3 normal posts, 5 s silence, 5 normal posts (fresh session, seq resets to 0)
python3 tools/fake_sender.py --url http://127.0.0.1:8086/metrics --scenario reconnect

# unit + loopback HTTP integration checks
python3 tools/fake_sender.py --self-test
```

Options: `--url`, `--scenario {normal,zeros,max,missing,gap,reconnect}`,
`--interval` (default 1.0, first post immediate), `--seconds` (default 30 for
normal/zeros/max/missing; ignored for gap/reconnect), `--cores` (default 8),
`--gap-seconds` (gap default 10, reconnect default 5), `--pre`/`--post` (gap
defaults 5/5, reconnect defaults 3/5), `--timeout` (default 1.0), `--list`,
`--self-test`, `--mock-server --port` (default 8086), `--record FILE`.

The mock receiver listens on `127.0.0.1` only, serves `POST /metrics` (404
otherwise), enforces this contract, tracks last-seen/online transitions and the
300-slot history, and prints one line per POST (status, bytes, seq,
online/offline transition). Values are deterministic (no randomness). Send
mode exits nonzero if any POST fails.

## Versioning and forward compatibility

- `v` is mandatory and currently must be exactly `1` (integer). Any other
  value, missing or non-integer `v` is rejected with `400`.
- Unknown top-level fields, unknown groups and unknown fields inside groups are
  ignored, so new optional fields can be added without a version bump as long
  as existing fields keep their meaning.
- Removing a field, changing its type/range/unit, or changing base semantics
  requires a new version number (`v: 2`). A v1 receiver rejects such samples
  with `400 {"ok":false,"err":"..."}`.
- Senders should keep emitting only v1 fields until the board advertises v2.
