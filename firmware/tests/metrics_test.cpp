#include "metrics.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

using cmm::MetricsSample;
using cmm::MetricsStore;
using cmm::ParseResult;

static int g_passed = 0;
static int g_failed = 0;

static void check(bool cond, const char* name) {
  if (cond) {
    g_passed++;
  } else {
    g_failed++;
    fprintf(stderr, "FAIL %s\n", name);
  }
}

static const uint32_t kAllSeriesMask = (1u << 22) - 1u;
static const uint32_t kMemMask =
    cmm::kMemPct | cmm::kMemLevel | cmm::kMemApp | cmm::kMemWired |
    cmm::kMemCompressed | cmm::kMemSwapUsed | cmm::kMemSwapTotal;
static const uint32_t kDiskMask = cmm::kDiskR | cmm::kDiskW | cmm::kDiskRops |
                                  cmm::kDiskWops | cmm::kDiskFree |
                                  cmm::kDiskTotal;
static const uint32_t kNetMask =
    cmm::kNetIf | cmm::kNetRx | cmm::kNetTx | cmm::kNetRpk | cmm::kNetTpk;
static const uint32_t kCpuMask = cmm::kCpuTotal | cmm::kCpuCores;
static const uint64_t kBytesMax = 9007199254740992ULL;

static ParseResult parse_bytes(const char* body, size_t len, MetricsSample& out) {
  return cmm::parse_metrics(body, len, out);
}

static ParseResult parse_str(const char* body, MetricsSample& out) {
  return parse_bytes(body, strlen(body), out);
}

static void check_ok(const char* name, const char* body, MetricsSample& out) {
  ParseResult r = parse_str(body, out);
  if (r != ParseResult::Ok) {
    char msg[160];
    snprintf(msg, sizeof msg, "%s (got status %d)", name,
             cmm::parse_result_status(r));
    check(false, msg);
    return;
  }
  check(true, name);
}

static void check_parse_result(const char* name, const char* body, size_t len,
                               ParseResult want) {
  MetricsSample s;
  ParseResult r = parse_bytes(body, len, s);
  if (r != want) {
    char msg[160];
    snprintf(msg, sizeof msg, "%s (got %d, want %d)", name, (int)r, (int)want);
    check(false, msg);
    return;
  }
  check(true, name);
}

static void check_bad(const char* name, const char* body, ParseResult want) {
  check_parse_result(name, body, strlen(body), want);
}

static bool all_cores_unavailable(const MetricsSample& s) {
  for (uint8_t i = 0; i < cmm::kMaxCores; i++) {
    if (s.cores[i] != cmm::kCoreUnavailable) return false;
  }
  return true;
}

static bool sample_is_reset(const MetricsSample& s) {
  if (s.flags != 0) return false;
  if (s.mem_app || s.mem_wired || s.mem_compressed || s.mem_swap_used ||
      s.mem_swap_total || s.disk_r || s.disk_w || s.disk_free ||
      s.disk_total || s.net_rx || s.net_tx || s.ts || s.seq ||
      s.disk_rops || s.disk_wops || s.net_rpk || s.net_tpk ||
      s.cpu_total_x10 || s.core_count || s.mem_pct || s.mem_level)
    return false;
  if (!all_cores_unavailable(s)) return false;
  for (size_t i = 0; i < sizeof s.net_if; i++) {
    if (s.net_if[i] != 0) return false;
  }
  return true;
}

// Exact payloads from docs/protocol.md.
static const char* kNormal =
    R"({"v":1,"ts":1798381668547,"seq":0,"cpu":{"total":10.3,"cores":[5,12,19,26,33,40,47,54]},"mem":{"pct":40,"level":0,"app":12345678901,"wired":3456789012,"compressed":1234567890,"swap_used":123456789,"swap_total":4294967296},"disk":{"r":1234567,"w":2345678,"rops":120,"wops":340,"free":123456789012,"total":494384795648},"net":{"if":"en0","rx":123456,"tx":234567,"rpk":120,"tpk":230}})";

static const char* kZeros =
    R"({"v":1,"ts":1798381668590,"seq":0,"cpu":{"total":0.0,"cores":[0,0,0,0,0,0,0,0]},"mem":{"pct":0,"level":0,"app":0,"wired":0,"compressed":0,"swap_used":0,"swap_total":0},"disk":{"r":0,"w":0,"rops":0,"wops":0,"free":0,"total":0},"net":{"if":"en0","rx":0,"tx":0,"rpk":0,"tpk":0}})";

static const char* kMax =
    R"({"v":1,"ts":1798381668632,"seq":0,"cpu":{"total":100.0,"cores":[100,100,100,100,100,100,100,100,100,100,100,100,100,100,100,100,100,100,100,100,100,100,100,100,100,100,100,100,100,100,100,100]},"mem":{"pct":100,"level":2,"app":9007199254740992,"wired":9007199254740992,"compressed":9007199254740992,"swap_used":9007199254740992,"swap_total":9007199254740992},"disk":{"r":1000000000000,"w":1000000000000,"rops":1000000000,"wops":1000000000,"free":9007199254740992,"total":9007199254740992},"net":{"if":"en0123456789xyz","rx":1000000000000,"tx":1000000000000,"rpk":1000000000,"tpk":1000000000}})";

static const char* kMissing1 =
    R"({"v":1,"ts":1798381668674,"seq":0,"mem":{"pct":40,"level":0,"app":12345678901,"wired":3456789012,"compressed":1234567890,"swap_used":123456789,"swap_total":4294967296},"disk":{"r":1234567,"w":2345678,"rops":120,"wops":340,"free":123456789012,"total":494384795648},"net":{"if":"en0","rx":123456,"tx":234567,"rpk":120,"tpk":230}})";

static const char* kMissing2 =
    R"({"v":1,"ts":1798381668676,"seq":1,"cpu":{"total":17.3,"cores":null},"mem":{"pct":43,"level":0,"app":12346727477,"wired":3457051156,"compressed":1235092178,"swap_used":124505365,"swap_total":4294967296},"disk":{"r":1345678,"w":2567900,"rops":123,"wops":345,"free":123455740436,"total":494384795648},"net":{"if":"en0","rx":133456,"tx":254567,"rpk":122,"tpk":234}})";

static const char* kMissing3 =
    R"({"v":1,"ts":1798381668678,"seq":2,"cpu":{"total":24.3,"cores":[5,12,19,26,33,40,47,54]},"disk":{"r":1456789,"w":2679900,"rops":126,"wops":350,"free":123455000000,"total":494384795648},"net":{"if":"en0","rx":143456,"tx":274567,"rpk":124,"tpk":238}})";

static const char* kMissing4 =
    R"({"v":1,"ts":1798381668679,"seq":3,"cpu":{"total":31.3,"cores":[5,12,19,26,33,40,47,54]},"mem":{"pct":49,"level":0,"app":12347794733,"wired":3457313892,"compressed":1235616994,"swap_used":125553821,"swap_total":4294967296},"net":{"if":"en0","rx":153456,"tx":294567,"rpk":126,"tpk":242}})";

static const char* kMissing5 =
    R"({"v":1,"ts":1798381668680,"seq":4,"cpu":{"total":38.3,"cores":[5,12,19,26,33,40,47,54]},"mem":{"pct":52,"level":0,"app":12348861989,"wired":3457576628,"compressed":1236141810,"swap_used":126602397,"swap_total":4294967296},"disk":{"r":1679011,"w":3012322,"rops":132,"wops":360,"free":123450152676,"total":494384795648}})";

static const char* kMissing6 = R"({"v":1,"ts":1798381668677,"seq":5})";

static const char* kMissing7 =
    R"({"v":1,"ts":1798381668677,"seq":6,"cpu":{"total":52.3,"cores":[83,90,97,3,10,17,24,31]},"mem":{"pct":null,"level":0,"app":12351970357,"wired":3458361876,"compressed":1237713618,"swap_used":129748245,"swap_total":4294967296},"disk":{"r":null,"w":3679010,"rops":138,"wops":370,"free":123450497556,"total":494384795648},"net":{"if":"en0","rx":183456,"tx":354567,"rpk":null,"tpk":254}})";

