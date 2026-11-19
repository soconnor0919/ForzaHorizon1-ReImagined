#pragma once
// Isolated fixture-only observation. No clocks, guest reads, or allocation when disabled.
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace fh1_swap_trace {
constexpr uint32_t kStock = 0xC0036400u, kVr = 0xC0046400u, kDiagnostic = 0xC0056400u;
constexpr uint32_t kSignature = 0x53574150u, kFiller = 0x80000000u;
constexpr uint32_t kMaxSwaps = 8192;
constexpr size_t kMaxEvents = 65536;
// The original VR tag stays in word12. Only validated reserved filler is consumed.
inline bool Extend(uint32_t* words, uint32_t id) {
  if (!id || words[8] != kSignature || words[13] != kFiller ||
      (words[7] != kStock && words[7] != kVr) ||
      (words[7] == kStock && words[12] != kFiller)) return false;
  if (words[7] == kStock) words[12] = 0;
  words[7] = kDiagnostic;
  words[13] = id;
  return true;
}
enum Status : uint32_t { kOk, kMissing, kDuplicateOrDisordered, kOutOfRange,
                         kLayout, kNoClose, kClosed, kPriming, kFailed, kOverflow };
struct Sequence {
  uint32_t last = 0;
  uint64_t seen = 0;
  Status Take(uint32_t id, uint32_t limit) {
    ++seen;
    if (!id) return kMissing;
    if (id > limit) return kOutOfRange;
    if (id <= last) return kDuplicateOrDisordered;
    last = id;
    return kOk;  // Gaps remain explicit in the emitted id/sequence; never filled.
  }
};
// Fixture oracle: a successful swap return is not evidence of a closed frame.
struct Closure {
  uint32_t count = 0;
  uint64_t frame = 0, submission = 0;
  void Note(uint64_t f, uint64_t s) { ++count; frame = f; submission = s; }
  bool Exact() const { return count == 1 && frame && submission; }
};
using Scalars = std::array<uint64_t, 8>;
inline Scalars Difference(const Scalars& now, const Scalars& before, bool& monotone) {
  Scalars result{};
  monotone = true;
  for (size_t i = 0; i < result.size(); ++i) {
    if (now[i] < before[i]) monotone = false;
    else result[i] = now[i] - before[i];
  }
  return result;
}
inline bool Enabled() {
  static const bool enabled = [] { const char* v = std::getenv("FH1_M4_ACCEPTED_SWAP_TRACE");
    return v && std::strcmp(v, "1") == 0; }();
  return enabled;
}
inline uint32_t Setting(const char* name, uint32_t fallback, uint32_t maximum) {
  const char* v = std::getenv(name);
  if (!v || !*v) return fallback;
  char* end = nullptr;
  const unsigned long n = std::strtoul(v, &end, 10);
  return end && !*end && n && n <= maximum ? uint32_t(n) : fallback;
}
inline uint32_t Limit() {
  static const uint32_t n = Setting("FH1_M4_ACCEPTED_SWAP_TRACE_SWAPS", 4096, kMaxSwaps);
  return n;
}
inline uint32_t Skip() {
  static const uint32_t n = [] { const char* v = std::getenv("FH1_M4_ACCEPTED_SWAP_TRACE_SKIP");
    return v && std::strcmp(v, "0") == 0 ? 0u : Setting("FH1_M4_ACCEPTED_SWAP_TRACE_SKIP", 0, 1000000); }();
  return n;
}
inline uint64_t Now() {
  return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
      std::chrono::steady_clock::now().time_since_epoch()).count());
}
enum Stage : uint32_t { kHostEntry, kHostSdkReturn, kHostTag, kHostExit, kDecode,
                        kRecorderBegin, kRecorderEnd, kClose, kCost, kEndSubmission, kWaitBounds, kWaitCoverage };
