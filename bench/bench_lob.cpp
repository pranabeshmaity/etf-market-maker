// Throughput and latency benchmark: MatchingEngine vs ReferenceEngine
// (std::map + std::list + std::unordered_map) on identical order flow.
//
// The workload imitates a liquid instrument: passive orders cluster near the
// touch (geometric distance), most orders are cancelled rather than filled
// (as on real exchanges), cancels mostly hit recently placed orders (HFT
// quote updates), ~10% of messages are aggressive, and the number of live
// orders hovers around a target book size.
//
// Usage: bench_lob [num_ops=5000000] [seed=1] [target_live_orders=20000] [--batch]
//
// Per-operation latency needs a timer finer than one operation. x86 has the
// TSC (sub-ns); Apple Silicon's user-space clock ticks at 24 MHz (~42 ns),
// which is slower than an order-book operation. When the timer is that
// coarse (or with --batch) latency is measured per batch of consecutive
// operations instead, which still exposes tail events (rehashes, level
// compaction, page faults) but not per-operation-type percentiles.

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <string>
#include <vector>

#include "lob/matching_engine.hpp"
#include "lob/reference_engine.hpp"

#if defined(__x86_64__) || defined(_M_X64)
#include <x86intrin.h>
#define TE_HAVE_TSC 1
#endif

using namespace lob;
using Clock = std::chrono::steady_clock;

// Low-overhead timestamp for per-operation latency. On x86 we read the TSC
// (a few ns) and calibrate it against steady_clock; elsewhere (e.g. Apple
// Silicon) we fall back to steady_clock.
struct Stamp {
#ifdef TE_HAVE_TSC
  static inline std::uint64_t now() {
    _mm_lfence();
    const std::uint64_t t = __rdtsc();
    _mm_lfence();
    return t;
  }
  static double ns_per_tick() {
    static const double v = [] {
      const auto c0 = Clock::now();
      const std::uint64_t t0 = now();
      while (Clock::now() - c0 < std::chrono::milliseconds(200)) {
      }
      const std::uint64_t t1 = now();
      const auto c1 = Clock::now();
      return std::chrono::duration<double, std::nano>(c1 - c0).count() / static_cast<double>(t1 - t0);
    }();
    return v;
  }
  static constexpr const char* name = "rdtsc";
#else
  static inline std::uint64_t now() {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count());
  }
  static double ns_per_tick() { return 1.0; }
  static constexpr const char* name = "steady_clock";
#endif
};