static void test_protocol_payloads() {
  MetricsSample s;

  // normal
  check_ok("normal: 200", kNormal, s);
  check(s.flags == kAllSeriesMask, "normal: all series flags");
  check(s.ts == 1798381668547LL && s.seq == 0, "normal: ts/seq");
  check(s.cpu_total_x10 == 103, "normal: cpu.total 10.3");
  check(s.core_count == 8 && s.cores[0] == 5 && s.cores[1] == 12 &&
            s.cores[2] == 19 && s.cores[3] == 26 && s.cores[4] == 33 &&
            s.cores[5] == 40 && s.cores[6] == 47 && s.cores[7] == 54,
        "normal: cores");
  check(s.mem_pct == 40 && s.mem_level == 0 &&
            s.mem_app == 12345678901ULL && s.mem_wired == 3456789012ULL &&
            s.mem_compressed == 1234567890ULL &&
            s.mem_swap_used == 123456789ULL &&
            s.mem_swap_total == 4294967296ULL,
        "normal: mem fields");
  check(s.disk_r == 1234567 && s.disk_w == 2345678 && s.disk_rops == 120 &&
            s.disk_wops == 340 && s.disk_free == 123456789012ULL &&
            s.disk_total == 494384795648ULL,
        "normal: disk fields");
  check(strcmp(s.net_if, "en0") == 0 && s.net_rx == 123456 &&
            s.net_tx == 234567 && s.net_rpk == 120 && s.net_tpk == 230,
        "normal: net fields");

  // zeros
  check_ok("zeros: 200", kZeros, s);
  check(s.flags == kAllSeriesMask, "zeros: all series present (not gaps)");
  check(s.cpu_total_x10 == 0 && s.core_count == 8, "zeros: cpu total/cores");
  bool cores_zero = true;
  for (int i = 0; i < 8; i++) {
    if (s.cores[i] != 0) cores_zero = false;
  }
  check(cores_zero, "zeros: all cores measured zero");
  check(s.mem_pct == 0 && s.mem_level == 0 && s.mem_app == 0 &&
            s.mem_swap_total == 0,
        "zeros: mem zeros");
  check(s.disk_total == 0 && s.disk_rops == 0 && s.disk_wops == 0,
        "zeros: disk zeros");
  check(strcmp(s.net_if, "en0") == 0 && s.net_rx == 0 && s.net_rpk == 0,
        "zeros: net zero with interface");

  // max
  check_ok("max: 200", kMax, s);
  check(s.flags == kAllSeriesMask, "max: all series flags");
  check(s.cpu_total_x10 == 1000 && s.core_count == 32, "max: cpu total/cores");
  bool cores_max = true;
  for (int i = 0; i < 32; i++) {
    if (s.cores[i] != 100) cores_max = false;
  }
  check(cores_max, "max: all cores 100");
  check(s.mem_pct == 100 && s.mem_level == 2 && s.mem_app == kBytesMax &&
            s.mem_wired == kBytesMax && s.mem_compressed == kBytesMax &&
            s.mem_swap_used == kBytesMax && s.mem_swap_total == kBytesMax,
        "max: mem caps");
  check(s.disk_r == 1000000000000ULL && s.disk_w == 1000000000000ULL &&
            s.disk_rops == 1000000000u && s.disk_wops == 1000000000u &&
            s.disk_free == kBytesMax && s.disk_total == kBytesMax,
        "max: disk caps");
  check(strcmp(s.net_if, "en0123456789xyz") == 0 &&
            s.net_rx == 1000000000000ULL && s.net_tx == 1000000000000ULL &&
            s.net_rpk == 1000000000u && s.net_tpk == 1000000000u,
        "max: net caps");

  // missing variant 1: cpu absent
  check_ok("missing1: 200", kMissing1, s);
  check((s.flags & kCpuMask) == 0 && s.core_count == 0 &&
            all_cores_unavailable(s) && s.cpu_total_x10 == 0,
        "missing1: cpu group absent is unavailable");
  check((s.flags & (kMemMask | kDiskMask | kNetMask)) ==
            (kMemMask | kDiskMask | kNetMask),
        "missing1: other groups present");

  // missing variant 2: cpu.cores null
  check_ok("missing2: 200", kMissing2, s);
  check((s.flags & cmm::kCpuTotal) && s.cpu_total_x10 == 173 &&
            !(s.flags & cmm::kCpuCores) && s.core_count == 0 &&
            all_cores_unavailable(s),
        "missing2: cores null, total kept");

  // missing variant 3: mem absent
  check_ok("missing3: 200", kMissing3, s);
  check((s.flags & kMemMask) == 0 && s.mem_pct == 0 && s.mem_app == 0 &&
            s.mem_swap_total == 0,
        "missing3: mem group unavailable");
  check((s.flags & (kCpuMask | kDiskMask | kNetMask)) ==
            (kCpuMask | kDiskMask | kNetMask),
        "missing3: cpu/disk/net present");

  // missing variant 4: disk absent
  check_ok("missing4: 200", kMissing4, s);
  check((s.flags & kDiskMask) == 0 && s.disk_r == 0 && s.disk_total == 0,
        "missing4: disk group unavailable");
  check((s.flags & (kCpuMask | kMemMask | kNetMask)) ==
            (kCpuMask | kMemMask | kNetMask),
        "missing4: cpu/mem/net present");

  // missing variant 5: net absent
  check_ok("missing5: 200", kMissing5, s);
  check((s.flags & kNetMask) == 0 && s.net_if[0] == 0 && s.net_rx == 0,
        "missing5: net group unavailable");
  check((s.flags & (kCpuMask | kMemMask | kDiskMask)) ==
            (kCpuMask | kMemMask | kDiskMask),
        "missing5: cpu/mem/disk present");

  // missing variant 6: only v, ts, seq
  check_ok("missing6: 200", kMissing6, s);
  check(s.flags == (cmm::kTs | cmm::kSeq), "missing6: only ts/seq flags");
  check(s.ts == 1798381668677LL && s.seq == 5, "missing6: ts/seq values");
  check(s.core_count == 0 && all_cores_unavailable(s) && s.net_if[0] == 0 &&
            s.cpu_total_x10 == 0 && s.mem_app == 0 && s.disk_r == 0 &&
            s.net_rx == 0,
        "missing6: every metric unavailable");

  // missing variant 7: mixed nulls
  check_ok("missing7: 200", kMissing7, s);
  check(!(s.flags & cmm::kMemPct) && !(s.flags & cmm::kDiskR) &&
            !(s.flags & cmm::kNetRpk),
        "missing7: null fields are gaps");
  check((s.flags & cmm::kMemLevel) && s.mem_level == 0 &&
            (s.flags & cmm::kDiskW) && s.disk_w == 3679010 &&
            (s.flags & cmm::kNetRx) && s.net_rx == 183456 &&
            (s.flags & cmm::kCpuTotal) && s.cpu_total_x10 == 523 &&
            (s.flags & cmm::kCpuCores) && s.core_count == 8 &&
            s.cores[0] == 83 && s.cores[7] == 31,
        "missing7: present fields intact");
  check((s.flags & kMemMask) ==
            (cmm::kMemLevel | cmm::kMemApp | cmm::kMemWired |
             cmm::kMemCompressed | cmm::kMemSwapUsed | cmm::kMemSwapTotal),
        "missing7: mem flag set matches fields");
  check((s.flags & kDiskMask) ==
            (cmm::kDiskW | cmm::kDiskRops | cmm::kDiskWops |
             cmm::kDiskFree | cmm::kDiskTotal),
        "missing7: disk flag set matches fields");
  check((s.flags & kNetMask) ==
            (cmm::kNetIf | cmm::kNetRx | cmm::kNetTx | cmm::kNetTpk),
        "missing7: net flag set matches fields");

  // minimal {"v":1}
  check_ok("minimal: 200", R"({"v":1})", s);
  check(sample_is_reset(s), "minimal: all unavailable");
}

