#include "metrics.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

namespace cmm {
namespace {

// Deliberate safety divergence from the Python reference: the C++ parser
// rejects JSON containers nested more than this many levels deep (counting
// the top-level object as level 1) as MalformedJson, so no input of at most
// kMaxBody bytes can exhaust the stack. All other grammar rules match RFC
// 8259 strict JSON.
const int kMaxJsonDepth = 24;

const uint64_t kBytesMax = (uint64_t)1 << 53;
const uint64_t kRateMax = 1000000000000ULL;  // 1e12
const uint64_t kOpsMax = 1000000000ULL;      // 1e9

struct NumInfo {
  size_t start;
  size_t end;
  bool is_int;
};

bool utf8_valid(const char* s, size_t n) {
  size_t i = 0;
  while (i < n) {
    unsigned char c = (unsigned char)s[i];
    if (c < 0x80) {
      i++;
      continue;
    }
    if (c >= 0xC2 && c <= 0xDF) {
      if (i + 1 >= n) return false;
      unsigned char c1 = (unsigned char)s[i + 1];
      if (c1 < 0x80 || c1 > 0xBF) return false;
      i += 2;
      continue;
    }
    if (c == 0xE0) {
      if (i + 2 >= n) return false;
      unsigned char c1 = (unsigned char)s[i + 1];
      unsigned char c2 = (unsigned char)s[i + 2];
      if (c1 < 0xA0 || c1 > 0xBF) return false;
      if (c2 < 0x80 || c2 > 0xBF) return false;
      i += 3;
      continue;
    }
    if ((c >= 0xE1 && c <= 0xEC) || (c >= 0xEE && c <= 0xEF)) {
      if (i + 2 >= n) return false;
      unsigned char c1 = (unsigned char)s[i + 1];
      unsigned char c2 = (unsigned char)s[i + 2];
      if (c1 < 0x80 || c1 > 0xBF) return false;
      if (c2 < 0x80 || c2 > 0xBF) return false;
      i += 3;
      continue;
    }
    if (c == 0xED) {
      if (i + 2 >= n) return false;
      unsigned char c1 = (unsigned char)s[i + 1];
      unsigned char c2 = (unsigned char)s[i + 2];
      if (c1 < 0x80 || c1 > 0x9F) return false;
      if (c2 < 0x80 || c2 > 0xBF) return false;
      i += 3;
      continue;
    }
    if (c == 0xF0) {
      if (i + 3 >= n) return false;
      unsigned char c1 = (unsigned char)s[i + 1];
      unsigned char c2 = (unsigned char)s[i + 2];
      unsigned char c3 = (unsigned char)s[i + 3];
      if (c1 < 0x90 || c1 > 0xBF) return false;
      if (c2 < 0x80 || c2 > 0xBF) return false;
      if (c3 < 0x80 || c3 > 0xBF) return false;
      i += 4;
      continue;
    }
    if (c >= 0xF1 && c <= 0xF3) {
      if (i + 3 >= n) return false;
      unsigned char c1 = (unsigned char)s[i + 1];
      unsigned char c2 = (unsigned char)s[i + 2];
      unsigned char c3 = (unsigned char)s[i + 3];
      if (c1 < 0x80 || c1 > 0xBF) return false;
      if (c2 < 0x80 || c2 > 0xBF) return false;
      if (c3 < 0x80 || c3 > 0xBF) return false;
      i += 4;
      continue;
    }
    if (c == 0xF4) {
      if (i + 3 >= n) return false;
      unsigned char c1 = (unsigned char)s[i + 1];
      unsigned char c2 = (unsigned char)s[i + 2];
      unsigned char c3 = (unsigned char)s[i + 3];
      if (c1 < 0x80 || c1 > 0x8F) return false;
      if (c2 < 0x80 || c2 > 0xBF) return false;
      if (c3 < 0x80 || c3 > 0xBF) return false;
      i += 4;
      continue;
    }
    return false;
  }
  return true;
}

bool is_num_start(char c) { return c == '-' || (c >= '0' && c <= '9'); }

class Parser {
 public:
  Parser(const char* body, size_t len)
      : b_(body),
        n_(len),
        pos_(0),
        depth_(0),
        v_present_(false),
        v_is_int_(false),
        v_value_(0) {}

  ParseResult parse_document(MetricsSample& out) {
    skip_ws();
    if (pos_ >= n_) return ParseResult::MalformedJson;
    if (b_[pos_] == '{') {
      if (!parse_top_object(out)) return ParseResult::MalformedJson;
      skip_ws();
      if (pos_ != n_) return ParseResult::MalformedJson;
      if (!v_present_ || !v_is_int_) return ParseResult::MissingOrBadV;
      if (v_value_ != 1) return ParseResult::UnsupportedVersion;
      return ParseResult::Ok;
    }
    if (!skip_value()) return ParseResult::MalformedJson;
    skip_ws();
    if (pos_ != n_) return ParseResult::MalformedJson;
    return ParseResult::NotObject;
  }

