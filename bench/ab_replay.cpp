// ab_replay.cpp - A/B replay benchmark of order books.
//
// The book is chosen by name at runtime from the catalog (src/book/catalog.hpp;
// `abReplay --list` shows them). Every book replays the same dataset with the same
// measurement code. Order ids are the dataset's: the venue's order references for real
// data (an exchange-wide sequence, so each book sees a sparse subset), the generator's
// sequence for synthetic data. Pinning is left
// to the launcher (bench / ab_orderbook.sh) unless --cpu is given.
//
//   abReplay --list
//     the book names, with what each is made of
//
//   abReplay <dataset.bin> <book> [--out PREFIX] [--warmup N] [--cpu N] [--no-mlock]
//                                 [--timer pmc|none]
//     writes PREFIX_ADD.u32, PREFIX_CANCEL.u32, PREFIX_MATCH.u32 (uint32 core cycles per
//     operation, little endian, timer read overhead subtracted) and PREFIX.meta (key=value)
//     The .meta also holds, per operation type, instructions per op and IPC (all ops, and
//     the slowest 1%), and the core clock measured around the timed pass (core_ghz), which
//     turns cycles into an ns estimate.
//
//   --timer pmc  (default) core cycle and retired-instruction counters read with rdpmc:
//                1-cycle resolution. Results stay in cycles: a cycle is the unit the code
//                is actually executed in, and cycles compare across runs as long as
//                nothing but the core clock changes. Counts kernel cycles too when
//                perf_event_paranoid <= 1, otherwise user cycles only (interrupt time
//                inside an op is then not seen).
//   --timer none no per-operation timing: for `perf record`, so the profile shows only
//                order book code. Prints the wall time per replay pass; writes no
//                latency files.
//
//   abReplay <dataset.bin> --verify [BOOK...]
//     replays each book (default: all) in lockstep with the reference book (a slow,
//     obviously correct one: src/book/reference_book.hpp) and stops at the first event
//     whose outcome differs
//
//   abReplay <file.events> <book> --real [--mode book|match] [--check-every N] ...
//     real market data from scripts/mbo_to_events.py, checked against the feed
//
// MATCH latencies are recorded only for matches that filled something (same rule as
// marketSimulation); every book sees exactly the same events, so the sets are identical.
#include <algorithm>
#include <bit>
#include <cmath>
#include <array>
#include <optional>
#include <unordered_map>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <format>
#include <fstream>
#include <immintrin.h>
#include <memory>
#include <print>
#include <sched.h>
#include <string>
#include <string_view>
#include <type_traits>
#include <linux/perf_event.h>
#include <numeric>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <utility>
#include <vector>
#include <x86intrin.h>

#include "book/catalog.hpp"
#include "book/reference_book.hpp"
#include "real_event.hpp"
#include "simulation_event.hpp"

using stockex::benchmarks::EventType;
using stockex::benchmarks::SimulationEvent;