static void test_structural_errors() {
  const char invalid_utf8[] = {(char)0xff, (char)0xfe};
  const char ctrl_str[] = "{\"v\":1,\"net\":{\"if\":\"a\nb\"}}";
  const char overlong[] = "{\"v\":1,\"x\":\"\xc0\xaf\"}";
  const char truncated_utf8[] = "{\"v\":1,\"x\":\"\xe2\x82\"}";
  const char surrogate_utf8[] = "{\"v\":1,\"x\":\"\xed\xa0\x80\"}";

  check_parse_result("malformed JSON", "{not json", 9,
                     ParseResult::MalformedJson);
  check_parse_result("empty body", "", 0, ParseResult::MalformedJson);
  check_parse_result("whitespace-only body", "  \n\t", 4,
                     ParseResult::MalformedJson);
  check_parse_result("invalid UTF-8", invalid_utf8, 2,
                     ParseResult::MalformedJson);
  check_parse_result("overlong UTF-8", overlong, sizeof overlong - 1,
                     ParseResult::MalformedJson);
  check_parse_result("truncated UTF-8", truncated_utf8, sizeof truncated_utf8 - 1,
                     ParseResult::MalformedJson);
  check_parse_result("UTF-8 surrogate sequence", surrogate_utf8,
                     sizeof surrogate_utf8 - 1, ParseResult::MalformedJson);
  check_bad("two JSON values", R"({"v":1}{"v":1})",
            ParseResult::MalformedJson);
  check_bad("trailing garbage", R"({"v":1} x)", ParseResult::MalformedJson);
  check_bad("NaN token", R"({"v":1,"cpu":{"total":NaN}})",
            ParseResult::MalformedJson);
  check_bad("Infinity token", R"({"v":1,"cpu":{"total":Infinity}})",
            ParseResult::MalformedJson);
  check_bad("-Infinity token", R"({"v":1,"cpu":{"total":-Infinity}})",
            ParseResult::MalformedJson);
  check_bad("top-level array", R"([1,2])", ParseResult::NotObject);
  check_bad("top-level empty array", R"([])", ParseResult::NotObject);
  check_bad("top-level string", R"("v")", ParseResult::NotObject);
  check_bad("top-level null", R"(null)", ParseResult::NotObject);
  check_bad("top-level number", R"(1)", ParseResult::NotObject);
  check_bad("top-level true", R"(true)", ParseResult::NotObject);
  check_bad("missing v", R"({"seq":1})", ParseResult::MissingOrBadV);
  check_bad("empty object", R"({})", ParseResult::MissingOrBadV);
  check_bad("v=2", R"({"v":2})", ParseResult::UnsupportedVersion);
  check_bad("v=0", R"({"v":0})", ParseResult::UnsupportedVersion);
  check_bad("v=-1", R"({"v":-1})", ParseResult::UnsupportedVersion);
  check_bad("v=1.0 float", R"({"v":1.0})", ParseResult::MissingOrBadV);
  check_bad("v=1e0 float", R"({"v":1e0})", ParseResult::MissingOrBadV);
  check_bad("v=true bool", R"({"v":true})", ParseResult::MissingOrBadV);
  check_bad("v=false bool", R"({"v":false})", ParseResult::MissingOrBadV);
  check_bad("v=\"1\" string", R"({"v":"1"})", ParseResult::MissingOrBadV);
  check_bad("v=null", R"({"v":null})", ParseResult::MissingOrBadV);
  check_bad("v=01 leading zero", R"({"v":01})", ParseResult::MalformedJson);
  check_bad("v=+1 plus sign", R"({"v":+1})", ParseResult::MalformedJson);
  check_bad("trailing comma object", R"({"v":1,})",
            ParseResult::MalformedJson);
  check_bad("trailing comma array", R"({"v":1,"cpu":{"cores":[1,]}})",
            ParseResult::MalformedJson);
  check_bad("comment", R"({"v":1 /*x*/})", ParseResult::MalformedJson);
  check_parse_result("unescaped control char in string", ctrl_str,
                     sizeof ctrl_str - 1, ParseResult::MalformedJson);
  check_bad("invalid escape", R"({"v":1,"net":{"if":"a\x"}})",
            ParseResult::MalformedJson);
  check_bad("short unicode escape", R"({"v":1,"net":{"if":"\u12"}})",
            ParseResult::MalformedJson);
  check_bad("bad unicode hex", R"({"v":1,"net":{"if":"\u12g4"}})",
            ParseResult::MalformedJson);
  check_bad("bare .5 number", R"({"v":1,"cpu":{"total":.5}})",
            ParseResult::MalformedJson);
  check_bad("1. trailing dot", R"({"v":1,"cpu":{"total":1.}})",
            ParseResult::MalformedJson);
  check_bad("leading zero number", R"({"v":1,"mem":{"pct":01}})",
            ParseResult::MalformedJson);
  check_bad("unterminated object", R"({"v":1",
            ParseResult::MalformedJson);
  check_bad("unterminated string", R"({"v":1,"net":{"if":"en0}})",
            ParseResult::MalformedJson);
  check_bad("missing colon", R"({"v" 1})", ParseResult::MalformedJson);
  check_bad("missing comma", R"({"v":1 "mem":{}})", ParseResult::MalformedJson);
  check_bad("literal trueX", R"({"v":1,"x":trueX})",
            ParseResult::MalformedJson);

  // Valid JSON oddities are accepted.
  {
    MetricsSample s;
    check_ok("leading/trailing whitespace accepted",
             " \r\n\t {\"v\":1} \t\r\n", s);
    check(sample_is_reset(s), "whitespace sample reset");
    check_ok("valid unicode escape in unknown string",
             R"({"v":1,"x":"caf\u00e9"})", s);
    check_ok("lone surrogate escape is valid JSON (unknown string)",
             R"({"v":1,"x":"\ud800"})", s);
    check_ok("unknown fields with valid JSON shapes accepted",
             R"({"v":1,"x":[1,true,null,{"a":"b"}]})", s);
  }

  // Status and error helpers.
  check(cmm::parse_result_status(ParseResult::Ok) == 200, "status Ok=200");
  check(cmm::parse_result_status(ParseResult::BodyTooLarge) == 413,
        "status BodyTooLarge=413");
  check(cmm::parse_result_status(ParseResult::MalformedJson) == 400,
        "status MalformedJson=400");
  check(cmm::parse_result_status(ParseResult::NotObject) == 400,
        "status NotObject=400");
  check(cmm::parse_result_status(ParseResult::MissingOrBadV) == 400,
        "status MissingOrBadV=400");
  check(cmm::parse_result_status(ParseResult::UnsupportedVersion) == 400,
        "status UnsupportedVersion=400");
  check(strcmp(cmm::parse_result_error(ParseResult::Ok), "") == 0,
        "error Ok empty");
  check(strcmp(cmm::parse_result_error(ParseResult::BodyTooLarge),
               "body too large") == 0,
        "error BodyTooLarge");
  check(strcmp(cmm::parse_result_error(ParseResult::MalformedJson),
               "malformed JSON") == 0,
        "error MalformedJson");
  check(strcmp(cmm::parse_result_error(ParseResult::NotObject),
               "top-level value must be a JSON object") == 0,
        "error NotObject");
  check(strcmp(cmm::parse_result_error(ParseResult::MissingOrBadV),
               "missing or non-integer v") == 0,
        "error MissingOrBadV");
  check(strcmp(cmm::parse_result_error(ParseResult::UnsupportedVersion),
               "unsupported v") == 0,
        "error UnsupportedVersion");

  // Non-Ok outputs are fully reset, even when out held a valid sample.
  {
    MetricsSample s;
    check_ok("preload sample for reset check", kNormal, s);
    check(!sample_is_reset(s), "preloaded sample is not reset");
    check(parse_str(R"({"v":2})", s) == ParseResult::UnsupportedVersion,
          "unsupported v returns error");
    check(sample_is_reset(s), "UnsupportedVersion resets out");
    check_ok("preload sample again", kNormal, s);
    check(parse_str(R"({"v":1}{"v":1})", s) == ParseResult::MalformedJson,
          "malformed returns error");
    check(sample_is_reset(s), "MalformedJson resets out");
  }
}

static void test_body_size_limit() {
  char buf[1100];
  const char prefix[] = "{\"v\":1,\"pad\":\"";
  const char suffix[] = "\"}";
  const size_t prefix_len = sizeof prefix - 1;
  const size_t suffix_len = sizeof suffix - 1;

  // 1024 bytes exactly.
  {
    size_t pad = 1024 - prefix_len - suffix_len;
    memcpy(buf, prefix, prefix_len);
    memset(buf + prefix_len, 'x', pad);
    memcpy(buf + prefix_len + pad, suffix, suffix_len);
    MetricsSample s;
    check(parse_bytes(buf, 1024, s) == ParseResult::Ok,
          "body exactly 1024 bytes accepted");
    check(sample_is_reset(s), "1024-byte padded sample has no series");
  }
  // 1025 bytes.
  {
    size_t pad = 1025 - prefix_len - suffix_len;
    memcpy(buf, prefix, prefix_len);
    memset(buf + prefix_len, 'x', pad);
    memcpy(buf + prefix_len + pad, suffix, suffix_len);
    MetricsSample s;
    check(parse_bytes(buf, 1025, s) == ParseResult::BodyTooLarge,
          "body 1025 bytes -> BodyTooLarge");
  }
  // Oversize check happens before UTF-8/JSON checks.
  {
    memset(buf, 0xff, 1025);
    MetricsSample s;
    check(parse_bytes(buf, 1025, s) == ParseResult::BodyTooLarge,
          "oversize invalid bytes -> BodyTooLarge first");
  }
  {
    memset(buf, 0xff, 1024);
    MetricsSample s;
    check(parse_bytes(buf, 1024, s) == ParseResult::MalformedJson,
          "1024 invalid bytes -> MalformedJson");
  }
}