 private:
  void skip_ws() {
    while (pos_ < n_) {
      char c = b_[pos_];
      if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
        pos_++;
      } else {
        break;
      }
    }
  }

  bool enter_container() {
    depth_++;
    if (depth_ > kMaxJsonDepth) return false;
    return true;
  }

  void leave_container() { depth_--; }

  // Parses a JSON string at pos_ (which must be '"'). Decodes escapes.
  // Stores up to cap decoded bytes in out (if out != 0), reports the total
  // number of decoded characters in *len_out and whether any non-ASCII
  // character (raw UTF-8 byte or \u escape >= 0x80) was seen.
  bool parse_string(char* out, size_t cap, size_t* len_out, bool* nonascii_out) {
    if (pos_ >= n_ || b_[pos_] != '"') return false;
    pos_++;
    size_t len = 0;
    size_t stored = 0;
    bool nonascii = false;
    for (;;) {
      if (pos_ >= n_) return false;
      unsigned char c = (unsigned char)b_[pos_];
      if (c == '"') {
        pos_++;
        break;
      }
      if (c < 0x20) return false;
      if (c == '\\') {
        pos_++;
        if (pos_ >= n_) return false;
        char e = b_[pos_++];
        unsigned char outc = 0;
        switch (e) {
          case '"': outc = '"'; break;
          case '\\': outc = '\\'; break;
          case '/': outc = '/'; break;
          case 'b': outc = 0x08; break;
          case 'f': outc = 0x0C; break;
          case 'n': outc = 0x0A; break;
          case 'r': outc = 0x0D; break;
          case 't': outc = 0x09; break;
          case 'u': {
            if (pos_ + 4 > n_) return false;
            unsigned cp = 0;
            for (int k = 0; k < 4; k++) {
              unsigned char h = (unsigned char)b_[pos_ + k];
              unsigned d;
              if (h >= '0' && h <= '9') {
                d = (unsigned)(h - '0');
              } else if (h >= 'a' && h <= 'f') {
                d = (unsigned)(h - 'a' + 10);
              } else if (h >= 'A' && h <= 'F') {
                d = (unsigned)(h - 'A' + 10);
              } else {
                return false;
              }
              cp = (cp << 4) | d;
            }
            pos_ += 4;
            len++;
            if (cp >= 0x80) {
              nonascii = true;
            } else if (out && stored < cap) {
              out[stored++] = (char)cp;
            }
            continue;
          }
          default:
            return false;
        }
        len++;
        if (out && stored < cap) out[stored++] = (char)outc;
        continue;
      }
      if (c < 0x80) {
        pos_++;
        len++;
        if (out && stored < cap) out[stored++] = (char)c;
      } else {
        // Valid UTF-8 was checked before parsing; mark non-ASCII. Counting
        // each byte here only affects non-ASCII strings, which are rejected.
        pos_++;
        len++;
        nonascii = true;
      }
    }
    if (len_out) *len_out = len;
    if (nonascii_out) *nonascii_out = nonascii;
    return true;
  }

  bool parse_key(char* buf, size_t cap, bool& known) {
    skip_ws();
    if (pos_ >= n_ || b_[pos_] != '"') return false;
    size_t len = 0;
    bool nonascii = false;
    if (!parse_string(buf, cap, &len, &nonascii)) return false;
    known = !nonascii && len < cap;
    if (known) buf[len] = '\0';
    return true;
  }

  bool scan_number(NumInfo& ni) {
    size_t p = pos_;
    if (p >= n_) return false;
    ni.start = p;
    if (b_[p] == '-') {
      p++;
      if (p >= n_) return false;
    }
    if (b_[p] == '0') {
      p++;
      if (p < n_ && b_[p] >= '0' && b_[p] <= '9') return false;
    } else if (b_[p] >= '1' && b_[p] <= '9') {
      p++;
      while (p < n_ && b_[p] >= '0' && b_[p] <= '9') p++;
    } else {
      return false;
    }
    bool is_int = true;
    if (p < n_ && b_[p] == '.') {
      is_int = false;
      p++;
      if (p >= n_ || b_[p] < '0' || b_[p] > '9') return false;
      while (p < n_ && b_[p] >= '0' && b_[p] <= '9') p++;
    }
    if (p < n_ && (b_[p] == 'e' || b_[p] == 'E')) {
      is_int = false;
      p++;
      if (p < n_ && (b_[p] == '+' || b_[p] == '-')) p++;
      if (p >= n_ || b_[p] < '0' || b_[p] > '9') return false;
      while (p < n_ && b_[p] >= '0' && b_[p] <= '9') p++;
    }
    ni.end = p;
    ni.is_int = is_int;
    pos_ = p;
    return true;
  }