struct Receipt { uint32_t id = 0; uint64_t sequence = 0; Status status = kMissing; };
struct Row {
  uint64_t ns = 0;
  uint32_t stage = 0, status = 0, id = 0;
  uint64_t sequence = 0, frame = 0, submission = 0, a = 0, b = 0;
  Scalars scalars{};
  std::array<double, 8> cost{};
};
struct State {
  explicit State(const char* role) : role(role) {
    const char* v = std::getenv(std::strcmp(role, "host") == 0 ?
        "FH1_M4_ACCEPTED_SWAP_TRACE_HOST" : "FH1_M4_ACCEPTED_SWAP_TRACE_SDK");
    if (v) path = v;
    rows.reserve(kMaxEvents);
    steady_before = Now();
    epoch_ns = uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count());
    steady_after = Now();
  }
  ~State() { Flush("destructor"); }
  void Add(Row row) {
    if (!row.ns) row.ns = Now();  // Only called under the explicit Enabled branch.
    std::lock_guard lock(mutex);
    if (sealed) { ++after_seal; return; }
    if (rows.size() == kMaxEvents) { ++dropped; overflow = true; return; }
    rows.push_back(row);
  }
  void Flush(const char* reason) {
    std::lock_guard lock(mutex);
    if (sealed) return;
    sealed = true;
    if (path.empty()) return;
    // Publish only a complete closed artifact. Existing outputs are never overwritten.
    const std::filesystem::path target(path), partial(path + ".partial");
    std::error_code error;
    if (std::filesystem::exists(target, error) || error ||
        std::filesystem::exists(partial, error) || error) return;
    FILE* f = std::fopen(partial.string().c_str(), "w");
    if (!f) return;
    std::fprintf(f, "#role=%s reason=%s limit=%u skip=%u rows=%zu dropped=%llu overflow=%u\n",
        role.c_str(), reason, Limit(), Skip(), rows.size(), (unsigned long long)dropped, unsigned(overflow));
    std::fprintf(f, "#clock steady_before=%llu epoch_ns=%llu steady_after=%llu\n",
        (unsigned long long)steady_before, (unsigned long long)epoch_ns, (unsigned long long)steady_after);
    std::fputs("ns,stage,status,id,sequence,frame,submission,a,b,m4_capture_ns,m4_captured,m4_reused,m4_lists,m4_failed,m4_operations,m4_packet_ns,m4_comparisons_omitted,ms,cpu_ms,gpu_wait_ms,guest_wait_ms,upload_ms,pipeline_ms,readback_wait_ms,cpu_per_frame\n", f);
    for (const Row& r : rows) {
      std::fprintf(f, "%llu,%u,%u,%u,%llu,%llu,%llu,%llu,%llu",
          (unsigned long long)r.ns, r.stage, r.status, r.id, (unsigned long long)r.sequence,
          (unsigned long long)r.frame, (unsigned long long)r.submission,
          (unsigned long long)r.a, (unsigned long long)r.b);
      for (uint64_t v : r.scalars) std::fprintf(f, ",%llu", (unsigned long long)v);
      for (double v : r.cost) std::fprintf(f, ",%.9f", v);
      std::fputc('\n', f);
    }
    std::fprintf(f, "#sealed role=%s reason=%s rows=%zu dropped=%llu overflow=%u scope=recorder-not-presentation\n",
        role.c_str(), reason, rows.size(), (unsigned long long)dropped, unsigned(overflow));
    const bool wrote = std::ferror(f) == 0;
    const bool closed = std::fclose(f) == 0;
    if (wrote && closed) std::filesystem::rename(partial, target, error);
  }
  std::mutex mutex;
  std::string role, path;
  std::vector<Row> rows;
  bool sealed = false, overflow = false;
  uint64_t dropped = 0, after_seal = 0, host_seen = 0;
  uint64_t steady_before = 0, epoch_ns = 0, steady_after = 0;
  uint64_t first_tagged_decode = 0;
  Sequence decoder;
  Scalars previous{};
};
inline State& Get(const char* role) { static State state(role); return state; }
inline void Add(const char* role, Stage stage, Receipt receipt = {}, uint64_t frame = 0,
                uint64_t submission = 0, uint64_t a = 0, uint64_t b = 0,
                Scalars scalars = {}, std::array<double, 8> cost = {}, uint64_t observed_ns = 0) {
  if (!Enabled()) return;
  Get(role).Add(Row{observed_ns, stage, receipt.status, receipt.id, receipt.sequence,
                    frame, submission, a, b, scalars, cost});
}
struct RecorderContext { Receipt receipt{}; Closure closure{}; };
inline RecorderContext& RecorderCurrent() { static thread_local RecorderContext current; return current; }
struct HostInvocation {
  uint32_t packet = 0;
  Receipt receipt{};
  bool invalid = false, inside_sdk = false, authored = false;
};
inline HostInvocation*& Current() { static thread_local HostInvocation* ptr = nullptr; return ptr; }
class HostScope {
 public:
  HostScope(uint32_t packet, bool known_caller) {
    if (!Enabled()) return;
    previous_ = Current();
    if (previous_) previous_->invalid = true;
    call_.packet = packet;
    call_.invalid = previous_ || !known_caller || !packet;
    Current() = &call_;
  }
  ~HostScope() {
    if (!Enabled()) return;
    if (call_.receipt.id) {
      auto r = call_.receipt;
      if (call_.invalid || !call_.authored) r.status = kFailed;
      Add("host", kHostExit, r);
      if (r.id == Limit()) Get("host").Flush("host-limit");
    }
    Current() = previous_;
  }
 private:
  HostInvocation call_{};
  HostInvocation* previous_ = nullptr;
};
inline void Accepted(uint64_t ordinal, uint64_t sample_row, uint64_t now_ns, double ms) {
  auto* call = Current();
  if (!call || call->invalid || ordinal <= Skip() || ordinal - Skip() > Limit()) return;
  if (call->receipt.id) { call->invalid = true; return; }
  // Called under benchmark's existing samples_mutex. Reject thread changes,
  // restarted epochs or unexpected accepted ordinals for this bounded run.
  static const auto owner = std::this_thread::get_id();
  static uint64_t last_ordinal = 0;
  static bool invalid_sequence = false;
  if (owner != std::this_thread::get_id() || ordinal != (last_ordinal ? last_ordinal + 1 : Skip() + 1))
    invalid_sequence = true;
  last_ordinal = ordinal;
  if (invalid_sequence) { call->invalid = true; return; }
  call->receipt = {uint32_t(ordinal - Skip()), ordinal, kOk};
  Add("host", kHostEntry, call->receipt, 0, 0, sample_row, ordinal, {}, {ms}, now_ns);
}
inline void HostEvent(Stage stage, Status status = kOk) {
  auto* call = Current();
  if (!call || !call->receipt.id) return;
  auto r = call->receipt;
  r.status = call->invalid ? kFailed : status;
  Add("host", stage, r);
}
}  // namespace fh1_swap_trace