static void test_leniency_clamping() {
  MetricsSample s;
  const char* big =
      R"({"v":1,"cpu":{"total":250.5,"cores":[-5,150,50,"x",true]},"mem":{"pct":150,"level":9,"app":-10,"wired":9007199254741092,"compressed":5,"swap_used":0,"swap_total":0},"disk":{"r":1000000000000000,"w":-1,"rops":1000000000000,"wops":5,"free":9007199254740997,"total":0},"net":{"if":"aaaaaaaaaaaaaaaaaaaa","rx":1000000000000000,"tx":-3,"rpk":1000000000000,"tpk":7}})";
  check_ok("range-overflow payload accepted 200", big, s);
  check(s.flags == 0xFFFFFu, "range-overflow: all 20 series flags set");
  check(s.cpu_total_x10 == 1000, "clamp cpu.total 250.5 -> 100.0");
  check(s.core_count == 5 && s.cores[0] == 0 && s.cores[1] == 100 &&
            s.cores[2] == 50 && s.cores[3] == cmm::kCoreUnavailable &&
            s.cores[4] == cmm::kCoreUnavailable,
        "clamp cores entries, wrong types unavailable");
  check(s.mem_pct == 100 && s.mem_level == 2 && s.mem_app == 0 &&
            s.mem_wired == kBytesMax && s.mem_compressed == 5 &&
            s.mem_swap_used == 0 && s.mem_swap_total == 0,
        "clamp mem fields");
  check(s.disk_r == 1000000000000ULL && s.disk_w == 0 &&
            s.disk_rops == 1000000000u && s.disk_wops == 5 &&
            s.disk_free == kBytesMax && s.disk_total == 0,
        "clamp disk fields");
  check(strcmp(s.net_if, "aaaaaaaaaaaaaaa") == 0 &&
            s.net_rx == 1000000000000ULL && s.net_tx == 0 &&
            s.net_rpk == 1000000000u && s.net_tpk == 7,
        "clamp/truncate net fields");

  check_ok("negative mem.level clamped to 0",
           R"({"v":1,"mem":{"level":-2}})", s);
  check(s.flags == cmm::kMemLevel && s.mem_level == 0,
        "negative mem.level -> 0 with flag set");

  const char* wrong =
      R"({"v":1,"cpu":{"total":"50","cores":"notalist"},"mem":{"pct":"55","app":true,"level":null,"swap_total":1.5},"disk":{"r":1.5,"w":false},"net":{"if":123,"rx":null,"tx":5}})";
  check_ok("wrong-typed fields: sample still accepted", wrong, s);
  check(s.flags == cmm::kNetTx && s.net_tx == 5,
        "wrong-typed fields unavailable except good tx");
  check(s.core_count == 0 && all_cores_unavailable(s) && s.net_if[0] == 0 &&
            s.cpu_total_x10 == 0 && s.mem_pct == 0 && s.mem_level == 0 &&
            s.disk_r == 0 && s.disk_w == 0,
        "wrong-typed fields leave reset values");

  check_ok("non-object groups accepted and stored unavailable",
           R"({"v":1,"mem":5,"cpu":[],"disk":"x","net":0})", s);
  check(sample_is_reset(s), "non-object groups -> all unavailable");

  check_ok("cpu.total integer 50 -> 50.0",
           R"({"v":1,"cpu":{"total":50}})", s);
  check(s.flags == cmm::kCpuTotal && s.cpu_total_x10 == 500,
        "cpu.total 50 x10=500");
  check_ok("cpu.total 12.34 -> 12.3",
           R"({"v":1,"cpu":{"total":12.34}})", s);
  check(s.flags == cmm::kCpuTotal && s.cpu_total_x10 == 123,
        "cpu.total 12.34 x10=123");

  check_ok("unknown fields ignored",
           R"({"v":1,"foo":{"bar":1},"cpu":{"total":10.0,"bogus":5},"mem":{"pct":50,"extra":"x"},"gpu":{"pct":99}})",
           s);
  check(s.flags == (cmm::kCpuTotal | cmm::kMemPct) &&
            s.cpu_total_x10 == 100 && s.mem_pct == 50 &&
            s.core_count == 0 && s.mem_level == 0,
        "unknown fields not stored");

  // 40 cores, first 32 kept.
  {
    char body[512];
    size_t n = 0;
    const char* pre = "{\"v\":1,\"cpu\":{\"total\":1.0,\"cores\":[";
    memcpy(body + n, pre, strlen(pre));
    n += strlen(pre);
    for (int i = 1; i <= 40; i++) {
      int w = snprintf(body + n, sizeof body - n, i == 1 ? "%d" : ",%d", i);
      n += (size_t)w;
    }
    const char* post = "]}}";
    memcpy(body + n, post, strlen(post));
    n += strlen(post);
    MetricsSample c40;
    check(parse_bytes(body, n, c40) == ParseResult::Ok,
          "40 cores payload accepted");
    check(c40.core_count == 32, "cores beyond 32 ignored (count)");
    bool ok = true;
    for (int i = 0; i < 32; i++) {
      if (c40.cores[i] != (uint8_t)(i + 1)) ok = false;
    }
    check(ok, "cores beyond 32 ignored (values)");
    check(c40.flags == (cmm::kCpuTotal | cmm::kCpuCores),
          "40 cores flags");
  }

  // Empty / wrong-typed / wrong-entry cores.
  check_ok("empty cores array unavailable", R"({"v":1,"cpu":{"cores":[]}})",
           s);
  check(s.flags == 0 && s.core_count == 0 && all_cores_unavailable(s),
        "empty cores array -> gap");
  check_ok("null cores unavailable", R"({"v":1,"cpu":{"cores":null}})", s);
  check(s.flags == 0 && s.core_count == 0, "null cores -> gap");
  check_ok("string cores unavailable", R"({"v":1,"cpu":{"cores":"x"}})", s);
  check(s.flags == 0 && s.core_count == 0, "string cores -> gap");
  check_ok("object cores unavailable", R"({"v":1,"cpu":{"cores":{}}})", s);
  check(s.flags == 0 && s.core_count == 0, "object cores -> gap");
  check_ok("wrong-typed core entries unavailable",
           R"({"v":1,"cpu":{"cores":[true,1.5,null,[],{}]}})", s);
  check((s.flags & cmm::kCpuCores) && s.core_count == 5 &&
            all_cores_unavailable(s),
        "wrong-typed core entries each unavailable");

  // Empty group object still yields 200 with all unavailable.
  check_ok("empty cpu group accepted", R"({"v":1,"cpu":{}})", s);
  check(sample_is_reset(s), "empty cpu group -> all unavailable");
  check_ok("empty mem group accepted", R"({"v":1,"mem":{}})", s);
  check(sample_is_reset(s), "empty mem group -> all unavailable");
  check_ok("all-null group accepted",
           R"({"v":1,"net":{"if":null,"rx":null,"tx":null,"rpk":null,"tpk":null}})",
           s);
  check(sample_is_reset(s), "all-null net group -> all unavailable");
}

static void check_net_if_case(const char* name, const char* body,
                              bool want_present, const char* want_if) {
  MetricsSample s;
  ParseResult r = parse_str(body, s);
  bool ok = (r == ParseResult::Ok);
  if (ok) {
    bool present = (s.flags & cmm::kNetIf) != 0;
    if (present != want_present) ok = false;
    if (want_present) {
      if (strcmp(s.net_if, want_if) != 0) ok = false;
    } else if (s.net_if[0] != 0) {
      ok = false;
    }
  }
  check(ok, name);
}