  int64_t parse_sat_int(const NumInfo& ni) const {
    size_t i = ni.start;
    bool neg = false;
    if (i < ni.end && b_[i] == '-') {
      neg = true;
      i++;
    }
    uint64_t limit = neg ? (uint64_t)INT64_MAX + 1u : (uint64_t)INT64_MAX;
    uint64_t acc = 0;
    bool over = false;
    for (; i < ni.end; i++) {
      uint64_t d = (uint64_t)(b_[i] - '0');
      if (acc > (limit - d) / 10u) {
        over = true;
        break;
      }
      acc = acc * 10u + d;
    }
    if (over) return neg ? INT64_MIN : INT64_MAX;
    if (neg) {
      if (acc == (uint64_t)INT64_MAX + 1u) return INT64_MIN;
      return -(int64_t)acc;
    }
    return (int64_t)acc;
  }

  bool num_to_double(const NumInfo& ni, double& out) {
    size_t len = ni.end - ni.start;
    if (len >= kMaxBody + 1) return false;
    char buf[kMaxBody + 1];
    memcpy(buf, b_ + ni.start, len);
    buf[len] = '\0';
    char* endp = 0;
    double v = strtod(buf, &endp);
    if (endp != buf + len) return false;
    out = v;
    return true;
  }

  int clamp_round_cpu(double d) const {
    if (!(d > 0.0)) d = 0.0;
    if (d > 100.0) d = 100.0;
    char buf[32];
    snprintf(buf, sizeof buf, "%.1f", d);
    int whole = 0;
    size_t i = 0;
    while (buf[i] >= '0' && buf[i] <= '9') {
      whole = whole * 10 + (buf[i] - '0');
      i++;
    }
    int frac = 0;
    if (buf[i] == '.' && buf[i + 1] >= '0' && buf[i + 1] <= '9') {
      frac = buf[i + 1] - '0';
    }
    int x10 = whole * 10 + frac;
    if (x10 < 0) x10 = 0;
    if (x10 > 1000) x10 = 1000;
    return x10;
  }

  bool skip_value() {
    skip_ws();
    if (pos_ >= n_) return false;
    char c = b_[pos_];
    if (c == '{') {
      if (!enter_container()) return false;
      pos_++;
      skip_ws();
      if (pos_ < n_ && b_[pos_] == '}') {
        pos_++;
        leave_container();
        return true;
      }
      for (;;) {
        skip_ws();
        if (pos_ >= n_ || b_[pos_] != '"') return false;
        if (!parse_string(0, 0, 0, 0)) return false;
        skip_ws();
        if (pos_ >= n_ || b_[pos_] != ':') return false;
        pos_++;
        if (!skip_value()) return false;
        skip_ws();
        if (pos_ >= n_) return false;
        if (b_[pos_] == ',') {
          pos_++;
          continue;
        }
        if (b_[pos_] == '}') {
          pos_++;
          leave_container();
          return true;
        }
        return false;
      }
    }
    if (c == '[') {
      if (!enter_container()) return false;
      pos_++;
      skip_ws();
      if (pos_ < n_ && b_[pos_] == ']') {
        pos_++;
        leave_container();
        return true;
      }
      for (;;) {
        if (!skip_value()) return false;
        skip_ws();
        if (pos_ >= n_) return false;
        if (b_[pos_] == ',') {
          pos_++;
          continue;
        }
        if (b_[pos_] == ']') {
          pos_++;
          leave_container();
          return true;
        }
        return false;
      }
    }
    if (c == '"') return parse_string(0, 0, 0, 0);
    if (c == 't') {
      if (n_ - pos_ >= 4 && memcmp(b_ + pos_, "true", 4) == 0) {
        pos_ += 4;
        return true;
      }
      return false;
    }
    if (c == 'f') {
      if (n_ - pos_ >= 5 && memcmp(b_ + pos_, "false", 5) == 0) {
        pos_ += 5;
        return true;
      }
      return false;
    }
    if (c == 'n') {
      if (n_ - pos_ >= 4 && memcmp(b_ + pos_, "null", 4) == 0) {
        pos_ += 4;
        return true;
      }
      return false;
    }
    if (is_num_start(c)) {
      NumInfo ni;
      return scan_number(ni);
    }
    return false;
  }

  bool parse_v_value() {
    skip_ws();
    if (pos_ >= n_) return false;
    v_present_ = true;
    if (is_num_start(b_[pos_])) {
      NumInfo ni;
      if (!scan_number(ni)) return false;
      if (ni.is_int) {
        v_is_int_ = true;
        v_value_ = parse_sat_int(ni);
      } else {
        v_is_int_ = false;
        v_value_ = 0;
      }
      return true;
    }
    v_is_int_ = false;
    v_value_ = 0;
    return skip_value();
  }