namespace {

enum class OpKind : std::uint8_t { Add, Cancel, Aggress };

struct Op {
  OpKind kind;
  Side side;
  OrderId id;
  Price price;
  Qty qty;
};

struct CountingListener : NullListener {
  std::uint64_t fills = 0;
  Qty volume = 0;
  void on_fill(const Fill& f) {
    ++fills;
    volume += f.qty;
  }
};

std::vector<Op> make_workload(std::size_t n, std::uint64_t seed, std::size_t target_live = 20000) {
  std::mt19937_64 rng(seed);
  std::geometric_distribution<int> depth(0.25);  // ticks away from mid for passive orders
  std::uniform_int_distribution<int> pct(0, 99);
  std::uniform_int_distribution<Qty> size(1, 500);
  std::vector<Op> ops;
  ops.reserve(n);
  std::vector<OrderId> recent;
  Price mid = 100000;
  OrderId next = 1;
  for (std::size_t i = 0; i < n; ++i) {
    if (i % 64 == 0) mid += static_cast<Price>(rng() % 3) - 1;  // slow random walk
    const int r = pct(rng);
    const Side side = (rng() & 1) ? Side::Buy : Side::Sell;
    // Cancel more aggressively when the book is above its target size, so the
    // live order count stays roughly stationary.
    const int add_pct = recent.size() > target_live ? 35 : 60;
    if (r < add_pct || recent.empty()) {
      const Price off = 1 + depth(rng);
      const Price px = side == Side::Buy ? mid - off : mid + off;
      ops.push_back({OpKind::Add, side, next, px, size(rng)});
      recent.push_back(next++);
    } else if (r < 90) {
      // 80% of cancels target one of the last 1000 orders, else anything.
      std::size_t k;
      if (pct(rng) < 80) {
        const std::size_t window = std::min<std::size_t>(recent.size(), 1000);
        k = recent.size() - 1 - (rng() % window);
      } else {
        k = rng() % recent.size();
      }
      ops.push_back({OpKind::Cancel, side, recent[k], 0, 0});
      recent[k] = recent.back();
      recent.pop_back();
    } else {
      const Price px = side == Side::Buy ? mid + 3 : mid - 3;  // sweeps a few levels at most
      ops.push_back({OpKind::Aggress, side, next++, px, size(rng)});
    }
  }
  return ops;
}

template <class Engine>
inline void apply(Engine& e, const Op& op) {
  switch (op.kind) {
    case OpKind::Add:
      e.submit(op.id, op.side, OrderType::Limit, TimeInForce::GTC, op.price, op.qty);
      break;
    case OpKind::Cancel:
      e.cancel(op.id);
      break;
    case OpKind::Aggress:
      e.submit(op.id, op.side, OrderType::Limit, TimeInForce::IOC, op.price, op.qty);
      break;
  }
}

template <class Engine>
double throughput(const std::vector<Op>& ops, std::uint64_t& fills_out) {
  double best = 0;
  for (int rep = 0; rep < 3; ++rep) {
    CountingListener l;
    Engine e(l);
    const auto t0 = Clock::now();
    for (const Op& op : ops) apply(e, op);
    const auto t1 = Clock::now();
    const double secs = std::chrono::duration<double>(t1 - t0).count();
    best = std::max(best, static_cast<double>(ops.size()) / secs);
    fills_out = l.fills;
  }
  return best;
}

struct Pct {
  double p50, p90, p99, p999, max;
};

Pct percentiles(std::vector<std::uint32_t>& v) {
  if (v.empty()) return {0, 0, 0, 0, 0};
  std::sort(v.begin(), v.end());
  auto at = [&](double q) { return static_cast<double>(v[std::min(v.size() - 1, static_cast<std::size_t>(q * v.size()))]); };
  return {at(0.50), at(0.90), at(0.99), at(0.999), static_cast<double>(v.back())};
}

template <class Engine>
void latency(const char* name, const std::vector<Op>& ops, double clock_overhead_ns) {
  CountingListener l;
  Engine e(l);
  std::vector<std::uint32_t> lat[3];
  for (auto& v : lat) v.reserve(ops.size());
  const double scale = Stamp::ns_per_tick();
  for (const Op& op : ops) {
    const std::uint64_t t0 = Stamp::now();
    apply(e, op);
    const std::uint64_t t1 = Stamp::now();
    double ns = static_cast<double>(t1 - t0) * scale;
    ns = std::max(0.0, ns - clock_overhead_ns);
    lat[static_cast<int>(op.kind)].push_back(static_cast<std::uint32_t>(ns));
  }
  const char* kinds[3] = {"add (passive)", "cancel", "aggressive IOC"};
  std::printf("\n%s latency (ns via %s, timer overhead %.0f ns subtracted)\n", name, Stamp::name, clock_overhead_ns);
  std::printf("  %-16s %8s %8s %8s %8s %8s %10s\n", "op", "p50", "p90", "p99", "p99.9", "max", "count");
  for (int k = 0; k < 3; ++k) {
    const std::size_t count = lat[k].size();
    const Pct p = percentiles(lat[k]);
    std::printf("  %-16s %8.0f %8.0f %8.0f %8.0f %8.0f %10zu\n", kinds[k], p.p50, p.p90, p.p99, p.p999, p.max, count);
  }
}

// Smallest observable step of the timer, in ns.
double timer_resolution_ns() {
  const double scale = Stamp::ns_per_tick();
  double best = 1e9;
  for (int i = 0; i < 2000; ++i) {
    const std::uint64_t t0 = Stamp::now();
    std::uint64_t t1;
    do {
      t1 = Stamp::now();
    } while (t1 == t0);
    best = std::min(best, static_cast<double>(t1 - t0) * scale);
  }
  return best;
}

template <class Engine>
void batch_latency(const char* name, const std::vector<Op>& ops, std::size_t batch) {
  CountingListener l;
  Engine e(l);
  const double scale = Stamp::ns_per_tick();
  std::vector<std::uint32_t> per_op;
  per_op.reserve(ops.size() / batch + 1);
  for (std::size_t i = 0; i + batch <= ops.size(); i += batch) {
    const std::uint64_t t0 = Stamp::now();
    for (std::size_t j = i; j < i + batch; ++j) apply(e, ops[j]);
    const std::uint64_t t1 = Stamp::now();
    per_op.push_back(static_cast<std::uint32_t>(static_cast<double>(t1 - t0) * scale / static_cast<double>(batch)));
  }
  const Pct p = percentiles(per_op);
  std::printf("  %-16s %8.0f %8.0f %8.0f %8.0f %8.0f %10zu\n", name, p.p50, p.p90, p.p99, p.p999, p.max, per_op.size());
}

double measure_clock_overhead() {
  const double scale = Stamp::ns_per_tick();
  std::vector<double> v;
  v.reserve(200000);
  for (int i = 0; i < 200000; ++i) {
    const std::uint64_t t0 = Stamp::now();
    const std::uint64_t t1 = Stamp::now();
    v.push_back(static_cast<double>(t1 - t0) * scale);
  }
  std::sort(v.begin(), v.end());
  return v[v.size() / 2];
}

}  // namespace