static void test_net_if() {
  check_net_if_case("net.if empty unavailable", R"({"v":1,"net":{"if":""}})",
                    false, "");
  check_net_if_case("net.if unicode escape non-ASCII unavailable",
                    R"({"v":1,"net":{"if":"e\u00f10"}})", false, "");
  check_net_if_case("net.if non-ASCII at 16th char unavailable",
                    R"({"v":1,"net":{"if":"aaaaaaaaaaaaaaa\u00f1"}})", false,
                    "");
  check_net_if_case("net.if 20 chars truncated to 15",
                    R"({"v":1,"net":{"if":"bbbbbbbbbbbbbbbbbbbb"}})", true,
                    "bbbbbbbbbbbbbbb");
  check_net_if_case("net.if short kept", R"({"v":1,"net":{"if":"en1"}})",
                    true, "en1");
  check_net_if_case("net.if 15 chars kept",
                    R"({"v":1,"net":{"if":"ccccccccccccccc"}})", true,
                    "ccccccccccccccc");
  check_net_if_case("net.if null unavailable", R"({"v":1,"net":{"if":null}})",
                    false, "");
  check_net_if_case("net.if wrong type unavailable",
                    R"({"v":1,"net":{"if":123}})", false, "");
  check_net_if_case("net.if escaped ASCII decodes",
                    R"({"v":1,"net":{"if":"\u0065n0"}})", true, "en0");
  check_net_if_case("net.if escaped non-ASCII unavailable",
                    R"({"v":1,"net":{"if":"en\u00f1"}})", false, "");
  check_net_if_case("net.if lone surrogate escape unavailable",
                    R"({"v":1,"net":{"if":"en\ud800"}})", false, "");
  check_net_if_case("net.if escaped slash decodes",
                    R"({"v":1,"net":{"if":"a\/b"}})", true, "a/b");
  check_net_if_case("net.if escaped NUL terminates C string",
                    R"({"v":1,"net":{"if":"a\u0000b"}})", true, "a");
  check_net_if_case("net.if only escaped NUL sets flag with empty C string",
                    R"({"v":1,"net":{"if":"\u0000"}})", true, "");

  // Raw valid UTF-8 non-ASCII bytes in net.if.
  {
    char buf[128];
    const char* pre = "{\"v\":1,\"net\":{\"if\":\"";
    const char* post = "\"}}";
    size_t n = strlen(pre);
    memcpy(buf, pre, n);
    buf[n++] = (char)0xc3;
    buf[n++] = (char)0xb1;
    memcpy(buf + n, post, strlen(post));
    n += strlen(post);
    MetricsSample s;
    check(parse_bytes(buf, n, s) == ParseResult::Ok && !(s.flags & cmm::kNetIf) &&
              s.net_if[0] == 0,
          "net.if raw UTF-8 non-ASCII unavailable");
  }
  // Raw valid UTF-8 non-ASCII at the 16th character.
  {
    char buf[128];
    const char* pre = "{\"v\":1,\"net\":{\"if\":\"aaaaaaaaaaaaaaa";
    const char* post = "\"}}";
    size_t n = strlen(pre);
    memcpy(buf, pre, n);
    buf[n++] = (char)0xc3;
    buf[n++] = (char)0xb1;
    memcpy(buf + n, post, strlen(post));
    n += strlen(post);
    MetricsSample s;
    check(parse_bytes(buf, n, s) == ParseResult::Ok && !(s.flags & cmm::kNetIf) &&
              s.net_if[0] == 0,
          "net.if raw UTF-8 non-ASCII at 16th char unavailable");
  }
}

static void test_ts_seq_and_duplicates() {
  MetricsSample s;
  check_ok("string ts and bool seq ignored",
           R"({"v":1,"ts":"now","seq":true})", s);
  check(s.flags == 0 && s.ts == 0 && s.seq == 0,
        "wrong-typed ts/seq unavailable");
  check_ok("integer ts and seq kept",
           R"({"v":1,"ts":1234567890123,"seq":0})", s);
  check(s.flags == (cmm::kTs | cmm::kSeq) && s.ts == 1234567890123LL &&
            s.seq == 0,
        "int ts/seq values");
  check_ok("negative seq clamped to 0", R"({"v":1,"seq":-5})", s);
  check(s.flags == cmm::kSeq && s.seq == 0, "negative seq -> 0 with flag");
  check_ok("float seq ignored", R"({"v":1,"seq":1.5})", s);
  check(!(s.flags & cmm::kSeq) && s.seq == 0, "float seq unavailable");
  check_ok("negative ts ignored", R"({"v":1,"ts":-1})", s);
  check(!(s.flags & cmm::kTs) && s.ts == 0, "negative ts unavailable");
  check_ok("float ts ignored", R"({"v":1,"ts":1.0})", s);
  check(!(s.flags & cmm::kTs), "float ts unavailable");
  check_ok("null ts ignored", R"({"v":1,"ts":null})", s);
  check(!(s.flags & cmm::kTs), "null ts unavailable");
  check_ok("bool seq ignored", R"({"v":1,"seq":true})", s);
  check(!(s.flags & cmm::kSeq), "bool seq unavailable");
  check_ok("string seq ignored", R"({"v":1,"seq":"5"})", s);
  check(!(s.flags & cmm::kSeq), "string seq unavailable");
  check_ok("zero ts and seq are present",
           R"({"v":1,"ts":0,"seq":0})", s);
  check(s.flags == (cmm::kTs | cmm::kSeq) && s.ts == 0 && s.seq == 0,
        "zero ts/seq kept as measured flags");

  check_ok("huge positive ts saturates",
           R"({"v":1,"ts":999999999999999999999999999999})", s);
  check((s.flags & cmm::kTs) && s.ts == INT64_MAX, "huge ts -> INT64_MAX");
  check_ok("huge positive seq saturates",
           R"({"v":1,"seq":999999999999999999999999999999})", s);
  check((s.flags & cmm::kSeq) && s.seq == INT64_MAX, "huge seq -> INT64_MAX");
  check_ok("huge negative ts unavailable",
           R"({"v":1,"ts":-999999999999999999999999999999})", s);
  check(!(s.flags & cmm::kTs), "huge negative ts unavailable");
  check_ok("huge negative seq clamps 0",
           R"({"v":1,"seq":-999999999999999999999999999999})", s);
  check((s.flags & cmm::kSeq) && s.seq == 0, "huge negative seq -> 0");
  check_ok("int64 min ts unavailable",
           R"({"v":1,"ts":-9223372036854775808})", s);
  check(!(s.flags & cmm::kTs), "INT64_MIN ts unavailable");
  check_ok("int64 max ts kept",
           R"({"v":1,"ts":9223372036854775807})", s);
  check((s.flags & cmm::kTs) && s.ts == INT64_MAX, "INT64_MAX ts kept");
  check_ok("huge mem.app saturates to 2^53",
           R"({"v":1,"mem":{"app":999999999999999999999999999999}})", s);
  check((s.flags & cmm::kMemApp) && s.mem_app == kBytesMax,
        "huge mem.app -> 2^53");
  check_ok("huge negative mem.app clamps 0",
           R"({"v":1,"mem":{"app":-999999999999999999999999999999}})", s);
  check((s.flags & cmm::kMemApp) && s.mem_app == 0,
        "huge negative mem.app -> 0");

  // Duplicate keys: last occurrence wins.
  check_bad("duplicate v last wins (2)", R"({"v":1,"v":2})",
            ParseResult::UnsupportedVersion);
  check_ok("duplicate v last wins (1)", R"({"v":2,"v":1})", s);
  check(sample_is_reset(s), "duplicate v last wins flags");
  check_bad("duplicate v last is float", R"({"v":1,"v":1.0})",
            ParseResult::MissingOrBadV);
  check_ok("duplicate v last is int 1", R"({"v":"x","v":1})", s);
  check_bad("duplicate v last is string", R"({"v":1,"v":"x"})",
            ParseResult::MissingOrBadV);

  check_ok("duplicate ts last null clears", R"({"v":1,"ts":5,"ts":null})", s);
  check(!(s.flags & cmm::kTs), "duplicate ts last null -> unavailable");
  check_ok("duplicate ts null then int sets", R"({"v":1,"ts":null,"ts":5})", s);
  check((s.flags & cmm::kTs) && s.ts == 5, "duplicate ts last int -> 5");
  check_ok("duplicate seq negative last clamps",
           R"({"v":1,"seq":5,"seq":-2})", s);
  check((s.flags & cmm::kSeq) && s.seq == 0, "duplicate seq last negative -> 0");
  check_ok("duplicate seq negative then int",
           R"({"v":1,"seq":-2,"seq":7})", s);
  check((s.flags & cmm::kSeq) && s.seq == 7, "duplicate seq last int -> 7");

  check_ok("duplicate cpu group last wins",
           R"({"v":1,"cpu":{"total":10.0},"cpu":{"total":20.0}})", s);
  check(s.cpu_total_x10 == 200 && s.flags == cmm::kCpuTotal,
        "duplicate cpu group total last wins");
  check_ok("duplicate cpu group replaces whole object",
           R"({"v":1,"cpu":{"total":10.0,"cores":[1,2]},"cpu":{"total":20.0}})",
           s);
  check(s.cpu_total_x10 == 200 && !(s.flags & cmm::kCpuCores) &&
            s.core_count == 0 && all_cores_unavailable(s),
        "duplicate cpu group clears earlier fields");
  check_ok("duplicate cpu group new cores",
           R"({"v":1,"cpu":{"total":10.0,"cores":[1,2]},"cpu":{"cores":[3,4,5]}})",
           s);
  check(!(s.flags & cmm::kCpuTotal) && (s.flags & cmm::kCpuCores) &&
            s.core_count == 3 && s.cores[0] == 3 && s.cores[1] == 4 &&
            s.cores[2] == 5,
        "duplicate cpu group clears total and old cores");
  check_ok("duplicate mem group object",
           R"({"v":1,"mem":{"pct":50},"mem":{"level":1}})", s);
  check(s.flags == cmm::kMemLevel && s.mem_level == 1 && s.mem_pct == 0,
        "duplicate mem group last object wins");
  check_ok("duplicate mem group null last",
           R"({"v":1,"mem":{"pct":50},"mem":null})", s);
  check(s.flags == 0, "duplicate mem null clears whole group");
  check_ok("duplicate mem group null then object",
           R"({"v":1,"mem":null,"mem":{"pct":50}})", s);
  check(s.flags == cmm::kMemPct && s.mem_pct == 50,
        "duplicate mem later object wins");
  check_ok("duplicate mem field last wins",
           R"({"v":1,"mem":{"pct":50,"pct":60}})", s);
  check(s.mem_pct == 60 && s.flags == cmm::kMemPct,
        "duplicate field last wins");
  check_ok("duplicate field last invalid clears",
           R"({"v":1,"mem":{"pct":50,"pct":"x"}})", s);
  check(s.flags == 0 && s.mem_pct == 0,
        "duplicate field last wrong type -> unavailable");
  check_ok("duplicate net group non-object last",
           R"({"v":1,"net":{"if":"en0"},"net":5})", s);
  check(!(s.flags & cmm::kNetIf) && s.net_if[0] == 0,
        "duplicate net non-object clears group");
  check_ok("duplicate disk group last object",
           R"({"v":1,"disk":{"r":1},"disk":{"w":2}})", s);
  check(!(s.flags & cmm::kDiskR) && (s.flags & cmm::kDiskW) &&
            s.disk_w == 2 && s.flags == cmm::kDiskW,
        "duplicate disk group last object wins");
}