namespace {

// ---------------------------------------------------------------- books
// What the level-walk report needs to know about a book's level structure.
struct LevelInfo {
  bool stats;       // the book records what each add did (lastAddStats)
  bool walk;        // new levels walk the level list (no index)
  std::size_t hint; // index: levels the short walk looks at before searching
  bool ladder;      // index: price ladder
};

template <class Book> constexpr auto levelInfo() -> LevelInfo {
  using L = typename Book::LevelPolicy;
  return {Book::StatsType::kEnabled, !L::kIndexed, L::kHint, L::kLadder};
}

/// Calls f.template operator()<Book>() for the catalog book called `name`. False if
/// there is no such book.
template <class F> auto withBook(std::string_view name, F &&f) -> bool {
  return stockex::book::catalog::with(name, f);
}

auto listBooks() -> void {
  stockex::book::catalog::forEach([]<class Book>(std::string_view name) {
    std::println("{:<30} {}", name, stockex::book::catalog::describe<Book>());
  });
}

// ---------------------------------------------------------------- timing
// A timer is a class with static start(), stop() and diff(); replay is a template over
// it, so the hot path has no runtime switch.
// Core cycle and retired-instruction counters, read directly from user space with rdpmc.
uint32_t gPmcIndex = 0;       // hardware counter number of the cycle counter
uint64_t gPmcMask = ~0ull;    // counter width mask (48 bits on Zen)
uint32_t gInsIndex = 0;       // hardware counter number of the instruction counter
uint64_t gInsMask = ~0ull;

struct PmcReading {
  uint64_t cycles;
  uint64_t instructions;
};

// The cycle reads sit innermost (instructions read first at start, last at stop), so
// the extra instruction read stays outside the timed cycles; the instructions the
// reads themselves retire are constant and subtracted like the cycle overhead.
struct PmcTimer {
  using Reading = PmcReading;
  static auto start() noexcept -> Reading {
    _mm_lfence();
    const uint64_t i = __rdpmc(static_cast<int>(gInsIndex));
    const uint64_t c = __rdpmc(static_cast<int>(gPmcIndex));
    _mm_lfence();
    return {c, i};
  }
  static auto stop() noexcept -> Reading {
    _mm_lfence();
    const uint64_t c = __rdpmc(static_cast<int>(gPmcIndex));
    const uint64_t i = __rdpmc(static_cast<int>(gInsIndex));
    _mm_lfence();
    return {c, i};
  }
  static auto diff(Reading a, Reading b) noexcept -> uint64_t { return (b.cycles - a.cycles) & gPmcMask; }
  static auto instructions(Reading a, Reading b) noexcept -> uint64_t {
    return (b.instructions - a.instructions) & gInsMask;
  }
  static auto cycleCount() noexcept -> uint64_t {
    _mm_lfence();
    const uint64_t c = __rdpmc(static_cast<int>(gPmcIndex));
    _mm_lfence();
    return c;
  }
};

// No timing at all: every call folds away, the replay runs only order book code.
struct NullTimer {
  using Reading = uint64_t;
  static auto start() noexcept -> Reading { return 0; }
  static auto stop() noexcept -> Reading { return 0; }
  static auto diff(Reading, Reading) noexcept -> uint64_t { return 0; }
  static auto instructions(Reading, Reading) noexcept -> uint64_t { return 0; }
};

struct PmcSetup {
  int fd{-1};
  perf_event_mmap_page *page{nullptr};     // cycles
  int insFd{-1};
  perf_event_mmap_page *insPage{nullptr};  // instructions
  bool kernel{false};
  std::string error;
  // Both counters must keep their hardware slot for the whole run.
  [[nodiscard]] auto slots() const noexcept -> std::pair<uint32_t, uint32_t> {
    return {page->index, insPage->index};
  }
};

// CLOCK_MONOTONIC_RAW in integer nanoseconds (not slewed by NTP).
auto monoRawNs() noexcept -> int64_t {
  timespec ts{};
  clock_gettime(CLOCK_MONOTONIC_RAW, &ts);
  return static_cast<int64_t>(ts.tv_sec) * 1'000'000'000 + ts.tv_nsec;
}

auto counterMask(const perf_event_mmap_page *p) noexcept -> uint64_t {
  return p->pmc_width ? (p->pmc_width >= 64 ? ~0ull : (1ull << p->pmc_width) - 1) : ~0ull;
}

// Opens a cycles counter and a retired-instructions counter (one group, so they are
// always scheduled together) on this thread and enables rdpmc on them. Tries to count
// kernel cycles too (needs perf_event_paranoid <= 1), else user cycles only.
auto openPmc() -> PmcSetup {
  PmcSetup s;
  for (const bool kernel : {true, false}) {
    perf_event_attr a{};
    a.type = PERF_TYPE_HARDWARE;
    a.size = sizeof(a);
    a.config = PERF_COUNT_HW_CPU_CYCLES;
    a.exclude_kernel = kernel ? 0 : 1;
    a.exclude_hv = 1;
    a.pinned = 1;  // never multiplexed away: the counter index stays valid
    s.fd = static_cast<int>(syscall(SYS_perf_event_open, &a, 0, -1, -1, 0));
    if (s.fd >= 0) {
      s.kernel = kernel;
      break;
    }
  }
  if (s.fd < 0) {
    const int err = errno;
    s.error = std::format("perf_event_open failed: {} ({})", std::strerror(err),
                          err == ENOENT || err == EOPNOTSUPP ? "no hardware cycle counter: virtual machine?"
                                                             : "check kernel.perf_event_paranoid");
    return s;
  }
  void *p = mmap(nullptr, static_cast<std::size_t>(sysconf(_SC_PAGESIZE)), PROT_READ,
                 MAP_SHARED, s.fd, 0);
  if (p == MAP_FAILED) {
    s.error = std::format("mmap of the perf page failed: {}", std::strerror(errno));
    return s;
  }
  s.page = static_cast<perf_event_mmap_page *>(p);
  if (!s.page->cap_user_rdpmc || s.page->index == 0) {
    s.error = "rdpmc not allowed (check /sys/bus/event_source/devices/cpu/rdpmc, should be 1 or 2)";
    return s;
  }
  gPmcIndex = s.page->index - 1;
  gPmcMask = counterMask(s.page);

  perf_event_attr a{};
  a.type = PERF_TYPE_HARDWARE;
  a.size = sizeof(a);
  a.config = PERF_COUNT_HW_INSTRUCTIONS;
  a.exclude_kernel = s.kernel ? 0 : 1;
  a.exclude_hv = 1;
  s.insFd = static_cast<int>(syscall(SYS_perf_event_open, &a, 0, -1, s.fd, 0));  // in the cycles group
  if (s.insFd < 0) {
    s.error = std::format("instructions counter unavailable: {}", std::strerror(errno));
    return s;
  }
  void *q = mmap(nullptr, static_cast<std::size_t>(sysconf(_SC_PAGESIZE)), PROT_READ,
                 MAP_SHARED, s.insFd, 0);
  if (q == MAP_FAILED) {
    s.error = std::format("mmap of the instructions perf page failed: {}", std::strerror(errno));
    return s;
  }
  s.insPage = static_cast<perf_event_mmap_page *>(q);
  if (!s.insPage->cap_user_rdpmc || s.insPage->index == 0) {
    s.error = "rdpmc not allowed on the instructions counter (not enough free counters? nmi_watchdog?)";
    return s;
  }
  gInsIndex = s.insPage->index - 1;
  gInsMask = counterMask(s.insPage);
  return s;
}

// Core clock in GHz: cycle counter against CLOCK_MONOTONIC_RAW over a 100 ms spin.
// Pure user-space code, so it is right even when the counter excludes the kernel.
// With bench-mode the clock is fixed, so this is also the clock of the timed pass.
auto measureCoreGhz() noexcept -> double {
  const int64_t t0 = monoRawNs();
  const uint64_t c0 = PmcTimer::cycleCount();
  int64_t t1 = t0;
  while (t1 - t0 < 100'000'000)
    t1 = monoRawNs();
  const uint64_t c1 = PmcTimer::cycleCount();
  return static_cast<double>((c1 - c0) & gPmcMask) / static_cast<double>(t1 - t0);
}

// Resolution: the gcd of many back-to-back read deltas. Should be 1 for the cycle
// counter; recorded so the statistics know what one tick is.
template <class Timer> auto measureResolution() noexcept -> uint64_t {
  uint64_t g = 0;
  auto prev = Timer::start();
  for (int i = 0; i < 20000; ++i) {
    const auto t = Timer::start();
    const uint64_t d = Timer::diff(prev, t);
    prev = t;
    if (d)
      g = std::gcd(g, d);
  }
  return g ? g : 1;
}

// What an empty start/stop pair costs, subtracted from every sample: the minimum over
// many tries (cycles and instructions separately).
struct Overhead {
  uint64_t cycles{UINT64_MAX};
  uint64_t instructions{UINT64_MAX};
};
template <class Timer> auto measureOverhead() noexcept -> Overhead {
  Overhead o;
  for (int i = 0; i < 100000; ++i) {
    const auto a = Timer::start();
    const auto b = Timer::stop();
    o.cycles = std::min(o.cycles, Timer::diff(a, b));
    o.instructions = std::min(o.instructions, Timer::instructions(a, b));
  }
  return o;
}

// ---------------------------------------------------------------- outcome hashing
struct Fnv {
  uint64_t h{14695981039346656037ull};
  auto mix(uint64_t v) noexcept -> void {
    for (int i = 0; i < 8; ++i) {
      h ^= (v >> (i * 8)) & 0xff;
      h *= 1099511628211ull;
    }
  }
};

template <class Res> auto hashResult(const Res &r) noexcept -> uint64_t {
  Fnv f;
  f.mix(r.has_value() ? 1 : 0);
  if (!r.has_value())
    f.mix(static_cast<uint64_t>(std::to_underlying(r.error())));
  return f.h;
}

auto hashMatch(const stockex::book::MatchResult &m) noexcept -> uint64_t {
  Fnv f;
  f.mix(m.remaining_);
  f.mix(m.overflow_ ? 1 : 0);
  f.mix(m.fills_.size());
  for (const auto &x : m.fills_) {
    f.mix(x.orderId_);
    f.mix(static_cast<uint64_t>(x.price_));
    f.mix(x.quantity_);
    f.mix(x.remaining_);
  }
  return f.h;
}

// ---------------------------------------------------------------- dataset
auto loadEvents(const std::string &path) -> std::vector<SimulationEvent> {
  std::ifstream file(path, std::ios::binary | std::ios::ate);
  if (!file) {
    std::println(stderr, "cannot open dataset: {}", path);
    std::exit(1);
  }
  const auto size = static_cast<std::size_t>(file.tellg());
  if (size % sizeof(SimulationEvent) != 0) {
    std::println(stderr, "dataset size is not a multiple of SimulationEvent ({} bytes)",
                 sizeof(SimulationEvent));
    std::exit(1);
  }
  std::vector<SimulationEvent> events(size / sizeof(SimulationEvent));
  file.seekg(0, std::ios::beg);
  if (!file.read(reinterpret_cast<char *>(events.data()),
                 static_cast<std::streamsize>(size))) {
    std::println(stderr, "read error: {}", path);
    std::exit(1);
  }
  return events;
}

// ---------------------------------------------------------------- replay
struct Recorder {
  std::vector<uint64_t> add, cancel, match;            // cycles
  std::vector<uint32_t> addIns, cancelIns, matchIns;   // retired instructions
  std::size_t nAdd{}, nCancel{}, nMatch{};
};

auto clampIns(uint64_t v) noexcept -> uint32_t { return static_cast<uint32_t>(std::min<uint64_t>(v, UINT32_MAX)); }

struct ReplayStats {
  uint64_t checksum{14695981039346656037ull};
  std::size_t prefill{}, adds{}, cancels{}, matches{}, matchesNoFill{};
  std::size_t addFail{}, cancelFail{};
};

template <class Book, class Timer>
auto replayOn(Book &bookRef, const std::vector<SimulationEvent> &events, Recorder *rec) -> ReplayStats {
  Book *book = &bookRef;
  ReplayStats st;
  Fnv total;

  for (const auto &e : events) {
    switch (e.type) {
    case EventType::PREFILL: {
      auto r = book->addOrder(e.orderId, e.side, e.price, e.qty);
      ++st.prefill;
      if (!r.has_value())
        ++st.addFail;
      total.mix(hashResult(r));
      break;
    }
    case EventType::ADD: {
      const auto t0 = Timer::start();
      auto r = book->addOrder(e.orderId, e.side, e.price, e.qty);
      const auto t1 = Timer::stop();
      ++st.adds;
      if (r.has_value()) {
        if (rec) {
          rec->addIns[rec->nAdd] = clampIns(Timer::instructions(t0, t1));
          rec->add[rec->nAdd++] = Timer::diff(t0, t1);
        }
      } else {
        ++st.addFail;
      }
      total.mix(hashResult(r));
      break;
    }
    case EventType::CANCEL: {
      const auto t0 = Timer::start();
      auto r = book->removeOrder(e.orderId);
      const auto t1 = Timer::stop();
      ++st.cancels;
      if (r.has_value()) {
        if (rec) {
          rec->cancelIns[rec->nCancel] = clampIns(Timer::instructions(t0, t1));
          rec->cancel[rec->nCancel++] = Timer::diff(t0, t1);
        }
      } else {
        ++st.cancelFail;
      }
      total.mix(hashResult(r));
      break;
    }
    case EventType::MATCH: {
      const auto t0 = Timer::start();
      auto r = book->match(e.side, e.price, e.qty);
      const auto t1 = Timer::stop();
      ++st.matches;
      if (r.remaining_ != e.qty) {
        if (rec) {
          rec->matchIns[rec->nMatch] = clampIns(Timer::instructions(t0, t1));
          rec->match[rec->nMatch++] = Timer::diff(t0, t1);
        }
      } else {
        ++st.matchesNoFill;
      }
      total.mix(hashMatch(r));
      break;
    }
    }
  }
  st.checksum = total.h;
  return st;
}

template <class Book, class Timer>
auto replay(const std::vector<SimulationEvent> &events, Recorder *rec) -> ReplayStats {
  auto book = std::make_unique<Book>();
  return replayOn<Book, Timer>(*book, events, rec);
}

// ---------------------------------------------------------------- verify
auto describeMatch(const stockex::book::MatchResult &m) -> std::string {
  std::string s = std::format("remaining={} overflow={} fills={}", m.remaining_, m.overflow_, m.fills_.size());
  std::size_t shown = 0;
  for (const auto &x : m.fills_) {
    if (shown++ == 4) {
      s += " ...";
      break;
    }
    s += std::format(" [id={} px={} qty={} left={}]", x.orderId_, x.price_, x.quantity_, x.remaining_);
  }
  return s;
}

template <class Res> auto describeExpected(const Res &r) -> std::string {
  return r.has_value() ? "ok" : std::format("error={}", std::to_underlying(r.error()));
}

template <class Ref, class Book>
auto verifyPair(const std::vector<SimulationEvent> &events, std::string_view name) -> int {
  auto ref = std::make_unique<Ref>();
  auto book = std::make_unique<Book>();
  std::size_t fills = 0;

  for (std::size_t i = 0; i < events.size(); ++i) {
    const auto &e = events[i];
    std::string a, b;
    bool same = true;

    switch (e.type) {
    case EventType::PREFILL:
    case EventType::ADD: {
      auto r1 = ref->addOrder(e.orderId, e.side, e.price, e.qty);
      auto r2 = book->addOrder(e.orderId, e.side, e.price, e.qty);
      same = hashResult(r1) == hashResult(r2);
      if (!same) {
        a = describeExpected(r1);
        b = describeExpected(r2);
      }
      break;
    }
    case EventType::CANCEL: {
      auto r1 = ref->removeOrder(e.orderId);
      auto r2 = book->removeOrder(e.orderId);
      same = hashResult(r1) == hashResult(r2);
      if (!same) {
        a = describeExpected(r1);
        b = describeExpected(r2);
      }
      break;
    }
    case EventType::MATCH: {
      auto r1 = ref->match(e.side, e.price, e.qty);
      auto r2 = book->match(e.side, e.price, e.qty);
      fills += r2.fills_.size();
      same = hashMatch(r1) == hashMatch(r2);
      if (!same) {
        a = describeMatch(r1);
        b = describeMatch(r2);
      }
      break;
    }
    }

    if (!same) {
      std::println("MISMATCH at event {} (type {} side {} price {} qty {} orderId {})", i,
                   std::to_underlying(e.type), std::to_underlying(e.side), e.price, e.qty,
                   e.orderId);
      std::println("  reference: {}", a);
      std::println("  {}: {}", name, b);
      return 2;
    }
  }
  std::println("  {:<30} identical to the reference book ({} fills)", name, fills);
  return 0;
}

// Each named book (none: every book) against the reference book, in lockstep.
auto verify(const std::vector<SimulationEvent> &events, std::vector<std::string> names) -> int {
  if (names.empty()) {
    stockex::book::catalog::forEach([&]<class Book>(std::string_view n) { names.emplace_back(n); });
  }
  for (const auto &name : names) {
    int rc = 0;
    if (!withBook(name, [&]<class Book>() { rc = verifyPair<stockex::book::ReferenceBook, Book>(events, name); })) {
      std::println(stderr, "unknown book '{}' (abReplay --list shows the books)", name);
      return 1;
    }
    if (rc != 0)
      return rc;
  }
  std::println("verify OK: {} events, {} book{} produced the same outcomes as the reference book", events.size(), names.size(),
               names.size() == 1 ? "" : "s");
  return 0;
}

// ---------------------------------------------------------------- output
// Raw cycles, timer overhead subtracted, as little-endian uint32 (an op longer than
// 2^32 cycles, about a second, is clamped).
auto writeCycles(const std::string &path, const std::vector<uint64_t> &cycles, std::size_t n,
                 uint64_t overhead) -> bool {
  std::FILE *f = std::fopen(path.c_str(), "wb");
  if (!f) {
    std::println(stderr, "cannot write {}: {}", path, std::strerror(errno));
    return false;
  }
  std::vector<uint32_t> chunk(8192);
  std::size_t i = 0;
  while (i < n) {
    std::size_t k = 0;
    for (; k < chunk.size() && i < n; ++k, ++i) {
      const uint64_t c = cycles[i] > overhead ? cycles[i] - overhead : 0;
      chunk[k] = static_cast<uint32_t>(std::min<uint64_t>(c, UINT32_MAX));
    }
    std::fwrite(chunk.data(), sizeof(uint32_t), k, f);
  }
  std::fclose(f);
  return true;
}

struct Summary {
  double p50{}, p99{}, p999{}, max{}, mean{};
};

auto summarize(const std::vector<uint64_t> &cycles, std::size_t n, uint64_t overhead) -> Summary {
  if (n == 0)
    return {};
  std::vector<double> v(n);
  double sum = 0;
  for (std::size_t i = 0; i < n; ++i) {
    const uint64_t c = cycles[i] > overhead ? cycles[i] - overhead : 0;
    v[i] = static_cast<double>(c);
    sum += v[i];
  }
  std::ranges::sort(v);
  auto at = [&](double q) { return v[std::min(n - 1, static_cast<std::size_t>(q * static_cast<double>(n)))]; };
  return {at(0.50), at(0.99), at(0.999), v.back(), sum / static_cast<double>(n)};
}

// Instructions per op and IPC (instructions / cycles), over all ops of a type and over
// its slowest 1% (ops at or above its p99 in cycles). Low IPC in the slowest 1% with
// about the usual instruction count means stalls (cache misses, mispredicts); a high
// instruction count there means the slow ops simply do more work (a long walk).
struct IpcStats {
  double insMean{}, ipc{}, insSlow{}, ipcSlow{};
};

auto ipcStats(const std::vector<uint64_t> &cycles, const std::vector<uint32_t> &ins, std::size_t n,
              const Overhead &ov) -> IpcStats {
  if (n == 0)
    return {};
  auto cyc = [&](std::size_t i) { return cycles[i] > ov.cycles ? cycles[i] - ov.cycles : 0; };
  auto ret = [&](std::size_t i) { return ins[i] > ov.instructions ? ins[i] - ov.instructions : 0; };
  std::vector<uint64_t> sorted(n);
  for (std::size_t i = 0; i < n; ++i)
    sorted[i] = cyc(i);
  const std::size_t k = std::min(n - 1, static_cast<std::size_t>(0.99 * static_cast<double>(n)));
  std::ranges::nth_element(sorted, sorted.begin() + static_cast<std::ptrdiff_t>(k));
  const uint64_t slow = sorted[k];
  double c = 0, i = 0, cs = 0, is = 0, ns = 0;
  for (std::size_t j = 0; j < n; ++j) {
    const auto cj = static_cast<double>(cyc(j));
    const auto ij = static_cast<double>(ret(j));
    c += cj;
    i += ij;
    if (cyc(j) >= slow) {
      cs += cj;
      is += ij;
      ++ns;
    }
  }
  return {i / static_cast<double>(n), c > 0 ? i / c : 0, ns > 0 ? is / ns : 0, cs > 0 ? is / cs : 0};
}

auto writeIpcMeta(std::FILE *m, std::string_view op, const IpcStats &s) -> void {
  std::println(m, "ins_mean.{}={:.3f}", op, s.insMean);
  std::println(m, "ins_slow1.{}={:.3f}", op, s.insSlow);
  std::println(m, "ipc.{}={:.5f}", op, s.ipc);
  std::println(m, "ipc_slow1.{}={:.5f}", op, s.ipcSlow);
}

auto writeClockMeta(std::FILE *m, double before, double after, const Overhead &ov) -> void {
  std::println(m, "core_ghz={:.6f}", (before + after) / 2);
  std::println(m, "core_ghz_before={:.6f}", before);
  std::println(m, "core_ghz_after={:.6f}", after);
  std::println(m, "overhead_instructions={}", ov.instructions);
}

auto printOp(std::string_view op, std::size_t n, const Summary &s, const IpcStats &p, double ghz) -> void {
  std::println("  {:<6} n={:<9} mean={:8.1f}  p50={:6.0f}  p99={:7.0f}  p99.9={:8.0f}  max={:10.0f} cycles"
               " (mean ~{:.1f} ns) | {:.0f} ins/op, IPC {:.2f} | slowest 1%: {:.0f} ins, IPC {:.2f}",
               op, n, s.mean, s.p50, s.p99, s.p999, s.max, s.mean / ghz, p.insMean, p.ipc, p.insSlow, p.ipcSlow);
}

auto clockWarning(double before, double after) -> void {
  if (std::abs(after / before - 1) > 0.002)
    std::println(stderr, "warning: core clock moved during the run ({:.4f} -> {:.4f} GHz): is bench-mode on?",
                 before, after);
}

// ======================================================================== real data
// Replay of real market data converted by scripts/mbo_to_events.py.
using stockex::benchmarks::RealEvent;
using stockex::benchmarks::RealEventFileHeader;
using stockex::benchmarks::RealEventType;

auto loadRealEvents(const std::string &path) -> std::vector<RealEvent> {
  std::ifstream file(path, std::ios::binary);
  if (!file) {
    std::println(stderr, "cannot open {}", path);
    std::exit(1);
  }
  RealEventFileHeader h{};
  file.read(reinterpret_cast<char *>(&h), sizeof(h));
  if (!file || std::string_view(h.magic, 8) != "STKXEV01" || h.version != 1 ||
      h.recordSize != sizeof(RealEvent)) {
    std::println(stderr, "{} is not a stockex real event file (make one with scripts/mbo_to_events.py)", path);
    std::exit(1);
  }
  std::vector<RealEvent> events(h.count);
  file.read(reinterpret_cast<char *>(events.data()),
            static_cast<std::streamsize>(h.count * sizeof(RealEvent)));
  if (!file) {
    std::println(stderr, "{} is truncated", path);
    std::exit(1);
  }
  return events;
}

enum RealOp : std::size_t { kAdd, kCancel, kReduce, kExec, kMatch, kRealOps };
constexpr std::array<const char *, kRealOps> kRealOpName{"ADD", "CANCEL", "REDUCE", "EXEC", "MATCH"};

struct RealRecorder {
  std::array<std::vector<uint64_t>, kRealOps> cycles;
  std::array<std::vector<uint32_t>, kRealOps> ins;  // retired instructions per op
  std::array<std::size_t, kRealOps> n{};
  std::vector<uint8_t> addBucket;  // books with level stats: walk bucket of each timed ADD
  std::vector<uint8_t> addNear;    // ... and the bucket of the walk from the nearer end
};

// Books with level stats: ADDs grouped by how many price levels the book
// walked to insert a new level.
constexpr std::size_t kWalkBuckets = 7;
[[maybe_unused]] constexpr std::array<const char *, kWalkBuckets> kWalkBucketName{
    "joins an existing level", "new level, 0 walked", "new level, 1-9", "new level, 10-99",
    "new level, 100-999", "new level, 1000-9999", "new level, 10000+"};
[[maybe_unused]] constexpr auto walkBucket(bool newLevel, uint32_t walked) noexcept -> uint8_t {
  if (!newLevel)
    return 0;
  if (walked == 0)
    return 1;
  uint8_t b = 2;
  for (uint32_t limit = 10; walked >= limit && b < kWalkBuckets - 1; limit *= 10)
    ++b;
  return b;
}

struct RealStats {
  uint64_t checksum{};
  std::array<std::size_t, kRealOps> ops{};
  std::size_t snapshotAdds{}, clears{}, auctionExecs{}, nonfifoExecs{}, matchedExecs{}, checks{}, maxLive{};
  std::array<std::size_t, kWalkBuckets> walkCount{};  // books with level stats
  std::array<std::size_t, kWalkBuckets> nearCount{};  // walk if it started from the nearer end
  std::size_t longWalks{}, longToUnder10{}, longToUnder100{};  // walks of 100+ from the best
  uint32_t maxWalk{}, maxSideLevels{}, maxNear{};
  std::size_t newLevels{}, hintHits{};  // indexed levels: new levels placed by the hint walk
  std::size_t offGrid{};                // ladder: new levels off the tick grid
  // Order lifetimes in ids: how many ids the venue issued (all instruments) between an
  // order's add and its removal (cancel, full execution, full fill); orders still live
  // at the end are counted to there. ageLog2[b]: lifetimes with bit_width == b.
  std::array<std::size_t, 65> ageLog2{};
  uint64_t minRef{UINT64_MAX}, maxRef{}, maxAge{};
  std::size_t agedAdds{};  // adds after the snapshot (the orders the ages describe)
  std::string error;  // empty: the engine followed the feed exactly
};

// What the feed says each live order is (keyed by its venue reference, which is also
// its id in the book); the engine is checked against it.
struct ExpectedOrder {
  stockex::models::Price price;
  stockex::models::Quantity qty;
  stockex::models::Side side;
};
using LiveOrders = std::unordered_map<uint64_t, ExpectedOrder>;

template <class Book>
auto checkBook(const Book &book, const LiveOrders &live, std::size_t at) -> std::string {
  using stockex::models::Side;
  std::optional<stockex::models::Price> bid, ask;
  for (const auto &[venue, e] : live) {
    const auto view = book.lookupOrder(venue);
    if (!view)
      return std::format("check after event {}: order {} is missing", at, venue);
    if (view->price_ != e.price || view->qty_ != e.qty || view->side_ != e.side)
      return std::format("check after event {}: venue order {}: engine has price {} qty {} side {}, feed says {} {} {}",
                         at, venue, view->price_, view->qty_, std::to_underlying(view->side_), e.price, e.qty,
                         std::to_underlying(e.side));
    auto &best = e.side == Side::BUY ? bid : ask;
    if (!best || (e.side == Side::BUY ? e.price > *best : e.price < *best))
      best = e.price;
  }
  if (book.bestPrice(Side::BUY) != bid || book.bestPrice(Side::SELL) != ask)
    return std::format("check after event {}: engine best bid/ask {}/{}, feed {}/{}", at,
                       book.bestPrice(Side::BUY).value_or(-1), book.bestPrice(Side::SELL).value_or(-1),
                       bid.value_or(-1), ask.value_or(-1));
  return {};
}

template <class Book, class Timer>
auto replayReal(const std::vector<RealEvent> &ev, bool matchMode, RealRecorder *rec,
                std::size_t checkEvery) -> RealStats {
  using stockex::models::Side;
  auto book = std::make_unique<Book>();
  LiveOrders live;
  live.reserve(4'000'000);
  RealStats st;
  Fnv total;
  std::size_t nextCheck = checkEvery ? checkEvery : SIZE_MAX;

  auto fail = [&](std::size_t i, std::string msg) {
    st.error = std::format("event {} (ts {}, type {}): {}", i, ev[i].ts, std::to_underlying(ev[i].type), msg);
  };
  auto record = [&](RealOp op, typename Timer::Reading t0, typename Timer::Reading t1) {
    ++st.ops[op];
    if (rec) {
      rec->ins[op][rec->n[op]] = clampIns(Timer::instructions(t0, t1));
      rec->cycles[op][rec->n[op]++] = Timer::diff(t0, t1);
    }
  };
  auto sideOf = [](uint8_t s) { return s == 1 ? Side::BUY : Side::SELL; };
  auto ended = [&](uint64_t ref) {  // an order left the book: record its lifetime in ids
    const uint64_t age = st.maxRef > ref ? st.maxRef - ref : 0;
    ++st.ageLog2[std::bit_width(age)];
    st.maxAge = std::max(st.maxAge, age);
  };

  for (std::size_t i = 0; i < ev.size(); ++i) {
    const RealEvent &e = ev[i];
    switch (e.type) {
    case RealEventType::CLEAR:
      for (const auto &[venue, x] : live)
        (void)book->removeOrder(venue);
      live.clear();
      ++st.clears;
      break;

    case RealEventType::ADD: {
      if (live.contains(e.ref)) {
        fail(i, "add of an order id that is already live");
        return st;
      }
      const auto t0 = Timer::start();
      auto r = book->addOrder(e.ref, sideOf(e.side), e.price, e.qty);
      const auto t1 = Timer::stop();
      if (!r) {
        fail(i, std::format("addOrder failed with error {} (raise the book's limits?)",
                            std::to_underlying(r.error())));
        return st;
      }
      live.emplace(e.ref, ExpectedOrder{e.price, e.qty, sideOf(e.side)});
      st.maxRef = std::max(st.maxRef, e.ref);
      st.minRef = std::min(st.minRef, e.ref);
      if (e.flags & stockex::benchmarks::REAL_FLAG_SNAPSHOT) {
        ++st.snapshotAdds;
      } else {
        ++st.agedAdds;
        if constexpr (levelInfo<Book>().stats) {
        const auto &ls = book->lastAddStats();
        const uint8_t bucket = walkBucket(ls.newLevel, ls.walked);
        // From the worst end the walk passes the levels worse than the new one.
        const uint32_t worse = ls.sideLevels - std::min(ls.better, ls.sideLevels);
        const uint32_t near = std::min(ls.walked, worse);
        const uint8_t nearBucket = walkBucket(ls.newLevel, near);
        ++st.walkCount[bucket];
        ++st.nearCount[nearBucket];
        if (ls.newLevel && ls.walked >= 100) {
          ++st.longWalks;
          st.longToUnder10 += near < 10;
          st.longToUnder100 += near < 100;
        }
        st.maxWalk = std::max(st.maxWalk, ls.walked);
        st.maxNear = std::max(st.maxNear, ls.newLevel ? near : 0u);
        st.maxSideLevels = std::max(st.maxSideLevels, ls.sideLevels);
        if (ls.newLevel) {
          ++st.newLevels;
          st.hintHits += ls.hinted;
          st.offGrid += ls.offGrid;
        }
        if (rec) {
          rec->addBucket[rec->n[kAdd]] = bucket;
          rec->addNear[rec->n[kAdd]] = nearBucket;
        }
        }
        record(kAdd, t0, t1);
      }
      total.mix(e.ref);
      break;
    }

    case RealEventType::CANCEL:
    case RealEventType::REDUCE:
    case RealEventType::EXEC: {
      auto it = live.find(e.ref);
      if (it == live.end()) {
        fail(i, std::format("venue order {} is not live", e.ref));
        return st;
      }
      ExpectedOrder &x = it->second;
      const bool full = e.qty >= x.qty;
      if ((e.type == RealEventType::CANCEL && !full) || (e.type == RealEventType::REDUCE && full)) {
        fail(i, std::format("size {} does not fit the order's remaining {}", e.qty, x.qty));
        return st;
      }
      const auto t0 = Timer::start();
      auto r = full ? book->removeOrder(e.ref) : book->reduceOrder(e.ref, e.qty);
      const auto t1 = Timer::stop();
      if (!r) {
        fail(i, std::format("engine refused it (error {})", std::to_underlying(r.error())));
        return st;
      }
      if (full) {
        live.erase(it);
        ended(e.ref);
      } else {
        x.qty -= e.qty;
      }
      if (e.flags & stockex::benchmarks::REAL_FLAG_AUCTION)
        ++st.auctionExecs;
      if (e.flags & stockex::benchmarks::REAL_FLAG_NONFIFO)
        ++st.nonfifoExecs;
      record(e.type == RealEventType::CANCEL ? kCancel : e.type == RealEventType::REDUCE ? kReduce : kExec,
             t0, t1);
      total.mix(full ? 1 : 2);
      break;
    }

    case RealEventType::MATCH: {
      if (!matchMode)
        break;  // book mode: the EXEC records that follow are applied as reported
      const std::size_t n = e.ref;
      if (i + n >= ev.size()) {
        fail(i, "MATCH runs past the end of the file");
        return st;
      }
      const auto t0 = Timer::start();
      const auto m = book->match(sideOf(e.side), e.price, e.qty);
      const auto t1 = Timer::stop();
      record(kMatch, t0, t1);
      total.mix(hashMatch(m));

      // The engine must fill exactly the orders Nasdaq filled, in the same order.
      bool same = m.fills_.size() == n && m.remaining_ == 0;
      for (std::size_t k = 0; same && k < n; ++k) {
        const RealEvent &x = ev[i + 1 + k];
        same = x.type == RealEventType::EXEC && live.contains(x.ref) && m.fills_[k].orderId_ == x.ref &&
               m.fills_[k].quantity_ == x.qty;
      }
      if (!same) {
        std::string msg = std::format("fills differ from the exchange: {} {} @ {} for {}\n  exchange:",
                                      e.side == 1 ? "BUY" : "SELL", e.qty, e.price, n);
        for (std::size_t k = 0; k < std::min<std::size_t>(n, 8); ++k)
          msg += std::format(" [order {} qty {}]", ev[i + 1 + k].ref, ev[i + 1 + k].qty);
        msg += std::format("\n  engine:   ({} fills, {} left)", m.fills_.size(), m.remaining_);
        for (std::size_t k = 0; k < std::min<std::size_t>(m.fills_.size(), 8); ++k)
          msg += std::format(" [order {} qty {} @ {}]", m.fills_[k].orderId_, m.fills_[k].quantity_,
                             m.fills_[k].price_);
        fail(i, msg);
        return st;
      }
      for (std::size_t k = 0; k < n; ++k) {
        const RealEvent &x = ev[i + 1 + k];
        auto it = live.find(x.ref);
        if (x.qty >= it->second.qty) {
          live.erase(it);
          ended(x.ref);
        } else {
          it->second.qty -= x.qty;
        }
      }
      st.matchedExecs += n;
      i += n;
      break;
    }
    }

    if (live.size() > st.maxLive)
      st.maxLive = live.size();
    if (i + 1 >= nextCheck) {
      if (auto err = checkBook(*book, live, i); !err.empty()) {
        st.error = err;
        return st;
      }
      ++st.checks;
      nextCheck += checkEvery;
    }
  }
  if (auto err = checkBook(*book, live, ev.size()); !err.empty()) {
    st.error = err;
    return st;
  }
  ++st.checks;
  for (const auto &[venue, x] : live)  // still live at the end: lifetime so far
    ended(venue);
  st.checksum = total.h;
  return st;
}

// How long orders live, counted in ids the venue issued meanwhile (every instrument
// shares the sequence). Decides how a book could index orders by id: a direct table
// of W slots indexed by id modulo W only works if few orders outlive W ids.
auto printAgeReport(const RealStats &st, std::FILE *meta, bool print) -> void {
  std::size_t n = 0;
  for (auto c : st.ageLog2)
    n += c;
  if (n == 0 || st.maxRef < st.minRef)
    return;
  auto below = [&](double q) {  // smallest power of two that q of the lifetimes are under
    const auto want = static_cast<std::size_t>(std::ceil(q * static_cast<double>(n)));
    std::size_t cum = 0;
    for (std::size_t b = 0; b < st.ageLog2.size(); ++b)
      if ((cum += st.ageLog2[b]) >= want)
        return b;
    return st.ageLog2.size() - 1;
  };
  auto over = [&](std::size_t k) {  // share of lifetimes >= 2^k
    std::size_t c = 0;
    for (std::size_t b = k + 1; b < st.ageLog2.size(); ++b)
      c += st.ageLog2[b];
    return 100.0 * static_cast<double>(c) / static_cast<double>(n);
  };
  const double span = static_cast<double>(st.maxRef - st.minRef);
  if (print) {
  std::println("  order ids: {} orders over {:.0f} venue ids, one id in {:.1f} is this book's",
               n, span, span / static_cast<double>(std::max<std::size_t>(n, 1)));
  std::println("  order lifetime in venue ids issued meanwhile: p50 < 2^{}, p90 < 2^{}, p99 < 2^{}, "
               "p99.9 < 2^{}, max {}",
               below(0.5), below(0.9), below(0.99), below(0.999), st.maxAge);
  std::println("  orders living 2^16+ ids: {:.3f}%, 2^20+: {:.3f}%, 2^22+: {:.3f}%, 2^24+: {:.3f}%", over(16),
               over(20), over(22), over(24));
  }
  if (meta) {
    std::println(meta, "order_id_span={:.0f}", span);
    std::println(meta, "order_age_p50_log2={}", below(0.5));
    std::println(meta, "order_age_p99_log2={}", below(0.99));
    std::println(meta, "order_age_p999_log2={}", below(0.999));
    std::println(meta, "order_age_max={}", st.maxAge);
    for (std::size_t k : {16, 20, 22, 24})
      std::println(meta, "order_age_over_2^{}_pct={:.4f}", k, over(k));
  }
}

// Prints how ADD latency depends on the level walk (books with level stats only).
auto printWalkReport(const RealStats &st, const RealRecorder *rec, uint64_t overhead, std::FILE *meta,
                     const LevelInfo &info) -> void {
  if (!info.stats)
    return;
  std::size_t adds = 0;
  for (auto c : st.walkCount)
    adds += c;
  if (adds == 0)
    return;
  if (!info.walk) {
    std::println("  level index: {} new levels, {:.1f}% placed by the hint walk (first {} levels), the rest by {}",
                 st.newLevels, st.newLevels ? 100.0 * static_cast<double>(st.hintHits) / static_cast<double>(st.newLevels) : 0.0,
                 info.hint, info.ladder ? "the ladder" : "a tree search");
    std::println("  (index book: \"walked\" below counts the levels the hint walk looked at)");
    if (info.ladder)
      std::println("  price ladder: {} new levels off the tick grid (in the fallback tree)", st.offGrid);
  }
  std::println("  ADD by price levels walked to insert a new level (max walk {}, max levels on one side {}):",
               st.maxWalk, st.maxSideLevels);
  std::println("    {:<26} {:>11} {:>7}{}", "", "adds", "share",
               rec ? "      p50      p99    p99.9     mean   share of ADD time (cycles)" : "");
  std::array<std::vector<uint64_t>, kWalkBuckets> byBucket;
  double totalCycles = 0;
  if (rec) {
    for (std::size_t i = 0; i < rec->n[kAdd]; ++i)
      byBucket[rec->addBucket[i]].push_back(rec->cycles[kAdd][i]);
    for (std::size_t i = 0; i < rec->n[kAdd]; ++i)
      totalCycles += static_cast<double>(rec->cycles[kAdd][i] > overhead ? rec->cycles[kAdd][i] - overhead : 0);
  }
  for (std::size_t b = 0; b < kWalkBuckets; ++b) {
    if (!st.walkCount[b])
      continue;
    const double share = 100.0 * static_cast<double>(st.walkCount[b]) / static_cast<double>(adds);
    std::string lat;
    if (rec && !byBucket[b].empty()) {
      const auto s = summarize(byBucket[b], byBucket[b].size(), overhead);
      lat = std::format(" {:8.1f} {:8.1f} {:8.1f} {:8.1f}   {:5.1f}%", s.p50, s.p99, s.p999, s.mean,
                        100.0 * s.mean * static_cast<double>(byBucket[b].size()) / totalCycles);
    }
    std::println("    {:<26} {:>11} {:6.2f}%{}", kWalkBucketName[b], st.walkCount[b], share, lat);
    if (meta)
      std::println(meta, "walk_{}={}", b, st.walkCount[b]);
  }

  if (info.walk) {  // only meaningful for the walk
  // The same adds, by the walk they would need starting from the nearer end of the
  // level list (best or worst). Latency columns are what those adds cost today.
  std::println("  ... the same adds by the walk from the NEARER end (best or worst), max {}; time = what they cost today:",
               st.maxNear);
  std::array<std::vector<uint64_t>, kWalkBuckets> byNear;
  if (rec)
    for (std::size_t i = 0; i < rec->n[kAdd]; ++i)
      byNear[rec->addNear[i]].push_back(rec->cycles[kAdd][i]);
  for (std::size_t b = 0; b < kWalkBuckets; ++b) {
    if (!st.nearCount[b])
      continue;
    const double share = 100.0 * static_cast<double>(st.nearCount[b]) / static_cast<double>(adds);
    std::string lat;
    if (rec && !byNear[b].empty()) {
      const auto s = summarize(byNear[b], byNear[b].size(), overhead);
      lat = std::format("   today: mean {:8.1f} cycles, {:5.1f}% of ADD time", s.mean,
                        100.0 * s.mean * static_cast<double>(byNear[b].size()) / totalCycles);
    }
    std::println("    {:<26} {:>11} {:6.2f}%{}", kWalkBucketName[b], st.nearCount[b], share, lat);
  }
  if (st.longWalks)
    std::println("  of the {} adds that walk 100+ levels from the best: {:.1f}% would walk < 10 and {:.1f}% < 100 "
                 "from the nearer end",
                 st.longWalks, 100.0 * static_cast<double>(st.longToUnder10) / static_cast<double>(st.longWalks),
                 100.0 * static_cast<double>(st.longToUnder100) / static_cast<double>(st.longWalks));
  }
}

template <class Book>
auto runReal(const std::string &path, const std::string &impl, const std::string &prefix, int warmup,
             const std::string &timer, bool matchMode, std::size_t checkEvery, bool locked) -> int {
  constexpr LevelInfo info = levelInfo<Book>();
  const auto events = loadRealEvents(path);
  const char *mode = matchMode ? "match" : "book";

  if (timer == "none") {
    RealStats st;
    int64_t ns = 0;
    for (int w = 0; w <= warmup; ++w) {
      const bool last = w == warmup;
      const int64_t t0 = monoRawNs();
      st = replayReal<Book, NullTimer>(events, matchMode, nullptr, last ? checkEvery : 0);
      ns = monoRawNs() - t0;
      if (!st.error.empty())
        break;
    }
    if (!st.error.empty()) {
      std::println(stderr, "{} ({} mode): the engine diverged from the feed\n  {}", impl, mode, st.error);
      return 2;
    }
    std::println("{} | {} events, {} mode | checksum {:#018x} | timer none | pass {:.1f} ms = {:.2f} ns/event "
                 "(includes book setup) | checks OK: {} | max live {} | matched execs {} | auction execs {} | non-FIFO execs {}",
                 impl, events.size(), mode, st.checksum, static_cast<double>(ns) / 1e6,
                 static_cast<double>(ns) / static_cast<double>(events.size()), st.checks, st.maxLive,
                 st.matchedExecs, st.auctionExecs, st.nonfifoExecs);
    printAgeReport(st, nullptr, true);
    printWalkReport(st, nullptr, 0, nullptr, info);
    return 0;
  }
  if (timer != "pmc") {
    std::println(stderr, "--timer must be pmc or none");
    return 1;
  }

  RealRecorder rec;
  std::array<std::size_t, kRealOps> cap{};
  for (const auto &e : events) {
    switch (e.type) {
    case RealEventType::ADD: ++cap[kAdd]; break;
    case RealEventType::CANCEL: ++cap[kCancel]; break;
    case RealEventType::REDUCE: ++cap[kReduce]; break;
    case RealEventType::EXEC: ++cap[kExec]; break;
    case RealEventType::MATCH: ++cap[kMatch]; break;
    case RealEventType::CLEAR: break;
    }
  }
  for (std::size_t k = 0; k < kRealOps; ++k) {
    rec.cycles[k].assign(cap[k], 0);  // touches every page now
    rec.ins[k].assign(cap[k], 0);
  }
  if (info.stats) {
    rec.addBucket.assign(cap[kAdd], 0);
    rec.addNear.assign(cap[kAdd], 0);
  }

  const PmcSetup pmc = openPmc();
  if (!pmc.error.empty()) {
    std::println(stderr, "--timer pmc unavailable: {}", pmc.error);
    return 3;
  }
  const Overhead ov = measureOverhead<PmcTimer>();
  const uint64_t overhead = ov.cycles;
  const uint64_t resolution = measureResolution<PmcTimer>();
  const auto slotsBefore = pmc.slots();

  auto pass = [&](RealRecorder *r, std::size_t every) {
    return replayReal<Book, PmcTimer>(events, matchMode, r, every);
  };
  for (int w = 0; w < warmup; ++w) {
    if (auto st = pass(nullptr, 0); !st.error.empty()) {
      std::println(stderr, "{} ({} mode): the engine diverged from the feed\n  {}", impl, mode, st.error);
      return 2;
    }
  }
  const double ghzBefore = measureCoreGhz();
  const RealStats st = pass(&rec, checkEvery);
  const double ghzAfter = measureCoreGhz();
  const double ghz = (ghzBefore + ghzAfter) / 2;
  clockWarning(ghzBefore, ghzAfter);
  if (!st.error.empty()) {
    std::println(stderr, "{} ({} mode): the engine diverged from the feed\n  {}", impl, mode, st.error);
    return 2;
  }
  if (pmc.slots() != slotsBefore) {
    std::println(stderr, "error: a counter was moved during the run; results discarded");
    return 4;
  }

  std::array<IpcStats, kRealOps> ipc{};
  for (std::size_t k = 0; k < kRealOps; ++k)
    ipc[k] = ipcStats(rec.cycles[k], rec.ins[k], rec.n[k], ov);

  bool ok = true;
  for (std::size_t k = 0; k < kRealOps; ++k)
    if (rec.n[k])
      ok &= writeCycles(prefix + "_" + kRealOpName[k] + ".u32", rec.cycles[k], rec.n[k], overhead);
  if (std::FILE *m = std::fopen((prefix + ".meta").c_str(), "w")) {
    std::println(m, "impl={}", impl);
    std::println(m, "book={}", stockex::book::catalog::describe<Book>());
    std::println(m, "dataset={}", path);
    std::println(m, "input=real");
    std::println(m, "mode={}", mode);
    std::println(m, "events={}", events.size());
    std::println(m, "checksum={:#018x}", st.checksum);
    for (std::size_t k = 0; k < kRealOps; ++k)
      std::println(m, "ops_{}={}", kRealOpName[k], st.ops[k]);
    std::println(m, "snapshot_adds={}", st.snapshotAdds);
    std::println(m, "clears={}", st.clears);
    std::println(m, "matched_execs={}", st.matchedExecs);
    std::println(m, "auction_execs={}", st.auctionExecs);
    std::println(m, "nonfifo_execs={}", st.nonfifoExecs);
    std::println(m, "max_live_orders={}", st.maxLive);
    std::println(m, "book_checks_passed={}", st.checks);
    std::println(m, "timer=pmc");
    std::println(m, "unit=cycles");
    std::println(m, "timer_resolution_cycles={}", resolution);
    std::println(m, "timer_counts_kernel={}", pmc.kernel ? 1 : 0);
    std::println(m, "overhead_cycles={}", overhead);
    writeClockMeta(m, ghzBefore, ghzAfter, ov);
    for (std::size_t k = 0; k < kRealOps; ++k)
      if (rec.n[k])
        writeIpcMeta(m, kRealOpName[k], ipc[k]);
    std::println(m, "warmup_passes={}", warmup);
    std::println(m, "mlock={}", locked ? 1 : 0);
    printAgeReport(st, m, false);
    std::fclose(m);
  } else {
    ok = false;
  }

  std::println("{} | {} events, {} mode | checksum {:#018x} | timer pmc, resolution {} cycle{}{} | "
               "overhead {} cycles | core clock {:.3f} GHz | mlock {} | book checks OK: {}",
               impl, events.size(), mode, st.checksum, resolution, resolution == 1 ? "" : "s",
               pmc.kernel ? "" : ", user cycles only", overhead, ghz, locked ? "yes" : "NO", st.checks);
  for (std::size_t k = 0; k < kRealOps; ++k) {
    if (!rec.n[k])
      continue;
    printOp(kRealOpName[k], rec.n[k], summarize(rec.cycles[k], rec.n[k], overhead), ipc[k], ghz);
  }
  printAgeReport(st, nullptr, true);
  printWalkReport(st, &rec, overhead, nullptr, info);
  return ok ? 0 : 1;
}

// Synthetic dataset (simulation_generator) on one book.
template <class Book>
auto runSynthetic(const std::vector<SimulationEvent> &events, const std::string &dataset, const std::string &impl,
                  const std::string &prefix, int warmup, const std::string &timer, bool locked) -> int {
  Recorder rec;
  for (const auto &e : events) {
    rec.nAdd += e.type == EventType::ADD;
    rec.nCancel += e.type == EventType::CANCEL;
    rec.nMatch += e.type == EventType::MATCH;
  }
  rec.add.assign(rec.nAdd, 0);       // assign() touches every page now
  rec.cancel.assign(rec.nCancel, 0);
  rec.match.assign(rec.nMatch, 0);
  rec.addIns.assign(rec.nAdd, 0);
  rec.cancelIns.assign(rec.nCancel, 0);
  rec.matchIns.assign(rec.nMatch, 0);
  rec.nAdd = rec.nCancel = rec.nMatch = 0;

  if (timer == "none") {
    // Each pass builds a fresh book (timed separately), then replays (timed).
    auto passes = [&]() {
      int64_t setupNs = 0, replayNs = 0, teardownNs = 0;
      ReplayStats st;
      for (int w = 0; w <= warmup; ++w) {
        const int64_t a = monoRawNs();
        auto book = std::make_unique<Book>();
        const int64_t b = monoRawNs();
        st = replayOn<Book, NullTimer>(*book, events, nullptr);
        const int64_t c = monoRawNs();
        book.reset();
        const int64_t d = monoRawNs();
        if (w == warmup) {  // report the last pass
          setupNs = b - a;
          replayNs = c - b;
          teardownNs = d - c;
        }
      }
      std::println("{} | {} events | checksum {:#018x} | timer none | book setup {:.1f} ms | "
                   "replay {:.3f} ms = {:.2f} ns/event | teardown {:.1f} ms",
                   impl, events.size(), st.checksum, static_cast<double>(setupNs) / 1e6,
                   static_cast<double>(replayNs) / 1e6,
                   static_cast<double>(replayNs) / static_cast<double>(events.size()),
                   static_cast<double>(teardownNs) / 1e6);
    };
    passes();
    return 0;
  }
  const PmcSetup pmc = openPmc();
  if (!pmc.error.empty()) {
    std::println(stderr, "--timer pmc unavailable: {}", pmc.error);
    return 3;
  }
  const Overhead ov = measureOverhead<PmcTimer>();
  const uint64_t overhead = ov.cycles;
  const uint64_t resolution = measureResolution<PmcTimer>();
  const auto slotsBefore = pmc.slots();

  auto run = [&](Recorder *r) { return replay<Book, PmcTimer>(events, r); };

  for (int w = 0; w < warmup; ++w)
    (void)run(nullptr);  // fresh book each pass: warms code paths and branch predictors
  const double ghzBefore = measureCoreGhz();
  const ReplayStats st = run(&rec);
  const double ghzAfter = measureCoreGhz();
  const double ghz = (ghzBefore + ghzAfter) / 2;
  clockWarning(ghzBefore, ghzAfter);
  if (pmc.slots() != slotsBefore) {
    std::println(stderr, "error: a counter was moved during the run; results discarded");
    return 4;
  }
  const IpcStats ipcAdd = ipcStats(rec.add, rec.addIns, rec.nAdd, ov);
  const IpcStats ipcCancel = ipcStats(rec.cancel, rec.cancelIns, rec.nCancel, ov);
  const IpcStats ipcMatch = ipcStats(rec.match, rec.matchIns, rec.nMatch, ov);

  bool ok = writeCycles(prefix + "_ADD.u32", rec.add, rec.nAdd, overhead);
  ok &= writeCycles(prefix + "_CANCEL.u32", rec.cancel, rec.nCancel, overhead);
  ok &= writeCycles(prefix + "_MATCH.u32", rec.match, rec.nMatch, overhead);

  if (std::FILE *m = std::fopen((prefix + ".meta").c_str(), "w")) {
    std::println(m, "impl={}", impl);
    std::println(m, "book={}", stockex::book::catalog::describe<Book>());
    std::println(m, "dataset={}", dataset);
    std::println(m, "events={}", events.size());
    std::println(m, "checksum={:#018x}", st.checksum);
    std::println(m, "prefill={}", st.prefill);
    std::println(m, "adds={}", st.adds);
    std::println(m, "cancels={}", st.cancels);
    std::println(m, "matches={}", st.matches);
    std::println(m, "matches_no_fill={}", st.matchesNoFill);
    std::println(m, "add_failures={}", st.addFail);
    std::println(m, "cancel_failures={}", st.cancelFail);
    std::println(m, "timer=pmc");
    std::println(m, "unit=cycles");
    std::println(m, "timer_resolution_cycles={}", resolution);
    std::println(m, "timer_counts_kernel={}", pmc.kernel ? 1 : 0);
    std::println(m, "overhead_cycles={}", overhead);
    writeClockMeta(m, ghzBefore, ghzAfter, ov);
    writeIpcMeta(m, "ADD", ipcAdd);
    writeIpcMeta(m, "CANCEL", ipcCancel);
    writeIpcMeta(m, "MATCH", ipcMatch);
    std::println(m, "warmup_passes={}", warmup);
    std::println(m, "mlock={}", locked ? 1 : 0);
    std::fclose(m);
  } else {
    ok = false;
  }

  std::println("{} | {} events | checksum {:#018x} | timer pmc, resolution {} cycle{}{} | overhead {} cycles | "
               "core clock {:.3f} GHz | mlock {}",
               impl, events.size(), st.checksum, resolution, resolution == 1 ? "" : "s",
               pmc.kernel ? "" : ", user cycles only", overhead, ghz, locked ? "yes" : "NO");
  printOp("ADD", rec.nAdd, summarize(rec.add, rec.nAdd, overhead), ipcAdd, ghz);
  printOp("CANCEL", rec.nCancel, summarize(rec.cancel, rec.nCancel, overhead), ipcCancel, ghz);
  printOp("MATCH", rec.nMatch, summarize(rec.match, rec.nMatch, overhead), ipcMatch, ghz);
  if (st.addFail || st.cancelFail)
    std::println("  warning: {} add and {} cancel failures during replay", st.addFail,
                 st.cancelFail);
  return ok ? 0 : 1;
}

auto usage(const char *argv0) -> int {
  std::println(stderr,
               "usage: {0} <dataset.bin> <book> [--out PREFIX] [--warmup N] [--cpu N] [--no-mlock]\n"
               "                       [--timer pmc|none]\n"
               "       {0} <file.events> <book> --real [--mode book|match] [--check-every N]\n"
               "                       [--out PREFIX] [--warmup N] [--timer pmc|none] [--cpu N] [--no-mlock]\n"
               "       {0} <dataset.bin> --verify [book...]\n"
               "       {0} --list          (the books)",
               argv0);
  return 1;
}

auto unknownBook(std::string_view name) -> int {
  std::println(stderr, "unknown book '{}'; the books are:", name);
  listBooks();
  return 1;
}

} // namespace