int main(int argc, char** argv) {
  bool force_batch = false;
  std::vector<const char*> pos;
  for (int i = 1; i < argc; ++i) {
    if (std::string(argv[i]) == "--batch")
      force_batch = true;
    else
      pos.push_back(argv[i]);
  }
  const std::size_t n = pos.size() > 0 ? std::strtoull(pos[0], nullptr, 10) : 5'000'000;
  const std::uint64_t seed = pos.size() > 1 ? std::strtoull(pos[1], nullptr, 10) : 1;
  const std::size_t target = pos.size() > 2 ? std::strtoull(pos[2], nullptr, 10) : 20000;

  std::printf("Generating %zu operations (seed %llu, target book size %zu)...\n", n,
              static_cast<unsigned long long>(seed), target);
  const auto ops = make_workload(n, seed, target);

  std::uint64_t fills_fast = 0, fills_ref = 0;
  const double fast = throughput<MatchingEngine<CountingListener>>(ops, fills_fast);
  const double ref = throughput<ReferenceEngine<CountingListener>>(ops, fills_ref);

  std::printf("\nThroughput (best of 3)\n");
  std::printf("  MatchingEngine   : %8.2f M ops/s  (%.0f ns/op)\n", fast / 1e6, 1e9 / fast);
  std::printf("  ReferenceEngine  : %8.2f M ops/s  (%.0f ns/op)\n", ref / 1e6, 1e9 / ref);
  std::printf("  Speed-up         : %8.2fx\n", fast / ref);
  std::printf("  Fills            : %llu (fast) vs %llu (reference)%s\n", static_cast<unsigned long long>(fills_fast),
              static_cast<unsigned long long>(fills_ref), fills_fast == fills_ref ? "  [match]" : "  [MISMATCH]");

  const double resolution = timer_resolution_ns();
#ifdef TE_HAVE_TSC
  const bool coarse = false;  // TSC counts cycles; consecutive-read gaps are just read overhead
#else
  const bool coarse = resolution > 15.0;
#endif
  if (force_batch || coarse) {
    constexpr std::size_t kBatch = 64;
    std::printf("\nTimer resolution is %.1f ns (via %s), too coarse for single operations.\n", resolution, Stamp::name);
    std::printf("Latency per batch of %zu consecutive operations (ns per op):\n", kBatch);
    std::printf("  %-16s %8s %8s %8s %8s %8s %10s\n", "engine", "p50", "p90", "p99", "p99.9", "max", "batches");
    batch_latency<MatchingEngine<CountingListener>>("MatchingEngine", ops, kBatch);
    batch_latency<ReferenceEngine<CountingListener>>("ReferenceEngine", ops, kBatch);
  } else {
    const double overhead = measure_clock_overhead();
    latency<MatchingEngine<CountingListener>>("MatchingEngine", ops, overhead);
    latency<ReferenceEngine<CountingListener>>("ReferenceEngine", ops, overhead);
  }
  return fills_fast == fills_ref ? 0 : 1;
}