static void test_cpu_total_rounding() {
  struct Case {
    const char* num;
    bool present;
    int want_x10;
  };
  const Case cases[] = {
      {"0.35", true, 3},    {"12.35", true, 123}, {"12.25", true, 122},
      {"2.675", true, 27},  {"0.25", true, 2},    {"0.75", true, 8},
      {"10.05", true, 101}, {"50", true, 500},    {"250.5", true, 1000},
      {"12.34", true, 123}, {"100", true, 1000},  {"0.0", true, 0},
      {"-5", true, 0},      {"1e999", false, 0},  {"-1e999", false, 0},
      {"1e-999", true, 0},  {"true", false, 0},   {"\"50\"", false, 0},
      {"null", false, 0},   {"[]", false, 0},     {"{}", false, 0},
      {"50.0", true, 500},  {"999999999999999999999999999999", true, 1000},
      {"-999999999999999999999999999999", true, 0},
  };
  for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
    char body[256];
    snprintf(body, sizeof body, "{\"v\":1,\"cpu\":{\"total\":%s}}",
             cases[i].num);
    MetricsSample s;
    ParseResult r = parse_str(body, s);
    if (r != ParseResult::Ok) {
      char msg[160];
      snprintf(msg, sizeof msg, "cpu.total case %s accepted", cases[i].num);
      check(false, msg);
      continue;
    }
    bool present = (s.flags & cmm::kCpuTotal) != 0;
    bool ok = (present == cases[i].present);
    if (ok && present) ok = (s.cpu_total_x10 == (uint16_t)cases[i].want_x10);
    if (!ok) {
      char msg[160];
      snprintf(msg, sizeof msg, "cpu.total %s -> x10 %d", cases[i].num,
               cases[i].want_x10);
      check(false, msg);
    } else {
      check(true, "cpu.total case");
    }
  }
}

static void test_depth_limit() {
  char buf[512];
  const char* pre = "{\"v\":1,\"x\":";
  for (int n = 0; n <= 100; n += (n < 30 ? 1 : 70)) {
    size_t pos = 0;
    memcpy(buf + pos, pre, strlen(pre));
    pos += strlen(pre);
    for (int i = 0; i < n; i++) buf[pos++] = '[';
    buf[pos++] = '0';
    for (int i = 0; i < n; i++) buf[pos++] = ']';
    buf[pos++] = '}';
    MetricsSample s;
    ParseResult r = parse_bytes(buf, pos, s);
    if (n == 23) {
      check(r == ParseResult::Ok, "depth 24 accepted (top + 23 arrays)");
    } else if (n == 24) {
      check(r == ParseResult::MalformedJson,
            "depth 25 rejected (top + 24 arrays)");
    } else if (n == 100) {
      check(r == ParseResult::MalformedJson, "very deep nesting rejected");
    }
  }
}