int main(int argc, char **argv) {
  if (argc == 2 && std::string_view(argv[1]) == "--list") {
    listBooks();
    return 0;
  }
  if (argc < 3)
    return usage(argv[0]);

  const std::string dataset = argv[1];
  const std::string impl = argv[2];
  std::vector<std::string> verifyNames;  // --verify [book...]
  int firstOption = 3;
  if (impl == "--verify")
    while (firstOption < argc && argv[firstOption][0] != '-')
      verifyNames.emplace_back(argv[firstOption++]);
  std::string prefix = "abreplay_" + impl;
  int warmup = 1;
  int cpu = -1;
  bool doMlock = true;
  std::string timer = "pmc";
  bool real = false;
  bool matchMode = false;
  std::size_t checkEvery = 0;

  for (int i = firstOption; i < argc; ++i) {
    const std::string_view a = argv[i];
    if (a == "--out" && i + 1 < argc)
      prefix = argv[++i];
    else if (a == "--warmup" && i + 1 < argc)
      warmup = std::atoi(argv[++i]);
    else if (a == "--cpu" && i + 1 < argc)
      cpu = std::atoi(argv[++i]);
    else if (a == "--no-mlock")
      doMlock = false;
    else if (a == "--timer" && i + 1 < argc) {
      timer = argv[++i];
      if (timer != "pmc" && timer != "none") {
        std::println(stderr, "--timer must be pmc or none (the TSC timer was removed: on Zen 5 it ticks every 10 ns)");
        return 1;
      }
    }
    else if (a == "--real")
      real = true;
    else if (a == "--mode" && i + 1 < argc) {
      const std::string_view m = argv[++i];
      if (m != "book" && m != "match")
        return usage(argv[0]);
      matchMode = m == "match";
    } else if (a == "--check-every" && i + 1 < argc)
      checkEvery = static_cast<std::size_t>(std::atoll(argv[++i]));
    else
      return usage(argv[0]);
  }

  if (cpu >= 0) {
    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(cpu, &set);
    if (sched_setaffinity(0, sizeof(set), &set) != 0) {
      std::println(stderr, "cannot pin to CPU {}: {}", cpu, std::strerror(errno));
      return 1;
    }
  }

  // Lock and pre-fault everything, including memory allocated later (book pools,
  // freeList_ growth): no page faults inside timed operations.
  // MCL_FUTURE makes every later allocation count against RLIMIT_MEMLOCK: with the
  // default limit (8 MB) loading the dataset would fail with std::bad_alloc. Lock only
  // when the limit is unlimited (the bench launcher sets it) or we run as root.
  bool locked = false;
  if (doMlock) {
    rlimit rl{};
    getrlimit(RLIMIT_MEMLOCK, &rl);
    if (rl.rlim_cur != RLIM_INFINITY && geteuid() != 0) {
      std::println(stderr,
                   "warning: memlock limit is {} KiB, not locking memory (page faults may hit timed ops).\n"
                   "         run through `bench`, or `ulimit -l unlimited`, or pass --no-mlock",
                   rl.rlim_cur / 1024);
    } else {
      locked = mlockall(MCL_CURRENT | MCL_FUTURE) == 0;
      if (!locked)
        std::println(stderr, "warning: mlockall failed ({}); continuing without locked memory",
                     std::strerror(errno));
    }
  }

  if (real) {
    int rc = 1;
    if (!withBook(impl, [&]<class Book>() {
          rc = runReal<Book>(dataset, impl, prefix, warmup, timer, matchMode, checkEvery, locked);
        }))
      return unknownBook(impl);
    return rc;
  }

  const auto events = loadEvents(dataset);

  if (impl == "--verify")
    return verify(events, verifyNames);
  int rc = 1;
  if (!withBook(impl, [&]<class Book>() { rc = runSynthetic<Book>(events, dataset, impl, prefix, warmup, timer, locked); }))
    return unknownBook(impl);
  return rc;
}
