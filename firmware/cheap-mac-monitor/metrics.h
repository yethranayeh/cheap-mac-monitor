#ifndef CMM_METRICS_H
#define CMM_METRICS_H

#include <stddef.h>
#include <stdint.h>

namespace cmm {

constexpr size_t kMaxBody = 1024;
constexpr uint16_t kHistorySlots = 300;
constexpr uint32_t kOfflineMs = 3000;
constexpr uint8_t kMaxCores = 32;
constexpr uint8_t kNetIfMax = 15;
constexpr uint8_t kCoreUnavailable = 0xFF;

enum class ParseResult : uint8_t {
  Ok = 0,
  BodyTooLarge,
  MalformedJson,
  NotObject,
  MissingOrBadV,
  UnsupportedVersion
};

enum SeriesBits : uint32_t {
  kCpuTotal = 1u << 0,
  kCpuCores = 1u << 1,
  kMemPct = 1u << 2,
  kMemLevel = 1u << 3,
  kMemApp = 1u << 4,
  kMemWired = 1u << 5,
  kMemCompressed = 1u << 6,
  kMemSwapUsed = 1u << 7,
  kMemSwapTotal = 1u << 8,
  kDiskR = 1u << 9,
  kDiskW = 1u << 10,
  kDiskRops = 1u << 11,
  kDiskWops = 1u << 12,
  kDiskFree = 1u << 13,
  kDiskTotal = 1u << 14,
  kNetIf = 1u << 15,
  kNetRx = 1u << 16,
  kNetTx = 1u << 17,
  kNetRpk = 1u << 18,
  kNetTpk = 1u << 19,
  kTs = 1u << 20,
  kSeq = 1u << 21
};

struct MetricsSample {
  uint64_t mem_app, mem_wired, mem_compressed, mem_swap_used, mem_swap_total;
  uint64_t disk_r, disk_w, disk_free, disk_total;
  uint64_t net_rx, net_tx;
  int64_t ts, seq;
  uint32_t flags;
  uint32_t disk_rops, disk_wops, net_rpk, net_tpk;
  uint16_t cpu_total_x10;
  uint8_t core_count;
  uint8_t cores[kMaxCores];
  uint8_t mem_pct, mem_level;
  char net_if[kNetIfMax + 1];
};

void reset_sample(MetricsSample& s);
ParseResult parse_metrics(const char* body, size_t len, MetricsSample& out);
int parse_result_status(ParseResult r);
const char* parse_result_error(ParseResult r);

class MetricsStore {
 public:
  MetricsStore();
  ~MetricsStore();

  bool begin();
  void end();
  bool history_ok() const;
  size_t history_bytes() const;

  void accept(uint32_t now_ms, const MetricsSample& s);
  void note_reject(ParseResult r);

  bool online(uint32_t now_ms) const;
  bool received() const;
  uint32_t last_seen_age_ms(uint32_t now_ms) const;
  const MetricsSample& latest() const;

  uint32_t accepted() const;
  uint32_t rejected_400() const;
  uint32_t rejected_413() const;
  int last_status() const;

  const MetricsSample* slot_for_second(uint32_t t_s) const;
  const MetricsSample* slot_at_offset(uint32_t now_ms, uint16_t offset_s) const;
  uint16_t filled_slots() const;

 private:
  struct Slot {
    MetricsSample sample;
    uint32_t second;
    uint8_t valid;
  };

  MetricsStore(const MetricsStore&);
  MetricsStore& operator=(const MetricsStore&);

  Slot* slots_;
  MetricsSample latest_;
  uint32_t last_seen_ms_;
  uint32_t accepted_;
  uint32_t rejected_400_;
  uint32_t rejected_413_;
  uint16_t filled_slots_;
  int last_status_;
  bool received_;
};

}  // namespace cmm

#endif  // CMM_METRICS_H