  bool parse_ts_value(MetricsSample& s) {
    s.flags &= ~(uint32_t)kTs;
    s.ts = 0;
    skip_ws();
    if (pos_ >= n_) return false;
    if (!is_num_start(b_[pos_])) return skip_value();
    NumInfo ni;
    if (!scan_number(ni)) return false;
    if (!ni.is_int) return true;
    int64_t v = parse_sat_int(ni);
    if (v >= 0) {
      s.ts = v;
      s.flags |= (uint32_t)kTs;
    }
    return true;
  }

  bool parse_seq_value(MetricsSample& s) {
    s.flags &= ~(uint32_t)kSeq;
    s.seq = 0;
    skip_ws();
    if (pos_ >= n_) return false;
    if (!is_num_start(b_[pos_])) return skip_value();
    NumInfo ni;
    if (!scan_number(ni)) return false;
    if (!ni.is_int) return true;
    int64_t v = parse_sat_int(ni);
    if (v < 0) v = 0;
    s.seq = v;
    s.flags |= (uint32_t)kSeq;
    return true;
  }

  bool parse_clamped_int(int64_t lo, int64_t hi, bool& ok, int64_t& out) {
    skip_ws();
    if (pos_ >= n_) return false;
    if (is_num_start(b_[pos_])) {
      NumInfo ni;
      if (!scan_number(ni)) return false;
      if (!ni.is_int) {
        ok = false;
        return true;
      }
      int64_t v = parse_sat_int(ni);
      if (v < lo) v = lo;
      if (v > hi) v = hi;
      ok = true;
      out = v;
      return true;
    }
    ok = false;
    return skip_value();
  }

  bool parse_cpu_total(MetricsSample& s) {
    skip_ws();
    if (pos_ >= n_) return false;
    if (!is_num_start(b_[pos_])) return skip_value();
    NumInfo ni;
    if (!scan_number(ni)) return false;
    double d;
    if (ni.is_int) {
      d = (double)parse_sat_int(ni);
    } else {
      if (!num_to_double(ni, d)) return false;
      if (!isfinite(d)) return true;
    }
    int x10 = clamp_round_cpu(d);
    s.cpu_total_x10 = (uint16_t)x10;
    s.flags |= (uint32_t)kCpuTotal;
    return true;
  }

  bool parse_cpu_cores(MetricsSample& s) {
    skip_ws();
    if (pos_ >= n_) return false;
    if (b_[pos_] != '[') return skip_value();
    if (!enter_container()) return false;
    pos_++;
    skip_ws();
    if (pos_ < n_ && b_[pos_] == ']') {
      pos_++;
      leave_container();
      return true;
    }
    size_t count = 0;
    for (;;) {
      skip_ws();
      if (pos_ >= n_) return false;
      uint8_t val = kCoreUnavailable;
      if (is_num_start(b_[pos_])) {
        NumInfo ni;
        if (!scan_number(ni)) return false;
        if (ni.is_int) {
          int64_t iv = parse_sat_int(ni);
          if (iv < 0) {
            val = 0;
          } else if (iv > 100) {
            val = 100;
          } else {
            val = (uint8_t)iv;
          }
        }
      } else {
        if (!skip_value()) return false;
      }
      if (count < kMaxCores) s.cores[count] = val;
      count++;
      skip_ws();
      if (pos_ >= n_) return false;
      if (b_[pos_] == ',') {
        pos_++;
        continue;
      }
      if (b_[pos_] == ']') {
        pos_++;
        leave_container();
        break;
      }
      return false;
    }
    if (count > 0) {
      s.core_count = (uint8_t)(count < kMaxCores ? count : kMaxCores);
      s.flags |= (uint32_t)kCpuCores;
    }
    return true;
  }

  bool parse_cpu_group(MetricsSample& s) {
    skip_ws();
    if (pos_ >= n_) return false;
    if (b_[pos_] != '{') return skip_value();
    if (!enter_container()) return false;
    pos_++;
    skip_ws();
    if (pos_ < n_ && b_[pos_] == '}') {
      pos_++;
      leave_container();
      return true;
    }
    for (;;) {
      char kb[16];
      bool known = false;
      if (!parse_key(kb, sizeof kb, known)) return false;
      skip_ws();
      if (pos_ >= n_ || b_[pos_] != ':') return false;
      pos_++;
      if (known && strcmp(kb, "total") == 0) {
        s.flags &= ~(uint32_t)kCpuTotal;
        s.cpu_total_x10 = 0;
        if (!parse_cpu_total(s)) return false;
      } else if (known && strcmp(kb, "cores") == 0) {
        s.flags &= ~(uint32_t)kCpuCores;
        s.core_count = 0;
        for (uint8_t i = 0; i < kMaxCores; i++) s.cores[i] = kCoreUnavailable;
        if (!parse_cpu_cores(s)) return false;
      } else {
        if (!skip_value()) return false;
      }
      skip_ws();
      if (pos_ >= n_) return false;
      if (b_[pos_] == ',') {
        pos_++;
        continue;
      }
      if (b_[pos_] == '}') {
        pos_++;
        leave_container();
        return true;
      }
      return false;
    }
  }