static void test_store_offline() {
  MetricsSample smin;
  check_ok("minimal sample for store", R"({"v":1})", smin);
  MetricsSample snorm;
  check_ok("normal sample for store", kNormal, snorm);

  MetricsStore st;
  check(!st.history_ok(), "fresh store: history_ok false");
  check(st.history_bytes() == 0, "fresh store: history_bytes 0");
  check(!st.received(), "fresh store: received false");
  check(!st.online(0), "fresh store: offline from boot");
  check(st.last_status() == 0, "fresh store: last_status 0");
  check(st.accepted() == 0 && st.rejected_400() == 0 &&
            st.rejected_413() == 0,
        "fresh store: counters zero");
  check(sample_is_reset(st.latest()), "fresh store: latest reset");
  check(st.filled_slots() == 0, "fresh store: filled_slots 0");

  check(st.begin(), "store begin true");
  check(st.begin(), "store begin idempotent true");
  check(st.history_ok(), "store history_ok after begin");
  check(st.history_bytes() > 0, "store history_bytes > 0");
  size_t bytes = st.history_bytes();
  check(st.filled_slots() == 0, "store after begin: filled_slots 0");

  st.accept(10000, smin);
  check(st.received(), "accept: received true");
  check(st.accepted() == 1 && st.last_status() == 200,
        "accept: counters/status");
  check(st.online(10000), "accept: online immediately");
  check(st.online(10000 + 2999), "offline boundary: +2999 online");
  check(!st.online(10000 + 3000), "offline boundary: +3000 offline");
  check(st.last_seen_age_ms(10000) == 0, "age at accept 0");
  check(st.last_seen_age_ms(10000 + 2999) == 2999, "age at +2999");
  check(st.last_seen_age_ms(10000 + 3000) == 3000, "age at +3000");
  check(sample_is_reset(st.latest()), "accepted minimal latest stored");
  check(st.filled_slots() == 1, "accept writes one history slot");
  check(st.history_bytes() == bytes, "history_bytes stable");
  const MetricsSample* sl = st.slot_at_offset(10000, 0);
  check(sl != 0 && sample_is_reset(*sl),
        "slot at offset 0 holds accepted sample");
  check(st.slot_at_offset(10000, 1) == 0, "unwritten previous slot is gap");
  check(st.slot_for_second(10) != 0, "slot_for_second(10) present");
  check(st.slot_for_second(9) == 0, "slot_for_second(9) gap");

  // uint32 millis wrap.
  MetricsStore sw;
  check(sw.begin(), "wrap store begin");
  uint32_t t0 = 0xFFFFFF00u;
  sw.accept(t0, smin);
  check(sw.online(t0), "wrap: online at accept");
  check(sw.online((uint32_t)(t0 + 2999u)), "wrap: +2999 online");
  check(!sw.online((uint32_t)(t0 + 3000u)), "wrap: +3000 offline");
  check(sw.last_seen_age_ms((uint32_t)(t0 + 100u)) == 100,
        "wrap: age wraps safely");
  sw.accept(0x100u, smin);
  check(sw.last_seen_age_ms(0x00000200u) == 0x100u,
        "wrap: age across 32-bit wrap");
  check(sw.online(0x00000500u), "wrap: online across wrap");

  // Rejected POSTs never refresh last_seen or latest.
  MetricsStore sr;
  check(sr.begin(), "reject store begin");
  sr.accept(20000, snorm);
  check(sr.accepted() == 1 && sr.last_status() == 200, "reject setup accepted");
  sr.note_reject(ParseResult::MalformedJson);
  check(sr.rejected_400() == 1 && sr.rejected_413() == 0 &&
            sr.last_status() == 400,
        "note_reject malformed -> 400 counter");
  check(sr.online(20000 + 2999), "reject: +2999 still online");
  check(!sr.online(20000 + 3000), "reject: +3000 offline");
  check(sr.last_seen_age_ms(20000 + 2999) == 2999,
        "reject: last_seen not refreshed");
  check(sr.latest().flags == snorm.flags && sr.latest().ts == snorm.ts,
        "reject: latest unchanged");
  check(sr.received() && sr.accepted() == 1, "reject: received/accepted kept");
  sr.note_reject(ParseResult::BodyTooLarge);
  check(sr.rejected_413() == 1 && sr.rejected_400() == 1 &&
            sr.last_status() == 413,
        "note_reject BodyTooLarge -> 413 counter");
  check(sr.last_seen_age_ms(20000 + 3500) == 3500,
        "413 does not refresh last_seen");
  sr.note_reject(ParseResult::UnsupportedVersion);
  check(sr.rejected_400() == 2 && sr.last_status() == 400,
        "note_reject UnsupportedVersion -> 400");
  sr.note_reject(ParseResult::Ok);
  check(sr.rejected_400() == 2 && sr.rejected_413() == 1 &&
            sr.last_status() == 400,
        "note_reject Ok is ignored");
  sr.accept(23000, smin);
  check(sr.accepted() == 2 && sr.last_status() == 200,
        "accept after rejects updates status");
  check(sr.online(23000 + 2999) && !sr.online(23000 + 3000),
        "accept after rejects refreshes last_seen");
  check(sample_is_reset(sr.latest()), "accept after rejects stores latest");

  // A 200 with all metrics missing still refreshes last-seen.
  MetricsStore sm;
  check(sm.begin(), "missing-metrics store begin");
  sm.accept(30000, smin);
  check(sm.received() && sm.last_status() == 200, "missing metrics accepted");
  check(sm.online(30000 + 2999), "missing metrics online at +2999");
  check(!sm.online(30000 + 3000), "missing metrics offline at +3000");
  check(sm.filled_slots() == 1, "missing metrics writes history slot");
  const MetricsSample* mslot = sm.slot_at_offset(30000, 0);
  check(mslot != 0 && sample_is_reset(*mslot),
        "missing metrics slot stored as all-gap sample");
}

