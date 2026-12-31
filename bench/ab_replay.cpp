// ab_replay.cpp - A/B replay benchmark of order books on real market data.
//
// Replays a day of Nasdaq TotalView (scripts/mbo_to_events.py) on one book of the
// catalog (src/book/catalog.hpp) in two separate steps: a checked pass, never timed,
// compares the book with the feed after every event; then timed passes make the same
// calls on a new book with nothing else in the loop, and must get the same answers.
// The book's orders are renumbered 1, 2, 3... as they arrive, as an engine with one id
// counter per instrument would, and a table of their references (engine/ref_table.hpp)
// is looked up inside the timed operations. Pinning is left to the launcher (bench /
// ab_orderbook.sh) unless --cpu is given.
//
//   abReplay --list
//     the book names, with what each is made of
//
//   abReplay <file.events> <book> [--mode book|match] [--config NAME] [--max-orders N]
//            [--max-levels N] [--max-offgrid N] [--check-every N] [--out PREFIX]
//            [--warmup N] [--timer pmc|none] [--events LIST]
//            [--lookup table|none] [--keep-replay] [--cpu N] [--no-mlock]
//     writes PREFIX_<OP>.u32 (uint32 core cycles per operation, little endian, timer
//     read overhead subtracted) and PREFIX.meta (key=value): per operation type,
//     instructions per op and IPC (all ops, and the slowest 1%), and the core clock
//     measured around the timed pass (core_ghz) for an ns estimate.
//
//   --config     the book's capacities: small, standard (default), large or ipo
//                (BookConfig, src/book/config.hpp). --max-orders, --max-levels (per side)
//                and --max-offgrid (off-grid levels per side) override one limit.
//   --timer pmc  (default) core cycle and retired-instruction counters read with rdpmc:
//                1-cycle resolution. Counts kernel cycles too when
//                perf_event_paranoid <= 1, otherwise user cycles only.
//   --timer none no per-operation timing: for `perf record`, or to check a book against
//                the feed. Prints the wall time of the last pass; writes no latency files.
//   --events L   also count cache, TLB and branch events in every operation (Zen 5 only), up
//                to 4 of l2,l3,ram,walk,brn (or `why` = l3,ram,walk,brn), and report them for
//                the fast, typical and slowest operations. Read outside the timed cycles.
//   --lookup none  time the book alone: every reference is known in advance, as if the id
//                table cost nothing. The difference with `table` (default) is its price.
//   --keep-replay  leave the replay's own data in the caches, where it competes with the
//                book's (as every run did before this option existed)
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
#include <expected>
#include <format>
#include <fstream>
#include <functional>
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
#include "book/config.hpp"
#include "engine/ref_table.hpp"
#include "real_event.hpp"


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

auto errorName(stockex::book::BookError e) -> std::string_view {
  using enum stockex::book::BookError;
  switch (e) {
  case UnknownOrderId: return "unknown order id";
  case OrderCapacityExhausted: return "order capacity exhausted";
  case PriceLevelCapacityExhausted: return "price level capacity exhausted";
  case QueueCapacityExhausted: return "queue capacity exhausted";
  case OffGridCapacityExhausted: return "off-grid level capacity exhausted";
  }
  return "?";
}

auto namedConfig(std::string_view name) -> std::optional<stockex::book::BookConfig> {
  using stockex::book::BookConfig;
  if (name == "small")
    return BookConfig::small();
  if (name == "standard")
    return BookConfig::standard();
  if (name == "large")
    return BookConfig::large();
  if (name == "ipo")
    return BookConfig::ipo();
  return std::nullopt;
}

struct RunConfig {
  std::string name;
  stockex::book::BookConfig book;
  [[nodiscard]] auto text() const -> std::string {
    return std::format("config {} ({} orders, {} levels per side)", name, book.maxOrders, book.maxLevelsPerSide);
  }
};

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

// The optional events (--events), on the counters the first two leave free. Codes from the
// kernel's tables (tools/perf/pmu-events/arch/x86/amdzen5): event | umask << 8.
struct EventDef {
  std::string_view name;
  uint64_t code;
  std::string_view what;
};
constexpr std::array kEventDefs{
    EventDef{"l2", 0x0143, "lines loaded from L2"},
    EventDef{"l3", 0x0243, "lines loaded from L3"},
    EventDef{"ram", 0x4843, "lines loaded from RAM"},
    EventDef{"walk", 0xf045, "page walks (missed both data TLBs)"},
    EventDef{"brn", 0x00c3, "mispredicted branches"},
};
constexpr std::size_t kMaxEvents = 4;
std::size_t gEventCount = 0;
std::array<uint32_t, kMaxEvents> gEventIndex{};
std::array<uint64_t, kMaxEvents> gEventMask{};

struct PmcReading {
  uint64_t cycles;
  uint64_t instructions;
};
struct PmcEventReading : PmcReading {
  std::array<uint64_t, kMaxEvents> events;
};