  bool parse_mem_group(MetricsSample& s) {
    skip_ws();
    if (pos_ >= n_) return false;
    if (b_[pos_] != '{') return skip_value();
    if (!enter_container()) return false;
    pos_++;
    skip_ws();
    if (pos_ < n_ && b_[pos_] == '}') {
      pos_++;
      leave_container();
      return true;
    }
    for (;;) {
      char kb[16];
      bool known = false;
      if (!parse_key(kb, sizeof kb, known)) return false;
      skip_ws();
      if (pos_ >= n_ || b_[pos_] != ':') return false;
      pos_++;
      bool ok = false;
      int64_t v = 0;
      if (known && strcmp(kb, "pct") == 0) {
        s.flags &= ~(uint32_t)kMemPct;
        s.mem_pct = 0;
        if (!parse_clamped_int(0, 100, ok, v)) return false;
        if (ok) {
          s.mem_pct = (uint8_t)v;
          s.flags |= (uint32_t)kMemPct;
        }
      } else if (known && strcmp(kb, "level") == 0) {
        s.flags &= ~(uint32_t)kMemLevel;
        s.mem_level = 0;
        if (!parse_clamped_int(0, 2, ok, v)) return false;
        if (ok) {
          s.mem_level = (uint8_t)v;
          s.flags |= (uint32_t)kMemLevel;
        }
      } else if (known && strcmp(kb, "app") == 0) {
        s.flags &= ~(uint32_t)kMemApp;
        s.mem_app = 0;
        if (!parse_clamped_int(0, (int64_t)kBytesMax, ok, v)) return false;
        if (ok) {
          s.mem_app = (uint64_t)v;
          s.flags |= (uint32_t)kMemApp;
        }
      } else if (known && strcmp(kb, "wired") == 0) {
        s.flags &= ~(uint32_t)kMemWired;
        s.mem_wired = 0;
        if (!parse_clamped_int(0, (int64_t)kBytesMax, ok, v)) return false;
        if (ok) {
          s.mem_wired = (uint64_t)v;
          s.flags |= (uint32_t)kMemWired;
        }
      } else if (known && strcmp(kb, "compressed") == 0) {
        s.flags &= ~(uint32_t)kMemCompressed;
        s.mem_compressed = 0;
        if (!parse_clamped_int(0, (int64_t)kBytesMax, ok, v)) return false;
        if (ok) {
          s.mem_compressed = (uint64_t)v;
          s.flags |= (uint32_t)kMemCompressed;
        }
      } else if (known && strcmp(kb, "swap_used") == 0) {
        s.flags &= ~(uint32_t)kMemSwapUsed;
        s.mem_swap_used = 0;
        if (!parse_clamped_int(0, (int64_t)kBytesMax, ok, v)) return false;
        if (ok) {
          s.mem_swap_used = (uint64_t)v;
          s.flags |= (uint32_t)kMemSwapUsed;
        }
      } else if (known && strcmp(kb, "swap_total") == 0) {
        s.flags &= ~(uint32_t)kMemSwapTotal;
        s.mem_swap_total = 0;
        if (!parse_clamped_int(0, (int64_t)kBytesMax, ok, v)) return false;
        if (ok) {
          s.mem_swap_total = (uint64_t)v;
          s.flags |= (uint32_t)kMemSwapTotal;
        }
      } else {
        if (!skip_value()) return false;
      }
      skip_ws();
      if (pos_ >= n_) return false;
      if (b_[pos_] == ',') {
        pos_++;
        continue;
      }
      if (b_[pos_] == '}') {
        pos_++;
        leave_container();
        return true;
      }
      return false;
    }
  }