static void test_store_history() {
  MetricsSample szero;
  check_ok("zeros sample for history", kZeros, szero);
  MetricsSample snull;
  check_ok("nulls sample for history",
           R"({"v":1,"cpu":{"total":10.0},"mem":{"pct":null,"level":1,"app":5},"disk":{"r":null,"w":7},"net":{"if":"en0","rpk":null,"rx":9}})",
           snull);
  MetricsSample sabs;
  check_ok("absent groups sample for history", R"({"v":1,"mem":{"pct":55}})",
           sabs);
  MetricsSample s7;
  check_ok("pct 7 sample", R"({"v":1,"mem":{"pct":7}})", s7);
  MetricsSample s9;
  check_ok("pct 9 sample", R"({"v":1,"mem":{"pct":9}})", s9);
  MetricsSample s10;
  check_ok("pct 10 sample", R"({"v":1,"mem":{"pct":10}})", s10);
  MetricsSample s20;
  check_ok("pct 20 sample", R"({"v":1,"mem":{"pct":20}})", s20);

  // Empty history is all gaps.
  MetricsStore h;
  check(h.begin(), "history begin");
  check(h.filled_slots() == 0, "empty history: filled 0");
  check(h.slot_at_offset(1000000, 0) == 0, "empty history: offset 0 gap");
  check(h.slot_at_offset(1000000, 5) == 0, "empty history: earlier gap");
  check(h.slot_for_second(1000) == 0, "empty history: slot_for_second gap");

  // Zeros are distinct from gaps.
  h.accept(1000000, szero);  // sec 1000
  check(h.filled_slots() == 1, "zeros sample fills one slot");
  const MetricsSample* z = h.slot_at_offset(1000000, 0);
  check(z != 0, "zeros sample at offset 0 present");
  if (z) {
    check((z->flags & cmm::kMemPct) && z->mem_pct == 0,
          "zeros: mem.pct measured zero");
    check((z->flags & cmm::kDiskTotal) && z->disk_total == 0,
          "zeros: disk.total measured zero");
    check((z->flags & cmm::kMemSwapTotal) && z->mem_swap_total == 0,
          "zeros: mem.swap_total measured zero");
    check((z->flags & cmm::kNetIf) && strcmp(z->net_if, "en0") == 0,
          "zeros: net.if measured");
    check((z->flags & cmm::kCpuTotal) && z->cpu_total_x10 == 0,
          "zeros: cpu.total measured zero");
    check((z->flags & cmm::kCpuCores) && z->core_count == 8 &&
              z->cores[0] == 0,
          "zeros: cores measured zero");
  }
  check(h.slot_at_offset(1000000, 1) == 0, "previous unwritten slot is gap");
  check(h.slot_at_offset(1001000, 0) == 0, "unwritten next slot is gap");
  const MetricsSample* zprev = h.slot_at_offset(1001000, 1);
  check(zprev != 0 && (zprev->flags & cmm::kMemPct) && zprev->mem_pct == 0,
        "slot at offset 1 when now is next second is sample");
  check(h.slot_for_second(1000) != 0, "slot_for_second(1000) present");
  check(h.slot_for_second(999) == 0, "slot_for_second(999) gap");
  check(h.slot_for_second(1001) == 0, "slot_for_second(1001) gap");

  // Nulls gap only their series.
  MetricsStore h2;
  check(h2.begin(), "history2 begin");
  h2.accept(2000000, snull);  // sec 2000
  const MetricsSample* n = h2.slot_at_offset(2000000, 0);
  check(n != 0, "nulls sample stored");
  if (n) {
    check(!(n->flags & cmm::kMemPct) && n->mem_pct == 0,
          "null mem.pct is gap");
    check((n->flags & cmm::kMemLevel) && n->mem_level == 1 &&
              (n->flags & cmm::kMemApp) && n->mem_app == 5,
          "null mem.pct leaves mem.level/app intact");
    check(!(n->flags & cmm::kDiskR) && (n->flags & cmm::kDiskW) &&
              n->disk_w == 7,
          "null disk.r gaps only disk.r");
    check((n->flags & cmm::kNetIf) && strcmp(n->net_if, "en0") == 0 &&
              !(n->flags & cmm::kNetRpk) &&
              (n->flags & cmm::kNetRx) && n->net_rx == 9,
          "null net.rpk gaps only net.rpk");
    check((n->flags & cmm::kCpuTotal) && n->cpu_total_x10 == 100 &&
              !(n->flags & cmm::kCpuCores) && n->core_count == 0,
          "nulls sample cpu total set, cores gap");
  }

  // Absent groups yield gaps for their series only.
  MetricsStore h3;
  check(h3.begin(), "history3 begin");
  h3.accept(3000000, sabs);  // sec 3000
  const MetricsSample* a = h3.slot_at_offset(3000000, 0);
  check(a != 0 && a->flags == cmm::kMemPct && a->mem_pct == 55,
        "absent groups: only mem.pct stored");

  // 300-slot ring wrap.
  MetricsStore w;
  check(w.begin(), "wrap ring begin");
  w.accept(0, s7);  // sec 0 -> slot 0
  check(w.filled_slots() == 1, "ring: one slot filled");
  const MetricsSample* oldest = w.slot_at_offset(299000, 299);
  check(oldest != 0 && (oldest->flags & cmm::kMemPct) && oldest->mem_pct == 7,
        "slot at t=0 visible at t=299 s (oldest slot)");
  check(w.slot_at_offset(299999, 299) != 0,
        "slot at t=0 visible just before 300 s");
  check(w.slot_at_offset(300000, 299) == 0,
        "slot at t=0 expired from full window at t=300 s");
  check(w.slot_at_offset(300000, 300) == 0, "offset 300 out of range");
  check(w.slot_for_second(0) != 0, "slot_for_second(0) still present pre-wrap");
  check(w.slot_at_offset(1000, 1) != 0 &&
            (w.slot_at_offset(1000, 1)->flags & cmm::kMemPct) &&
            w.slot_at_offset(1000, 1)->mem_pct == 7,
        "offset is relative to now_ms/1000 (pre-wrap)");
  check(w.slot_at_offset(500, 1) == 0,
        "offset greater than current second is gap");
  w.accept(300000, s9);  // sec 300 -> slot 0 overwrite
  check(w.slot_for_second(300) != 0 &&
            (w.slot_for_second(300)->flags & cmm::kMemPct) &&
            w.slot_for_second(300)->mem_pct == 9,
        "ring wraps at 300 slots (t=300 s lands slot 0)");
  check(w.slot_for_second(0) == 0,
        "overwritten slot second mismatch reads as gap");
  const MetricsSample* cur = w.slot_at_offset(300000, 0);
  check(cur != 0 && (cur->flags & cmm::kMemPct) && cur->mem_pct == 9,
        "ring wrap offset 0 returns new sample");
  check(w.filled_slots() == 1, "ring overwrite keeps filled_slots 1");
  check(w.slot_at_offset(301000, 1) != 0 &&
            (w.slot_at_offset(301000, 1)->flags & cmm::kMemPct) &&
            w.slot_at_offset(301000, 1)->mem_pct == 9,
        "offset is relative to now_ms/1000 (post-wrap)");

  // Latest in the same slot wins.
  MetricsStore l;
  check(l.begin(), "latest-in-slot begin");
  l.accept(1500000, s10);  // sec 1500
  l.accept(1500900, s20);  // same sec 1500
  check(l.filled_slots() == 1, "same slot keeps filled count 1");
  const MetricsSample* ls = l.slot_at_offset(1500900, 0);
  check(ls != 0 && (ls->flags & cmm::kMemPct) && ls->mem_pct == 20,
        "latest sample in same slot wins");
  check((l.latest().flags & cmm::kMemPct) && l.latest().mem_pct == 20,
        "latest() is latest-in-slot sample");
  check(l.slot_at_offset(1500900, 1) == 0,
        "only one sample per second slot (previous second gap)");
  check(l.slot_for_second(1500) != 0 &&
            l.slot_for_second(1500)->mem_pct == 20,
        "slot_for_second returns latest-in-slot");

  // Filled slots accounting over 301 distinct seconds.
  MetricsStore f;
  check(f.begin(), "fill count begin");
  for (uint32_t t = 0; t < 300; t++) {
    f.accept(t * 1000u, s7);
  }
  check(f.filled_slots() == 300, "filled_slots reaches 300");
  f.accept(300000u, s9);
  check(f.filled_slots() == 300, "filled_slots stays 300 after wrap");
  check(f.slot_for_second(0) == 0 && f.slot_for_second(300) != 0,
        "wrap at 300 distinct seconds overwrites oldest");

  // Store without begin: no history, state still tracks latest/online.
  {
    MetricsStore nb;
    check(!nb.history_ok() && nb.history_bytes() == 0,
          "no-begin store history unavailable");
    nb.accept(1000, s7);
    check(nb.received() && nb.accepted() == 1 && nb.last_status() == 200 &&
              nb.online(1000) && !nb.online(4000),
          "no-begin accept tracks online state");
    check(nb.filled_slots() == 0 && nb.slot_for_second(1) == 0 &&
              nb.slot_at_offset(1000, 0) == 0,
          "no-begin accept does not write history");
    check(nb.begin(), "late begin succeeds");
    check(nb.filled_slots() == 0, "late begin starts empty ring");
    nb.accept(2000, s9);
    check(nb.filled_slots() == 1 && nb.slot_for_second(2) != 0,
          "late begin accept writes ring");
    nb.end();
    check(!nb.history_ok() && nb.history_bytes() == 0, "end frees history");
    check(!nb.received() && !nb.online(2000) && nb.accepted() == 0 &&
              nb.rejected_400() == 0 && nb.rejected_413() == 0 &&
              nb.last_status() == 0 && nb.filled_slots() == 0,
          "end resets all state");
    check(sample_is_reset(nb.latest()), "end resets latest");
    check(nb.slot_for_second(2) == 0 && nb.slot_at_offset(2000, 0) == 0,
          "end clears slot lookups");
    nb.end();
    check(!nb.history_ok(), "end is safe twice");
    check(nb.begin(), "begin after end works");
    nb.accept(3000, s10);
    check(nb.filled_slots() == 1 &&
              nb.slot_for_second(3) != 0,
          "history works after end/begin");
  }
}

static uint32_t lcg_next(uint32_t& state) {
  state = state * 1664525u + 1013904223u;
  return state;
}

static bool is_known_result(ParseResult r) {
  return r == ParseResult::Ok || r == ParseResult::BodyTooLarge ||
         r == ParseResult::MalformedJson || r == ParseResult::NotObject ||
         r == ParseResult::MissingOrBadV ||
         r == ParseResult::UnsupportedVersion;
}

static void test_fuzz() {
  const char* bases[] = {
      kNormal, kZeros, kMax, kMissing1, kMissing2, kMissing3,
      kMissing4, kMissing5, kMissing6, kMissing7,
      R"({"v":1,"cpu":{"total":0.35,"cores":[-5,150,"x",true,null]}})",
      R"({"v":1,"net":{"if":"a\u0000b","rx":999999999999999999999}})",
      R"({"v":1,"ts":-5,"seq":-9,"x":[1,{"y":[true,false,null]},"\u00e9"]})",
      R"({not valid json)",
  };
  const size_t nbases = sizeof bases / sizeof bases[0];
  MetricsSample out;

  // Every truncation of every base payload.
  for (size_t b = 0; b < nbases; b++) {
    size_t len = strlen(bases[b]);
    for (size_t cut = 0; cut <= len; cut++) {
      ParseResult r = parse_bytes(bases[b], cut, out);
      check(is_known_result(r), "fuzz truncation result known");
    }
  }

  // Deterministic mutations and byte insertions.
  char buf[1100];
  uint32_t rng = 0x12345678u;
  for (int it = 0; it < 4000; it++) {
    size_t b = (size_t)(lcg_next(rng) % (uint32_t)nbases);
    size_t len = strlen(bases[b]);
    memcpy(buf, bases[b], len);
    unsigned nmut = 1u + (lcg_next(rng) % 5u);
    for (unsigned m = 0; m < nmut; m++) {
      uint32_t r = lcg_next(rng);
      if (len == 0) {
        buf[len++] = (char)(r & 0xFFu);
      } else if ((r & 7u) == 0 && len < 1024) {
        // append a random byte
        buf[len++] = (char)((r >> 8) & 0xFFu);
      } else {
        size_t pos = (size_t)((r >> 8) % (uint32_t)len);
        buf[pos] = (char)((r >> 16) & 0xFFu);
      }
    }
    if ((lcg_next(rng) & 3u) == 0 && len > 0) {
      len = (size_t)(lcg_next(rng) % (uint32_t)(len + 1));
    }
    ParseResult r = parse_bytes(buf, len, out);
    check(is_known_result(r), "fuzz mutation result known");
  }
}

int main() {
  test_protocol_payloads();
  test_structural_errors();
  test_body_size_limit();
  test_leniency_clamping();
  test_net_if();
  test_ts_seq_and_duplicates();
  test_cpu_total_rounding();
  test_depth_limit();
  test_store_offline();
  test_store_history();
  test_fuzz();

  printf("passed=%d failed=%d\n", g_passed, g_failed);
  return g_failed == 0 ? 0 : 1;
}