// The cycle reads sit innermost (instructions read first at start, last at stop), so
// the extra instruction read stays outside the timed cycles; the instructions the
// reads themselves retire are constant and subtracted like the cycle overhead.
struct PmcTimer {
  using Reading = PmcReading;
  [[gnu::always_inline]] static auto start() noexcept -> Reading {
    _mm_lfence();
    const uint64_t i = __rdpmc(static_cast<int>(gInsIndex));
    const uint64_t c = __rdpmc(static_cast<int>(gPmcIndex));
    _mm_lfence();
    return {c, i};
  }
  [[gnu::always_inline]] static auto stop() noexcept -> Reading {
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

// PmcTimer plus the events, read outside the cycle and instruction reads. The mfence waits
// for the writes the replay made since the last operation: still in flight, their cache
// misses would be counted as the book's.
struct PmcEventTimer : PmcTimer {
  using Reading = PmcEventReading;
  [[gnu::always_inline]] static auto readEvents(Reading &r) noexcept -> void {
    for (std::size_t k = 0; k < gEventCount; ++k)
      r.events[k] = __rdpmc(static_cast<int>(gEventIndex[k]));
  }
  [[gnu::always_inline]] static auto start() noexcept -> Reading {
    Reading r;
    _mm_mfence();
    _mm_lfence();
    readEvents(r);
    static_cast<PmcReading &>(r) = PmcTimer::start();
    return r;
  }
  [[gnu::always_inline]] static auto stop() noexcept -> Reading {
    Reading r;
    static_cast<PmcReading &>(r) = PmcTimer::stop();
    _mm_mfence();
    _mm_lfence();
    readEvents(r);
    _mm_lfence();
    return r;
  }
  static auto event(const Reading &a, const Reading &b, std::size_t k) noexcept -> uint64_t {
    return (b.events[k] - a.events[k]) & gEventMask[k];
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
  std::vector<perf_event_mmap_page *> pages;  // cycles, instructions, then the events
  bool kernel{false};
  std::string error;
  // Every counter must keep its hardware slot for the whole run.
  [[nodiscard]] auto slots() const -> std::vector<uint32_t> {
    std::vector<uint32_t> v;
    for (const auto *p : pages)
      v.push_back(p->index);
    return v;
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

// Opens the cycles and retired-instructions counters, then the requested events, as one
// group (always scheduled together) on this thread, and enables rdpmc on them. Tries to
// count kernel events too (needs perf_event_paranoid <= 1), else user only.
auto openPmc(const std::vector<EventDef> &events) -> PmcSetup {
  PmcSetup s;
  int leader = -1;
  auto open = [&](uint32_t type, uint64_t code) {
    perf_event_attr a{};
    a.type = type;
    a.size = sizeof(a);
    a.config = code;
    a.exclude_kernel = s.kernel ? 0 : 1;
    a.exclude_hv = 1;
    a.pinned = leader < 0 ? 1 : 0;  // never multiplexed away: the counter index stays valid
    return static_cast<int>(syscall(SYS_perf_event_open, &a, 0, -1, leader, 0));
  };
  auto map = [&](int fd) {
    void *p = mmap(nullptr, static_cast<std::size_t>(sysconf(_SC_PAGESIZE)), PROT_READ, MAP_SHARED, fd, 0);
    if (p == MAP_FAILED) {
      s.error = std::format("mmap of a perf page failed: {}", std::strerror(errno));
      return false;
    }
    s.pages.push_back(static_cast<perf_event_mmap_page *>(p));
    return true;
  };

  for (const bool kernel : {true, false}) {
    s.kernel = kernel;
    if (leader = open(PERF_TYPE_HARDWARE, PERF_COUNT_HW_CPU_CYCLES); leader >= 0)
      break;
  }
  if (leader < 0) {
    const int err = errno;
    s.error = std::format("perf_event_open failed: {} ({})", std::strerror(err),
                          err == ENOENT || err == EOPNOTSUPP ? "no hardware cycle counter: virtual machine?"
                                                             : "check kernel.perf_event_paranoid");
    return s;
  }
  if (!map(leader))
    return s;
  if (!s.pages[0]->cap_user_rdpmc || s.pages[0]->index == 0) {
    s.error = "rdpmc not allowed (check /sys/bus/event_source/devices/cpu/rdpmc, should be 1 or 2)";
    return s;
  }
  auto add = [&](std::string_view name, uint32_t type, uint64_t code) {
    const int fd = open(type, code);
    if (fd < 0) {
      s.error = std::format("{} counter unavailable: {}", name, std::strerror(errno));
      return false;
    }
    return map(fd);
  };
  if (!add("instructions", PERF_TYPE_HARDWARE, PERF_COUNT_HW_INSTRUCTIONS))
    return s;
  for (const auto &e : events)
    if (!add(e.name, PERF_TYPE_RAW, e.code))
      return s;

  // Only now: adding a counter to the group may move the others.
  for (const auto *p : s.pages)
    if (p->index == 0) {
      s.error = std::format("{} counters do not fit at once (is something else using them: nmi_watchdog, perf?)",
                            s.pages.size());
      return s;
    }
  gPmcIndex = s.pages[0]->index - 1;
  gPmcMask = counterMask(s.pages[0]);
  gInsIndex = s.pages[1]->index - 1;
  gInsMask = counterMask(s.pages[1]);
  gEventCount = events.size();
  for (std::size_t k = 0; k < gEventCount; ++k) {
    gEventIndex[k] = s.pages[2 + k]->index - 1;
    gEventMask[k] = counterMask(s.pages[2 + k]);
  }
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

auto hashMatch(const stockex::book::MatchResult &m, const std::vector<uint64_t> &venueOf) noexcept -> uint64_t {
  Fnv f;
  f.mix(m.remaining_);
  f.mix(m.overflow_ ? 1 : 0);
  f.mix(m.fills_.size());
  for (const auto &x : m.fills_) {
    f.mix(venueOf[x.orderId_]);
    f.mix(static_cast<uint64_t>(x.price_));
    f.mix(x.quantity_);
    f.mix(x.remaining_);
  }
  return f.h;
}

// Digest of what the book answered, computed the same way by the checked and the timed
// pass. A few instructions per result, so the timed loop stays light.
struct ResultDigest {
  uint64_t h{14695981039346656037ull};
  auto mix(uint64_t v) noexcept -> void { h = (std::rotl(h, 5) ^ v) * 0x9E3779B97F4A7C15ull; }
  auto done(bool ok) noexcept -> void { mix(ok ? 1 : 2); }
  auto add(const std::expected<stockex::book::OrderRef, stockex::book::BookError> &r) noexcept -> void {
    mix(r ? *r : ~uint64_t{0});
  }
  auto match(const stockex::book::MatchResult &m) noexcept -> void {
    mix(m.remaining_ + (m.overflow_ ? uint64_t{1} << 63 : 0));
    mix(m.fills_.size());
    for (const auto &x : m.fills_) {
      mix(x.orderId_);
      mix(static_cast<uint64_t>(x.price_));
      mix((uint64_t{x.quantity_} << 32) | x.remaining_);
    }
  }
};

auto clamp32(uint64_t v) noexcept -> uint32_t { return static_cast<uint32_t>(std::min<uint64_t>(v, UINT32_MAX)); }

// ---------------------------------------------------------------- output
// Raw cycles, timer overhead subtracted, as little-endian uint32 (an op longer than
// 2^32 cycles, about a second, is clamped).
auto writeCycles(const std::string &path, const std::vector<uint32_t> &cycles, std::size_t n,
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

auto summarize(const std::vector<uint32_t> &cycles, std::size_t n, uint64_t overhead) -> Summary {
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

auto ipcStats(const std::vector<uint32_t> &cycles, const std::vector<uint32_t> &ins, std::size_t n,
              const Overhead &ov) -> IpcStats {
  if (n == 0)
    return {};
  auto cyc = [&](std::size_t i) -> uint64_t { return cycles[i] > ov.cycles ? cycles[i] - ov.cycles : 0; };
  auto ret = [&](std::size_t i) -> uint64_t { return ins[i] > ov.instructions ? ins[i] - ov.instructions : 0; };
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

// "l3,ram" -> the events; empty when a name is unknown, repeated or there are too many.
auto parseEvents(std::string_view list) -> std::vector<EventDef> {
  if (list == "why")
    list = "l3,ram,walk,brn";
  std::vector<EventDef> out;
  while (true) {
    const auto comma = list.find(',');
    const auto name = list.substr(0, comma);
    const auto def = std::ranges::find(kEventDefs, name, &EventDef::name);
    if (def == kEventDefs.end() || std::ranges::contains(out, name, &EventDef::name) || out.size() == kMaxEvents)
      return {};
    out.push_back(*def);
    if (comma == std::string_view::npos)
      return out;
    list.remove_prefix(comma + 1);
  }
}

auto isZen5() -> bool {
  std::ifstream f("/proc/cpuinfo");
  bool amd = false;
  for (std::string line; std::getline(f, line) && !line.empty();) {
    if (line.starts_with("vendor_id"))
      amd = line.ends_with("AuthenticAMD");
    if (line.starts_with("cpu family"))
      return amd && line.ends_with(" 26");
  }
  return false;
}

// Operations of one type grouped by their own latency, and what happened inside them.
using EventCounts = std::array<uint16_t, kMaxEvents>;
constexpr std::array kBandFrom{0.0, 0.50, 0.90, 0.99, 0.999};
constexpr std::array<const char *, kBandFrom.size()> kBandName{"p0-p50", "p50-p90", "p90-p99", "p99-p99.9", "p99.9+"};
struct Band {
  double n{}, cycles{}, ins{};               // cycles and instructions: mean per op
  std::array<double, kMaxEvents> mean{};     // events per op
  std::array<double, kMaxEvents> touched{};  // share of the ops with at least one
};

auto eventBands(const std::vector<uint32_t> &cycles, const std::vector<uint32_t> &ins,
                const std::vector<EventCounts> &events, std::size_t n, const Overhead &ov)
    -> std::array<Band, kBandFrom.size()> {
  std::array<Band, kBandFrom.size()> out{};
  if (n == 0)
    return out;
  std::vector<uint32_t> sorted(cycles.begin(), cycles.begin() + static_cast<std::ptrdiff_t>(n));
  std::ranges::sort(sorted);
  std::array<uint32_t, kBandFrom.size()> from{};
  for (std::size_t b = 1; b < from.size(); ++b)
    from[b] = sorted[std::min(n - 1, static_cast<std::size_t>(kBandFrom[b] * static_cast<double>(n)))];
  for (std::size_t i = 0; i < n; ++i) {
    std::size_t b = from.size() - 1;
    while (b > 0 && cycles[i] < from[b])
      --b;
    Band &x = out[b];
    ++x.n;
    x.cycles += static_cast<double>(cycles[i] > ov.cycles ? cycles[i] - ov.cycles : 0);
    x.ins += static_cast<double>(ins[i] > ov.instructions ? ins[i] - ov.instructions : 0);
    for (std::size_t k = 0; k < gEventCount; ++k) {
      x.mean[k] += events[i][k];
      x.touched[k] += events[i][k] ? 1 : 0;
    }
  }
  for (Band &x : out)
    if (x.n > 0) {
      x.cycles /= x.n;
      x.ins /= x.n;
      for (std::size_t k = 0; k < gEventCount; ++k) {
        x.mean[k] /= x.n;
        x.touched[k] /= x.n;
      }
    }
  return out;
}

// band.<OP>.<band>=ops,cycles,instructions, then per event: mean per op, share with one
auto writeBands(std::FILE *m, std::string_view op, const std::array<Band, kBandFrom.size()> &bands) -> void {
  for (std::size_t b = 0; b < bands.size(); ++b) {
    std::print(m, "band.{}.{}={:.0f},{:.3f},{:.3f}", op, kBandName[b], bands[b].n, bands[b].cycles, bands[b].ins);
    for (std::size_t k = 0; k < gEventCount; ++k)
      std::print(m, ",{:.5f},{:.5f}", bands[b].mean[k], bands[b].touched[k]);
    std::println(m, "");
  }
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
  std::array<std::vector<uint32_t>, kRealOps> cycles;
  std::array<std::vector<uint32_t>, kRealOps> ins;  // retired instructions per op
  std::array<std::vector<EventCounts>, kRealOps> events;  // with --events
  std::array<std::size_t, kRealOps> n{};
  std::vector<uint8_t> addBucket;  // books with level stats: walk bucket of each timed ADD
  std::vector<uint8_t> addNear;    // ... and the bucket of the walk from the nearer end
  std::vector<uint32_t> matchFills;   // orders each MATCH filled (counted by the checked pass)
  std::vector<uint32_t> matchLevels;  // price levels it took them from
};

// One call on the book, as the timed pass replays it. The checked pass writes the list,
// with everything already decided (a venue execution is a removal or a reduction), so
// the timed loop needs nothing else. 24 bytes, read in order.
enum class OpKind : uint8_t { Add, Remove, Reduce, Match };
constexpr uint8_t kUntimed = 0xff;  // book setup: snapshot orders, clears
struct BookOp {
  uint32_t id;
  stockex::book::OrderRef ref;  // where the checked pass had the order
  int64_t price;
  uint32_t qty;
  OpKind kind;
  stockex::models::Side side;
  uint8_t op;  // RealOp, or kUntimed
};
static_assert(sizeof(BookOp) == 24);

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

// Where the orders of one match lay in the book.
struct MatchShape {
  std::size_t orders{}, levels{};
  std::size_t chunks{};  // 0: the book's queue has no chunks of one size
  // Chunks by the orders the match filled in them: 1, 2, 3-4, 5-8, 9-16, 17-32, 33-64, 65-128, 129-256, more.
  static constexpr std::array kFilledUpTo{1, 2, 4, 8, 16, 32, 64, 128, 256};
  std::array<std::size_t, kFilledUpTo.size() + 1> chunksByOrders{};

  auto addChunk(std::size_t filled) -> void {
    ++chunks;
    std::size_t b = 0;
    while (b < kFilledUpTo.size() && filled > static_cast<std::size_t>(kFilledUpTo[b]))
      ++b;
    ++chunksByOrders[b];
  }
};

// How the live orders are laid out at one moment of the day.
struct BookShape {
  std::size_t orders{}, levels{};
  std::size_t chunks{};  // that hold a live order; 0: the book's queue has no chunks of one size
};

struct RealStats {
  uint64_t checksum{};  // the feed as applied: the same for every book that follows it
  uint64_t results{};   // digest of the book's answers: the timed pass must repeat it
  std::size_t liveAtEnd{};
  std::size_t ids{};  // order ids given out are below this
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
  std::array<MatchShape, 3> biggest{};  // the matches that filled the most orders, biggest first
  std::vector<BookShape> shapes;        // through the day, with --check-every
  std::string error;  // empty: the engine followed the feed exactly
};

// What the feed says each live order is (keyed by its venue reference), and its id and
// reference in the book; the engine is checked against it.
struct ExpectedOrder {
  uint32_t id;
  stockex::book::OrderRef ref;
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
    const auto view = book.lookupOrder(e.ref, e.id);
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

template <class Book> auto shapeOf(const LiveOrders &live) -> BookShape {
  auto different = [](auto &v) {
    std::ranges::sort(v);
    return v.size() - std::ranges::unique(v).size();
  };
  std::vector<std::pair<stockex::models::Price, stockex::models::Side>> levels;
  levels.reserve(live.size());
  for (const auto &[venue, e] : live)
    levels.emplace_back(e.price, e.side);
  BookShape shape{.orders = live.size(), .levels = different(levels)};
  if constexpr (requires { Book::Queue::kChunkSize; }) {
    std::vector<std::size_t> chunks;
    chunks.reserve(live.size());
    for (const auto &[venue, e] : live)
      chunks.push_back(e.ref / Book::Queue::kChunkSize);
    shape.chunks = different(chunks);
  }
  return shape;
}

// The checked pass, never timed: applies the feed to the book, keeps its own table of
// what every live order should be, and stops at the first difference. Writes the book
// calls it made to `ops` for the timed pass.
template <class Book>
auto checkedPass(const std::vector<RealEvent> &ev, bool matchMode, RealRecorder *rec, std::size_t checkEvery,
                 const stockex::book::BookConfig &cfg, std::vector<BookOp> &ops) -> RealStats {
  using stockex::models::Side;
  auto book = std::make_unique<Book>(cfg);
  LiveOrders live;
  live.reserve(4'000'000);
  RealStats st;
  Fnv total;
  ResultDigest results;
  ops.clear();
  ops.reserve(ev.size());
  std::vector<uint64_t> venueOf{0};  // by order id; ids start at 1
  std::size_t nextCheck = checkEvery ? checkEvery : SIZE_MAX;
  const std::size_t shapeEvery = checkEvery ? ev.size() / 21 + 1 : SIZE_MAX;  // 20 times, not at the end
  std::size_t nextShape = shapeEvery;

  auto fail = [&](std::size_t i, std::string msg) {
    st.error = std::format("event {} (ts {}, type {}): {}", i, ev[i].ts, std::to_underlying(ev[i].type), msg);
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
      for (const auto &[venue, x] : live) {
        ops.push_back({x.id, x.ref, 0, 0, OpKind::Remove, x.side, kUntimed});
        results.done(book->removeOrder(x.ref, x.id).has_value());
      }
      live.clear();
      ++st.clears;
      // A clear starts a new session and the venue's ids start again from zero: the
      // lifetimes describe the last session only.
      st.ageLog2 = {};
      st.maxAge = st.maxRef = 0;
      st.minRef = UINT64_MAX;
      break;

    case RealEventType::ADD: {
      if (live.contains(e.ref)) {
        fail(i, "add of an order id that is already live");
        return st;
      }
      const bool snapshot = e.flags & stockex::benchmarks::REAL_FLAG_SNAPSHOT;
      const auto id = static_cast<uint32_t>(venueOf.size());
      venueOf.push_back(e.ref);
      auto r = book->addOrder(id, sideOf(e.side), e.price, e.qty);
      results.add(r);
      if (!r) {
        fail(i, std::format("addOrder failed: {} ({} live orders; a larger --config or --max-* option?)",
                            errorName(r.error()), live.size()));
        return st;
      }
      ops.push_back({id, *r, e.price, e.qty, OpKind::Add, sideOf(e.side), snapshot ? kUntimed : uint8_t{kAdd}});
      live.emplace(e.ref, ExpectedOrder{id, *r, e.price, e.qty, sideOf(e.side)});
      st.maxRef = std::max(st.maxRef, e.ref);
      st.minRef = std::min(st.minRef, e.ref);
      if (snapshot) {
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
          rec->addBucket[st.ops[kAdd]] = bucket;
          rec->addNear[st.ops[kAdd]] = nearBucket;
        }
        }
        ++st.ops[kAdd];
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
      const RealOp op = e.type == RealEventType::CANCEL ? kCancel : e.type == RealEventType::REDUCE ? kReduce : kExec;
      ops.push_back({x.id, x.ref, 0, e.qty, full ? OpKind::Remove : OpKind::Reduce, x.side, static_cast<uint8_t>(op)});
      auto r = full ? book->removeOrder(x.ref, x.id) : book->reduceOrder(x.ref, x.id, e.qty);
      results.done(r.has_value());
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
      ++st.ops[op];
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
      ops.push_back({0, 0, e.price, e.qty, OpKind::Match, sideOf(e.side), uint8_t{kMatch}});
      const auto m = book->match(sideOf(e.side), e.price, e.qty);
      results.match(m);
      ++st.ops[kMatch];
      total.mix(hashMatch(m, venueOf));
      if (rec) {
        uint32_t levels = 0;
        for (std::size_t k = 0; k < m.fills_.size(); ++k)
          levels += k == 0 || m.fills_[k].price_ != m.fills_[k - 1].price_;
        rec->matchFills.push_back(static_cast<uint32_t>(m.fills_.size()));
        rec->matchLevels.push_back(levels);
      }

      // The engine must fill exactly the orders Nasdaq filled, in the same order.
      bool same = m.fills_.size() == n && m.remaining_ == 0;
      for (std::size_t k = 0; same && k < n; ++k) {
        const RealEvent &x = ev[i + 1 + k];
        same = x.type == RealEventType::EXEC && live.contains(x.ref) && m.fills_[k].orderId_ == live.at(x.ref).id &&
               m.fills_[k].quantity_ == x.qty;
      }
      if (!same) {
        std::string msg = std::format("fills differ from the exchange: {} {} @ {} for {}\n  exchange:",
                                      e.side == 1 ? "BUY" : "SELL", e.qty, e.price, n);
        for (std::size_t k = 0; k < std::min<std::size_t>(n, 8); ++k)
          msg += std::format(" [order {} qty {}]", ev[i + 1 + k].ref, ev[i + 1 + k].qty);
        msg += std::format("\n  engine:   ({} fills, {} left)", m.fills_.size(), m.remaining_);
        for (std::size_t k = 0; k < std::min<std::size_t>(m.fills_.size(), 8); ++k)
          msg += std::format(" [order {} qty {} @ {}]", venueOf[m.fills_[k].orderId_], m.fills_[k].quantity_,
                             m.fills_[k].price_);
        fail(i, msg);
        return st;
      }
      if (n > st.biggest.back().orders) {
        MatchShape shape{.orders = n};
        for (std::size_t k = 0; k < n; ++k)
          shape.levels += k == 0 || m.fills_[k].price_ != m.fills_[k - 1].price_;
        if constexpr (requires { Book::Queue::kChunkSize; }) {
          // A reference is chunk * kChunkSize + slot, and a match empties a chunk before the next.
          std::size_t last = SIZE_MAX, filled = 0;
          for (std::size_t k = 0; k < n; ++k) {
            const std::size_t chunk = live.at(ev[i + 1 + k].ref).ref / Book::Queue::kChunkSize;
            if (chunk != last && filled > 0) {
              shape.addChunk(filled);
              filled = 0;
            }
            ++filled;
            last = chunk;
          }
          shape.addChunk(filled);
        }
        st.biggest.back() = shape;
        std::ranges::stable_sort(st.biggest, std::ranges::greater{}, &MatchShape::orders);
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
    if (i + 1 >= nextShape) {
      st.shapes.push_back(shapeOf<Book>(live));
      nextShape += shapeEvery;
    }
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
  st.results = results.h;
  st.liveAtEnd = live.size();
  st.ids = venueOf.size();
  return st;
}

// The replay's own data must not push the book's out of the caches: it is tens of bytes
// per operation, enough to replace a 96 MB L3 every few million operations, where a
// real engine's queues reuse the same memory. So every kEvictEvery operations, between
// two of them, the finished part leaves the caches, and the replay waits for it.
constexpr std::size_t kEvictEvery = 256;

// Every line of [from, to), except the one `to` is in: it is still in use.
auto evict(const void *from, const void *to) noexcept -> void {
  constexpr std::uintptr_t line = 64;
  const auto end = reinterpret_cast<std::uintptr_t>(to) & ~(line - 1);
  for (auto p = reinterpret_cast<std::uintptr_t>(from) & ~(line - 1); p < end; p += line)
    _mm_clflushopt(reinterpret_cast<void *>(p));
}

class ReplayEvictor {
public:
  ReplayEvictor(const std::vector<BookOp> &ops, const RealRecorder *rec) : ops_{ops}, rec_{rec} {}

  auto before(std::size_t next) noexcept -> void {
    evict(ops_.data() + doneOps_, ops_.data() + next);
    doneOps_ = next;
    if (rec_)
      for (std::size_t k = 0; k < kRealOps; ++k) {
        const std::size_t from = doneRec_[k], to = rec_->n[k];
        evict(rec_->cycles[k].data() + from, rec_->cycles[k].data() + to);
        evict(rec_->ins[k].data() + from, rec_->ins[k].data() + to);
        if (!rec_->events[k].empty())
          evict(rec_->events[k].data() + from, rec_->events[k].data() + to);
        doneRec_[k] = to;
      }
    _mm_mfence();
  }

private:
  const std::vector<BookOp> &ops_;
  const RealRecorder *rec_;
  std::size_t doneOps_{};
  std::array<std::size_t, kRealOps> doneRec_{};
};

// The timed pass: nothing between two operations but reading the next call, writing two
// numbers and folding the book's answer into a digest. No allocation, no check.
//
// An operation is what an engine would do for the request: with Table, look the order's
// reference up by id (or store it) and call the book. Without, the book alone.
struct PassResult {
  uint64_t results{};
  std::size_t liveAtEnd{};
  int64_t ns{};  // the loop alone, without building the book
};

template <class Book, class Timer, bool Table>
auto bookPass(const std::vector<BookOp> &ops, std::size_t ids, bool evictReplay, RealRecorder *rec,
              const stockex::book::BookConfig &cfg) -> PassResult {
  auto book = std::make_unique<Book>(cfg);
  stockex::engine::RefTable table{Table ? ids : 0};
  ResultDigest results;

  auto refOf = [&](const BookOp &o) {
    if constexpr (Table)
      return table.get(o.id);
    else
      return o.ref;
  };
  auto record = [&](uint8_t op, typename Timer::Reading t0, typename Timer::Reading t1) {
    if (rec && op != kUntimed) {
      const std::size_t n = rec->n[op]++;
      rec->cycles[op][n] = clamp32(Timer::diff(t0, t1));
      rec->ins[op][n] = clamp32(Timer::instructions(t0, t1));
      if constexpr (std::is_same_v<Timer, PmcEventTimer>)
        for (std::size_t k = 0; k < gEventCount; ++k)
          rec->events[op][n][k] = static_cast<uint16_t>(std::min<uint64_t>(Timer::event(t0, t1, k), UINT16_MAX));
    }
  };

  const int64_t begin = monoRawNs();
  ReplayEvictor evictor{ops, rec};
  for (std::size_t i = 0; i < ops.size(); ++i) {
    if (evictReplay && i % kEvictEvery == 0)
      evictor.before(i);
    const BookOp &o = ops[i];
    switch (o.kind) {
    case OpKind::Add: {
      const auto t0 = Timer::start();
      const auto r = book->addOrder(o.id, o.side, o.price, o.qty);
      if constexpr (Table)
        if (r) [[likely]]
          table.set(o.id, *r);
      const auto t1 = Timer::stop();
      record(o.op, t0, t1);
      results.add(r);
      break;
    }
    case OpKind::Remove: {
      const auto t0 = Timer::start();
      const auto r = book->removeOrder(refOf(o), o.id);
      const auto t1 = Timer::stop();
      record(o.op, t0, t1);
      results.done(r.has_value());
      break;
    }
    case OpKind::Reduce: {
      const auto t0 = Timer::start();
      const auto r = book->reduceOrder(refOf(o), o.id, o.qty);
      const auto t1 = Timer::stop();
      record(o.op, t0, t1);
      results.done(r.has_value());
      break;
    }
    case OpKind::Match: {
      const auto t0 = Timer::start();
      const auto m = book->match(o.side, o.price, o.qty);
      const auto t1 = Timer::stop();
      record(o.op, t0, t1);
      results.match(m);
      break;
    }
    }
  }
  return {results.h, book->liveOrders(), monoRawNs() - begin};
}

// How long orders live, counted in ids the venue issued meanwhile (every instrument
// shares the sequence).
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

// How full the chunks are through the day, and at the fullest moment seen.
auto printBookShapes(const RealStats &st) -> void {
  if (st.shapes.empty())
    return;
  auto line = [](std::string_view what, const BookShape &s) {
    std::string text = std::format("  live book, {}: {} orders in {} price levels", what, s.orders, s.levels);
    if (s.chunks)
      text += std::format(" and {} chunks, {:.1f} orders per chunk", s.chunks,
                          static_cast<double>(s.orders) / static_cast<double>(s.chunks));
    std::println("{}", text);
  };
  BookShape sum;
  for (const BookShape &s : st.shapes) {
    sum.orders += s.orders;
    sum.levels += s.levels;
    sum.chunks += s.chunks;
  }
  const std::size_t n = st.shapes.size();
  line(std::format("mean of {} moments", n), {sum.orders / n, sum.levels / n, sum.chunks / n});
  line("fullest", *std::ranges::max_element(st.shapes, {}, &BookShape::orders));
}

// How many price levels and chunks the biggest matches went through: compare their time with
// the row of bestCaseMatch that has as many live orders per chunk.
auto printBiggestMatches(const RealStats &st) -> void {
  for (const MatchShape &m : st.biggest) {
    if (m.orders == 0)
      return;
    std::string line = std::format("  big match: {} orders over {} price levels", m.orders, m.levels);
    if (m.chunks)
      line += std::format(" and {} chunks, {:.1f} orders per chunk", m.chunks,
                          static_cast<double>(m.orders) / static_cast<double>(m.chunks));
    std::println("{}", line);
    if (m.chunks == 0)
      continue;
    line = "    chunks by orders filled in them:";
    int from = 1;
    for (std::size_t b = 0; b < m.chunksByOrders.size(); ++b) {
      const bool more = b == MatchShape::kFilledUpTo.size();
      const int to = more ? 0 : MatchShape::kFilledUpTo[b];
      if (m.chunksByOrders[b] || (!more && to <= 64))
        line += std::format(" {}={}", more ? std::format("{}+", from) : from == to ? std::format("{}", to) : std::format("{}-{}", from, to),
                            m.chunksByOrders[b]);
      from = to + 1;
    }
    std::println("{}", line);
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
  std::array<std::vector<uint32_t>, kWalkBuckets> byBucket;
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
  std::array<std::vector<uint32_t>, kWalkBuckets> byNear;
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
             const std::string &timer, bool matchMode, std::size_t checkEvery, bool locked, bool table, bool evictReplay,
             const std::vector<EventDef> &events, const RunConfig &config) -> int {
  constexpr LevelInfo info = levelInfo<Book>();
  auto feed = loadRealEvents(path);
  const std::size_t eventCount = feed.size();
  const char *mode = matchMode ? "match" : "book";
  const char *lookup = table ? "table" : "none";

  RealRecorder rec;
  if (info.stats) {
    const auto adds = static_cast<std::size_t>(
        std::ranges::count(feed, RealEventType::ADD, &RealEvent::type));
    rec.addBucket.assign(adds, 0);
    rec.addNear.assign(adds, 0);
  }

  // First the checked pass: does the book follow the feed? It also lists the book calls.
  std::vector<BookOp> ops;
  const RealStats st = checkedPass<Book>(feed, matchMode, &rec, checkEvery, config.book, ops);
  if (!st.error.empty()) {
    std::println(stderr, "{} ({} mode, {}): the engine diverged from the feed\n  {}", impl, mode, config.text(), st.error);
    return 2;
  }
  std::vector<RealEvent>().swap(feed);  // the timed passes read only `ops`

  // Every later pass must give the same answers as the checked one.
  auto same = [&](const PassResult &p) {
    if (p.results == st.results && p.liveAtEnd == st.liveAtEnd)
      return true;
    std::println(stderr, "{} ({} mode, {}): the timed pass did not repeat the checked pass (results {:#018x}, {} live "
                 "orders; expected {:#018x}, {})", impl, mode, config.text(), p.results, p.liveAtEnd, st.results, st.liveAtEnd);
    return false;
  };

  if (timer == "none") {
    PassResult p;
    for (int w = 0; w <= warmup; ++w) {
      p = table ? bookPass<Book, NullTimer, true>(ops, st.ids, evictReplay, nullptr, config.book)
                : bookPass<Book, NullTimer, false>(ops, st.ids, evictReplay, nullptr, config.book);
      if (!same(p))
        return 2;
    }
    std::println("{} | {} events, {} mode | checksum {:#018x} | timer none, lookup {} | pass {:.1f} ms = {:.2f} ns/op "
                 "| checks OK: {} | max live {} | matched execs {} | auction execs {} | non-FIFO execs {} | {}",
                 impl, eventCount, mode, st.checksum, lookup, static_cast<double>(p.ns) / 1e6,
                 static_cast<double>(p.ns) / static_cast<double>(std::max<std::size_t>(ops.size(), 1)), st.checks, st.maxLive,
                 st.matchedExecs, st.auctionExecs, st.nonfifoExecs, config.text());
    printAgeReport(st, nullptr, true);
    printBookShapes(st);
    printBiggestMatches(st);
    printWalkReport(st, nullptr, 0, nullptr, info);
    return 0;
  }
  if (timer != "pmc") {
    std::println(stderr, "--timer must be pmc or none");
    return 1;
  }

  for (std::size_t k = 0; k < kRealOps; ++k) {
    rec.cycles[k].assign(st.ops[k], 0);  // touches every page now
    rec.ins[k].assign(st.ops[k], 0);
    if (!events.empty())
      rec.events[k].assign(st.ops[k], EventCounts{});
  }

  if (!events.empty() && !isZen5()) {
    std::println(stderr, "--events: the event codes are for Zen 5 only");
    return 3;
  }
  const PmcSetup pmc = openPmc(events);
  if (!pmc.error.empty()) {
    std::println(stderr, "--timer pmc unavailable: {}", pmc.error);
    return 3;
  }
  const Overhead ov = events.empty() ? measureOverhead<PmcTimer>() : measureOverhead<PmcEventTimer>();
  const uint64_t overhead = ov.cycles;
  const uint64_t resolution = measureResolution<PmcTimer>();
  const auto slotsBefore = pmc.slots();

  auto pass = [&](RealRecorder *r) {
    auto run = [&]<class Timer>() {
      return table ? bookPass<Book, Timer, true>(ops, st.ids, evictReplay, r, config.book)
                   : bookPass<Book, Timer, false>(ops, st.ids, evictReplay, r, config.book);
    };
    return events.empty() ? run.template operator()<PmcTimer>() : run.template operator()<PmcEventTimer>();
  };
  for (int w = 0; w < warmup; ++w)
    if (!same(pass(nullptr)))
      return 2;
  const double ghzBefore = measureCoreGhz();
  const PassResult timed = pass(&rec);
  const double ghzAfter = measureCoreGhz();
  const double ghz = (ghzBefore + ghzAfter) / 2;
  clockWarning(ghzBefore, ghzAfter);
  if (!same(timed))
    return 2;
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
  if (rec.n[kMatch]) {  // one entry per MATCH, in the order of its latencies
    ok &= writeCycles(prefix + "_MATCH_fills.u32", rec.matchFills, rec.matchFills.size(), 0);
    ok &= writeCycles(prefix + "_MATCH_levels.u32", rec.matchLevels, rec.matchLevels.size(), 0);
    ok &= writeCycles(prefix + "_MATCH_ins.u32", rec.ins[kMatch], rec.n[kMatch], ov.instructions);
    for (std::size_t e = 0; e < events.size(); ++e) {
      std::vector<uint32_t> count(rec.n[kMatch]);
      for (std::size_t i = 0; i < count.size(); ++i)
        count[i] = rec.events[kMatch][i][e];
      ok &= writeCycles(std::format("{}_MATCH_{}.u32", prefix, events[e].name), count, count.size(), 0);
    }
  }
  if (std::FILE *m = std::fopen((prefix + ".meta").c_str(), "w")) {
    std::println(m, "impl={}", impl);
    std::println(m, "book={}", stockex::book::catalog::describe<Book>());
    std::println(m, "config={}", config.name);
    std::println(m, "max_orders={}", config.book.maxOrders);
    std::println(m, "max_levels_per_side={}", config.book.maxLevelsPerSide);
    std::println(m, "max_offgrid_levels_per_side={}", config.book.maxOffGridLevelsPerSide);
    std::println(m, "dataset={}", path);
    std::println(m, "input=real");
    std::println(m, "mode={}", mode);
    std::println(m, "events={}", eventCount);
    std::println(m, "replay={}", evictReplay ? "evicted" : "book only");
    std::println(m, "lookup={}", lookup);
    std::println(m, "order_ids={}", st.ids - 1);
    std::println(m, "checksum={:#018x}", st.checksum);
    std::println(m, "results={:#018x}", st.results);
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
    if (!events.empty()) {
      std::print(m, "events_counted=");
      for (std::size_t k = 0; k < events.size(); ++k)
        std::print(m, "{}{}", k ? "," : "", events[k].name);
      std::println(m, "");
      for (std::size_t k = 0; k < kRealOps; ++k)
        if (rec.n[k])
          writeBands(m, kRealOpName[k], eventBands(rec.cycles[k], rec.ins[k], rec.events[k], rec.n[k], ov));
    }
    std::println(m, "warmup_passes={}", warmup);
    std::println(m, "mlock={}", locked ? 1 : 0);
    printAgeReport(st, m, false);
    std::fclose(m);
  } else {
    ok = false;
  }

  std::println("{} | {} events, {} mode | checksum {:#018x} | timer pmc, lookup {}, resolution {} cycle{}{} | "
               "overhead {} cycles | core clock {:.3f} GHz | mlock {} | book checks OK: {} | {}",
               impl, eventCount, mode, st.checksum, lookup, resolution, resolution == 1 ? "" : "s",
               pmc.kernel ? "" : ", user cycles only", overhead, ghz, locked ? "yes" : "NO", st.checks, config.text());
  for (std::size_t k = 0; k < kRealOps; ++k) {
    if (!rec.n[k])
      continue;
    printOp(kRealOpName[k], rec.n[k], summarize(rec.cycles[k], rec.n[k], overhead), ipc[k], ghz);
  }
  printAgeReport(st, nullptr, true);
  printBiggestMatches(st);
  printWalkReport(st, &rec, overhead, nullptr, info);
  return ok ? 0 : 1;
}

auto usage(const char *argv0) -> int {
  std::println(stderr,
               "usage: {0} <file.events> <book> [--mode book|match] [--config small|standard|large|ipo]\n"
               "                 [--max-orders N] [--max-levels N] [--max-offgrid N] [--check-every N]\n"
               "                 [--out PREFIX] [--warmup N] [--timer pmc|none] [--events LIST|why]\n"
               "                 [--lookup table|none] [--keep-replay] [--cpu N] [--no-mlock]\n"
               "       {0} --list          (the books)",
               argv0);
  return 1;
}

auto unknownBook(std::string_view name) -> int {
  std::println(stderr, "unknown book '{}'; the books are:", name);
  listBooks();
  return 1;
}

template <class Timer, class Op>
auto ramFillsPerOp(std::size_t ramIdx, Op op) -> double {
  alignas(64) static volatile uint64_t line[8];
  constexpr int kIters = 100'000;
  uint64_t total = 0;
  line[0] = 1;

  for (int i = 0; i < kIters; ++i) {
    _mm_clflush(const_cast<const uint64_t *>(&line[0]));
    _mm_mfence();

    const auto a = Timer::start();
    op(line);
    const auto b = Timer::stop();

    total += Timer::event(a, b, ramIdx);
  }
  return static_cast<double>(total) / kIters;
}

const auto store = [](volatile uint64_t *p) { p[0] = 42; };
const auto load  = [](volatile uint64_t *p) { (void)p[0]; };

} // namespace

int main(int argc, char **argv) {
  if (argc == 2 && std::string_view(argv[1]) == "--list") {
    listBooks();
    return 0;
  }

  if (argc == 2 && std::string_view(argv[1]) == "--check-mem") {
    auto events = parseEvents("ram");
    const PmcSetup pmc = openPmc(events);

    if (!pmc.error.empty()) {
      std::println(stderr, "pmc unavailable: {}", pmc.error);
      return 3;
    }

    auto r = ramFillsPerOp<PmcEventTimer>(0, store);
    auto r2 = ramFillsPerOp<PmcEventTimer>(0, load);


    if(r != 1 || r2 != 1) {
      std::println("load {} store {}, the ram counter is broken.", r2, r);
      return 3;
    }

    std::println("load  {}  store {}, ram counter valid", r2, r);
    
    return 0;
  }

  if (argc < 3)
    return usage(argv[0]);

  const std::string dataset = argv[1];
  const std::string impl = argv[2];
  std::string prefix = "abreplay_" + impl;
  int warmup = 1;
  int cpu = -1;
  bool doMlock = true;
  bool table = true;
  bool evictReplay = true;
  std::vector<EventDef> events;
  std::string timer = "pmc";
  bool matchMode = false;
  std::size_t checkEvery = 0;
  RunConfig config{"standard", stockex::book::BookConfig::standard()};
  std::optional<std::size_t> maxOrders, maxLevels, maxOffGrid;
  auto count = [](const char *s) { return static_cast<std::size_t>(std::atoll(s)); };

  for (int i = 3; i < argc; ++i) {
    const std::string_view a = argv[i];
    if (a == "--out" && i + 1 < argc)
      prefix = argv[++i];
    else if (a == "--warmup" && i + 1 < argc)
      warmup = std::atoi(argv[++i]);
    else if (a == "--cpu" && i + 1 < argc)
      cpu = std::atoi(argv[++i]);
    else if (a == "--no-mlock")
      doMlock = false;
    else if (a == "--keep-replay")
      evictReplay = false;
    else if (a == "--lookup" && i + 1 < argc) {
      const std::string_view l = argv[++i];
      if (l != "table" && l != "none")
        return usage(argv[0]);
      table = l == "table";
    }
    else if (a == "--events" && i + 1 < argc) {
      events = parseEvents(argv[++i]);
      if (events.empty()) {
        std::println(stderr, "--events wants up to {} of these, separated by commas (or `why` = l3,ram,walk,brn):", kMaxEvents);
        for (const auto &e : kEventDefs)
          std::println(stderr, "  {:<5} {}", e.name, e.what);
        return 1;
      }
    } else if (a == "--timer" && i + 1 < argc) {
      timer = argv[++i];
      if (timer != "pmc" && timer != "none") {
        std::println(stderr, "--timer must be pmc or none (the TSC timer was removed: on Zen 5 it ticks every 10 ns)");
        return 1;
      }
    } else if (a == "--real")
      ;  // real data is the only input now; accepted so older commands still run
    else if (a == "--mode" && i + 1 < argc) {
      const std::string_view m = argv[++i];
      if (m != "book" && m != "match")
        return usage(argv[0]);
      matchMode = m == "match";
    } else if (a == "--check-every" && i + 1 < argc)
      checkEvery = count(argv[++i]);
    else if (a == "--config" && i + 1 < argc) {
      config.name = argv[++i];
      auto c = namedConfig(config.name);
      if (!c) {
        std::println(stderr, "--config must be small, standard, large or ipo");
        return 1;
      }
      config.book = *c;
    } else if (a == "--max-orders" && i + 1 < argc)
      maxOrders = count(argv[++i]);
    else if (a == "--max-levels" && i + 1 < argc)
      maxLevels = count(argv[++i]);
    else if (a == "--max-offgrid" && i + 1 < argc)
      maxOffGrid = count(argv[++i]);
    else
      return usage(argv[0]);
  }
  if (maxOrders)
    config.book.maxOrders = *maxOrders;
  if (maxLevels)
    config.book.maxLevelsPerSide = *maxLevels;
  if (maxOffGrid)
    config.book.maxOffGridLevelsPerSide = *maxOffGrid;
  if (maxOrders || maxLevels || maxOffGrid)
    config.name += "+overrides";
  if (config.book.maxOrders == 0 || config.book.maxLevelsPerSide == 0) {
    std::println(stderr, "--max-orders and --max-levels must be at least 1");
    return 1;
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

  int rc = 1;
  if (!withBook(impl, [&]<class Book>() {
        rc = runReal<Book>(dataset, impl, prefix, warmup, timer, matchMode, checkEvery, locked, table, evictReplay, events, config);
      }))
    return unknownBook(impl);
  return rc;
}