  bool parse_disk_group(MetricsSample& s) {
    skip_ws();
    if (pos_ >= n_) return false;
    if (b_[pos_] != '{') return skip_value();
    if (!enter_container()) return false;
    pos_++;
    skip_ws();
    if (pos_ < n_ && b_[pos_] == '}') {
      pos_++;
      leave_container();
      return true;
    }
    for (;;) {
      char kb[16];
      bool known = false;
      if (!parse_key(kb, sizeof kb, known)) return false;
      skip_ws();
      if (pos_ >= n_ || b_[pos_] != ':') return false;
      pos_++;
      bool ok = false;
      int64_t v = 0;
      if (known && strcmp(kb, "r") == 0) {
        s.flags &= ~(uint32_t)kDiskR;
        s.disk_r = 0;
        if (!parse_clamped_int(0, (int64_t)kRateMax, ok, v)) return false;
        if (ok) {
          s.disk_r = (uint64_t)v;
          s.flags |= (uint32_t)kDiskR;
        }
      } else if (known && strcmp(kb, "w") == 0) {
        s.flags &= ~(uint32_t)kDiskW;
        s.disk_w = 0;
        if (!parse_clamped_int(0, (int64_t)kRateMax, ok, v)) return false;
        if (ok) {
          s.disk_w = (uint64_t)v;
          s.flags |= (uint32_t)kDiskW;
        }
      } else if (known && strcmp(kb, "rops") == 0) {
        s.flags &= ~(uint32_t)kDiskRops;
        s.disk_rops = 0;
        if (!parse_clamped_int(0, (int64_t)kOpsMax, ok, v)) return false;
        if (ok) {
          s.disk_rops = (uint32_t)v;
          s.flags |= (uint32_t)kDiskRops;
        }
      } else if (known && strcmp(kb, "wops") == 0) {
        s.flags &= ~(uint32_t)kDiskWops;
        s.disk_wops = 0;
        if (!parse_clamped_int(0, (int64_t)kOpsMax, ok, v)) return false;
        if (ok) {
          s.disk_wops = (uint32_t)v;
          s.flags |= (uint32_t)kDiskWops;
        }
      } else if (known && strcmp(kb, "free") == 0) {
        s.flags &= ~(uint32_t)kDiskFree;
        s.disk_free = 0;
        if (!parse_clamped_int(0, (int64_t)kBytesMax, ok, v)) return false;
        if (ok) {
          s.disk_free = (uint64_t)v;
          s.flags |= (uint32_t)kDiskFree;
        }
      } else if (known && strcmp(kb, "total") == 0) {
        s.flags &= ~(uint32_t)kDiskTotal;
        s.disk_total = 0;
        if (!parse_clamped_int(0, (int64_t)kBytesMax, ok, v)) return false;
        if (ok) {
          s.disk_total = (uint64_t)v;
          s.flags |= (uint32_t)kDiskTotal;
        }
      } else {
        if (!skip_value()) return false;
      }
      skip_ws();
      if (pos_ >= n_) return false;
      if (b_[pos_] == ',') {
        pos_++;
        continue;
      }
      if (b_[pos_] == '}') {
        pos_++;
        leave_container();
        return true;
      }
      return false;
    }
  }

  bool parse_net_if(MetricsSample& s) {
    skip_ws();
    if (pos_ >= n_) return false;
    if (b_[pos_] != '"') return skip_value();
    char tmp[kNetIfMax];
    size_t len = 0;
    bool nonascii = false;
    if (!parse_string(tmp, sizeof tmp, &len, &nonascii)) return false;
    if (len == 0 || nonascii) return true;
    size_t take = len < sizeof tmp ? len : sizeof tmp;
    memcpy(s.net_if, tmp, take);
    s.net_if[take] = '\0';
    s.flags |= (uint32_t)kNetIf;
    return true;
  }

  bool parse_net_group(MetricsSample& s) {
    skip_ws();
    if (pos_ >= n_) return false;
    if (b_[pos_] != '{') return skip_value();
    if (!enter_container()) return false;
    pos_++;
    skip_ws();
    if (pos_ < n_ && b_[pos_] == '}') {
      pos_++;
      leave_container();
      return true;
    }
    for (;;) {
      char kb[16];
      bool known = false;
      if (!parse_key(kb, sizeof kb, known)) return false;
      skip_ws();
      if (pos_ >= n_ || b_[pos_] != ':') return false;
      pos_++;
      bool ok = false;
      int64_t v = 0;
      if (known && strcmp(kb, "if") == 0) {
        s.flags &= ~(uint32_t)kNetIf;
        memset(s.net_if, 0, sizeof s.net_if);
        if (!parse_net_if(s)) return false;
      } else if (known && strcmp(kb, "rx") == 0) {
        s.flags &= ~(uint32_t)kNetRx;
        s.net_rx = 0;
        if (!parse_clamped_int(0, (int64_t)kRateMax, ok, v)) return false;
        if (ok) {
          s.net_rx = (uint64_t)v;
          s.flags |= (uint32_t)kNetRx;
        }
      } else if (known && strcmp(kb, "tx") == 0) {
        s.flags &= ~(uint32_t)kNetTx;
        s.net_tx = 0;
        if (!parse_clamped_int(0, (int64_t)kRateMax, ok, v)) return false;
        if (ok) {
          s.net_tx = (uint64_t)v;
          s.flags |= (uint32_t)kNetTx;
        }
      } else if (known && strcmp(kb, "rpk") == 0) {
        s.flags &= ~(uint32_t)kNetRpk;
        s.net_rpk = 0;
        if (!parse_clamped_int(0, (int64_t)kOpsMax, ok, v)) return false;
        if (ok) {
          s.net_rpk = (uint32_t)v;
          s.flags |= (uint32_t)kNetRpk;
        }
      } else if (known && strcmp(kb, "tpk") == 0) {
        s.flags &= ~(uint32_t)kNetTpk;
        s.net_tpk = 0;
        if (!parse_clamped_int(0, (int64_t)kOpsMax, ok, v)) return false;
        if (ok) {
          s.net_tpk = (uint32_t)v;
          s.flags |= (uint32_t)kNetTpk;
        }
      } else {
        if (!skip_value()) return false;
      }
      skip_ws();
      if (pos_ >= n_) return false;
      if (b_[pos_] == ',') {
        pos_++;
        continue;
      }
      if (b_[pos_] == '}') {
        pos_++;
        leave_container();
        return true;
      }
      return false;
    }
  }

  void clear_cpu(MetricsSample& s) {
    s.flags &= ~(uint32_t)(kCpuTotal | kCpuCores);
    s.cpu_total_x10 = 0;
    s.core_count = 0;
    for (uint8_t i = 0; i < kMaxCores; i++) s.cores[i] = kCoreUnavailable;
  }

  void clear_mem(MetricsSample& s) {
    s.flags &= ~(uint32_t)(kMemPct | kMemLevel | kMemApp | kMemWired |
                           kMemCompressed | kMemSwapUsed | kMemSwapTotal);
    s.mem_pct = 0;
    s.mem_level = 0;
    s.mem_app = 0;
    s.mem_wired = 0;
    s.mem_compressed = 0;
    s.mem_swap_used = 0;
    s.mem_swap_total = 0;
  }

  void clear_disk(MetricsSample& s) {
    s.flags &= ~(uint32_t)(kDiskR | kDiskW | kDiskRops | kDiskWops |
                           kDiskFree | kDiskTotal);
    s.disk_r = 0;
    s.disk_w = 0;
    s.disk_rops = 0;
    s.disk_wops = 0;
    s.disk_free = 0;
    s.disk_total = 0;
  }

  void clear_net(MetricsSample& s) {
    s.flags &= ~(uint32_t)(kNetIf | kNetRx | kNetTx | kNetRpk | kNetTpk);
    memset(s.net_if, 0, sizeof s.net_if);
    s.net_rx = 0;
    s.net_tx = 0;
    s.net_rpk = 0;
    s.net_tpk = 0;
  }

  bool parse_top_object(MetricsSample& s) {
    if (pos_ >= n_ || b_[pos_] != '{') return false;
    if (!enter_container()) return false;
    pos_++;
    skip_ws();
    if (pos_ < n_ && b_[pos_] == '}') {
      pos_++;
      leave_container();
      return true;
    }
    for (;;) {
      char kb[16];
      bool known = false;
      if (!parse_key(kb, sizeof kb, known)) return false;
      skip_ws();
      if (pos_ >= n_ || b_[pos_] != ':') return false;
      pos_++;
      if (known && strcmp(kb, "v") == 0) {
        if (!parse_v_value()) return false;
      } else if (known && strcmp(kb, "ts") == 0) {
        if (!parse_ts_value(s)) return false;
      } else if (known && strcmp(kb, "seq") == 0) {
        if (!parse_seq_value(s)) return false;
      } else if (known && strcmp(kb, "cpu") == 0) {
        clear_cpu(s);
        if (!parse_cpu_group(s)) return false;
      } else if (known && strcmp(kb, "mem") == 0) {
        clear_mem(s);
        if (!parse_mem_group(s)) return false;
      } else if (known && strcmp(kb, "disk") == 0) {
        clear_disk(s);
        if (!parse_disk_group(s)) return false;
      } else if (known && strcmp(kb, "net") == 0) {
        clear_net(s);
        if (!parse_net_group(s)) return false;
      } else {
        if (!skip_value()) return false;
      }
      skip_ws();
      if (pos_ >= n_) return false;
      if (b_[pos_] == ',') {
        pos_++;
        continue;
      }
      if (b_[pos_] == '}') {
        pos_++;
        leave_container();
        return true;
      }
      return false;
    }
  }

  const char* b_;
  size_t n_;
  size_t pos_;
  int depth_;
  bool v_present_;
  bool v_is_int_;
  int64_t v_value_;
};

}  // namespace

void reset_sample(MetricsSample& s) {
  memset(&s, 0, sizeof s);
  for (uint8_t i = 0; i < kMaxCores; i++) s.cores[i] = kCoreUnavailable;
}

ParseResult parse_metrics(const char* body, size_t len, MetricsSample& out) {
  reset_sample(out);
  if (len > kMaxBody) return ParseResult::BodyTooLarge;
  if (body == 0 && len > 0) return ParseResult::MalformedJson;
  if (!utf8_valid(body, len)) return ParseResult::MalformedJson;
  Parser p(body, len);
  ParseResult r = p.parse_document(out);
  if (r != ParseResult::Ok) reset_sample(out);
  return r;
}

int parse_result_status(ParseResult r) {
  switch (r) {
    case ParseResult::Ok: return 200;
    case ParseResult::BodyTooLarge: return 413;
    default: return 400;
  }
}

const char* parse_result_error(ParseResult r) {
  switch (r) {
    case ParseResult::Ok: return "";
    case ParseResult::BodyTooLarge: return "body too large";
    case ParseResult::MalformedJson: return "malformed JSON";
    case ParseResult::NotObject: return "top-level value must be a JSON object";
    case ParseResult::MissingOrBadV: return "missing or non-integer v";
    case ParseResult::UnsupportedVersion: return "unsupported v";
  }
  return "";
}

MetricsStore::MetricsStore()
    : slots_(0),
      last_seen_ms_(0),
      accepted_(0),
      rejected_400_(0),
      rejected_413_(0),
      filled_slots_(0),
      last_status_(0),
      received_(false) {
  reset_sample(latest_);
}

MetricsStore::~MetricsStore() { end(); }

bool MetricsStore::begin() {
  if (slots_ != 0) return true;
  slots_ = (Slot*)calloc(kHistorySlots, sizeof(Slot));
  if (slots_ == 0) return false;
  filled_slots_ = 0;
  return true;
}

void MetricsStore::end() {
  if (slots_ != 0) {
    free(slots_);
    slots_ = 0;
  }
  reset_sample(latest_);
  last_seen_ms_ = 0;
  accepted_ = 0;
  rejected_400_ = 0;
  rejected_413_ = 0;
  filled_slots_ = 0;
  last_status_ = 0;
  received_ = false;
}

bool MetricsStore::history_ok() const { return slots_ != 0; }

size_t MetricsStore::history_bytes() const {
  return slots_ != 0 ? (size_t)kHistorySlots * sizeof(Slot) : 0;
}

void MetricsStore::accept(uint32_t now_ms, const MetricsSample& s) {
  received_ = true;
  last_seen_ms_ = now_ms;
  latest_ = s;
  accepted_++;
  last_status_ = 200;
  if (slots_ != 0) {
    uint32_t t_s = now_ms / 1000u;
    uint32_t idx = t_s % (uint32_t)kHistorySlots;
    if (!slots_[idx].valid) {
      slots_[idx].valid = 1;
      filled_slots_++;
    }
    slots_[idx].sample = s;
    slots_[idx].second = t_s;
  }
}

void MetricsStore::note_reject(ParseResult r) {
  if (r == ParseResult::Ok) return;
  if (r == ParseResult::BodyTooLarge) {
    rejected_413_++;
    last_status_ = 413;
  } else {
    rejected_400_++;
    last_status_ = 400;
  }
}

bool MetricsStore::online(uint32_t now_ms) const {
  if (!received_) return false;
  return (uint32_t)(now_ms - last_seen_ms_) < kOfflineMs;
}

bool MetricsStore::received() const { return received_; }

uint32_t MetricsStore::last_seen_age_ms(uint32_t now_ms) const {
  return (uint32_t)(now_ms - last_seen_ms_);
}

const MetricsSample& MetricsStore::latest() const { return latest_; }

uint32_t MetricsStore::accepted() const { return accepted_; }
uint32_t MetricsStore::rejected_400() const { return rejected_400_; }
uint32_t MetricsStore::rejected_413() const { return rejected_413_; }
int MetricsStore::last_status() const { return last_status_; }

const MetricsSample* MetricsStore::slot_for_second(uint32_t t_s) const {
  if (slots_ == 0) return 0;
  uint32_t idx = t_s % (uint32_t)kHistorySlots;
  if (!slots_[idx].valid) return 0;
  if (slots_[idx].second != t_s) return 0;
  return &slots_[idx].sample;
}

const MetricsSample* MetricsStore::slot_at_offset(uint32_t now_ms,
                                                  uint16_t offset_s) const {
  if (slots_ == 0) return 0;
  if (offset_s >= kHistorySlots) return 0;
  uint32_t cur = now_ms / 1000u;
  if (cur < offset_s) return 0;
  return slot_for_second(cur - (uint32_t)offset_s);
}

uint16_t MetricsStore::filled_slots() const { return filled_slots_; }

}  // namespace cmm
