// Tests for the real-data backtest: regression, queue-position fill model and
// an end-to-end replay of a hand-built ITCH stream.

#include <cmath>
#include <random>
#include <string>
#include <vector>

#include "bt/etf_backtest.hpp"
#include "bt/ridge.hpp"
#include "bt/sim_order.hpp"
#include "itch/parser.hpp"
#include "itch/writer.hpp"
#include "test.hpp"

using namespace bt;

TEST(bt_ridge_recovers_known_coefficients) {
  std::mt19937_64 rng(1);
  std::normal_distribution<double> z(0, 1);
  const std::vector<double> truth = {0.5, -0.2, 0.3};
  std::vector<std::vector<double>> X;
  std::vector<double> y;
  for (int i = 0; i < 5000; ++i) {
    std::vector<double> row = {z(rng), z(rng), z(rng)};
    double v = 0.01 * z(rng);
    for (int j = 0; j < 3; ++j) v += truth[j] * row[j];
    X.push_back(row);
    y.push_back(v);
  }
  const RidgeFit f = ridge(X, y, 1e-6);
  for (int j = 0; j < 3; ++j) CHECK(std::fabs(f.beta[j] - truth[j]) < 0.01);
  CHECK(f.r2 > 0.99);
}

namespace {
// Real book with three bids at $10.00 (refs 1,2,3: 100, 200, 300 shares).
lob::OrderBook three_bids() {
  lob::OrderBook b;
  b.add(1, lob::Side::Buy, 100000, 100);
  b.add(2, lob::Side::Buy, 100000, 200);
  b.add(3, lob::Side::Buy, 100000, 300);
  b.add(9, lob::Side::Sell, 100100, 500);
  return b;
}
SimOrder our_bid(lob::Qty q = 100) {
  SimOrder o;
  o.side = lob::Side::Buy;
  o.price = 100000;
  o.qty = q;
  return o;
}
}  // namespace

TEST(bt_queue_joins_behind_everything_resting) {
  const lob::OrderBook b = three_bids();
  SimOrder o = our_bid();
  CHECK(o.activate(b, 0));
  CHECK_EQ(o.ahead, 600);
  CHECK_EQ(o.queue_at_join, 600);
}

TEST(bt_queue_ahead_shrinks_then_we_fill_when_order_behind_us_trades) {
  const lob::OrderBook b = three_bids();
  SimOrder o = our_bid();
  o.activate(b, 0);
  CHECK_EQ(o.on_exec(1, lob::Side::Buy, 100000, 100), 0);  // ahead order executes
  o.on_reduce(2, 50);                                       // ahead order partially cancels
  o.on_remove(3);                                           // ahead order deleted
  CHECK_EQ(o.ahead, 150);
  CHECK_EQ(o.on_exec(2, lob::Side::Buy, 100000, 150), 0);  // last ahead order consumed
  CHECK_EQ(o.ahead, 0);
  CHECK_EQ(o.on_exec(42, lob::Side::Buy, 100000, 60), 60);  // order 42 joined after us: we go first
  CHECK_EQ(o.fill_kind, 'Q');
  CHECK_EQ(o.qty, 40);
  CHECK(!o.done);
}

TEST(bt_queue_sweep_and_crossing_add_fill_us) {
  {
    const lob::OrderBook b = three_bids();
    SimOrder o = our_bid();
    o.activate(b, 0);
    CHECK_EQ(o.on_exec(77, lob::Side::Buy, 99900, 10), 100);  // trade below our bid: swept
    CHECK_EQ(o.fill_kind, 'S');
    CHECK(o.done);
  }
  {
    const lob::OrderBook b = three_bids();
    SimOrder o = our_bid();
    o.activate(b, 0);
    CHECK_EQ(o.on_add(lob::Side::Sell, 100100, 500), 0);   // ask above us: no trade
    CHECK_EQ(o.on_add(lob::Side::Sell, 100000, 30), 30);   // ask at our price: hits us
    CHECK_EQ(o.fill_kind, 'X');
    CHECK_EQ(o.on_exec(5, lob::Side::Sell, 100000, 10), 0); // contra-side executions ignored
  }
}

TEST(bt_post_only_rejects_crossing_orders) {
  const lob::OrderBook b = three_bids();
  SimOrder o;
  o.side = lob::Side::Buy;
  o.price = 100100;  // at the ask
  o.qty = 100;
  CHECK(!o.activate(b, 0));
  CHECK(o.done);
}

// A hand-built feed: an "ETF" that is exactly half stock A plus half stock B,
// requoted every second around a random walk.
namespace {
std::vector<std::uint8_t> basket_feed() {
  std::vector<std::uint8_t> buf;
  itch::Writer w(buf);
  w.stock_directory(0, 1, "ETF");
  w.stock_directory(0, 2, "AAA");
  w.stock_directory(0, 3, "BBB");
  std::mt19937_64 rng(5);
  std::normal_distribution<double> z(0, 1);
  double a = 100.0, b = 50.0;
  const double na = 0.5 * 100.0 / a, nb = 0.5 * 100.0 / b;  // ETF = $100 at start
  std::uint64_t ref = 1;
  std::uint64_t live[3][2] = {};
  auto quote = [&](std::uint64_t ts, std::uint16_t loc, const char* sym, double px) {
    const std::uint32_t mid = static_cast<std::uint32_t>(std::lround(px * 100)) * 100;  // whole cents
    for (int s = 0; s < 2; ++s)
      if (live[loc - 1][s]) w.del(ts, loc, live[loc - 1][s]);
    live[loc - 1][0] = ref;
    w.add(ts, loc, ref++, 'B', 500, sym, mid - 100);
    live[loc - 1][1] = ref;
    w.add(ts, loc, ref++, 'S', 500, sym, mid + 100);
  };
  const std::uint64_t t0 = hhmm(9, 30);
  for (int sec = 0; sec < 6 * 60; ++sec) {
    a *= std::exp(0.002 * z(rng));
    b *= std::exp(0.002 * z(rng));
    const std::uint64_t ts = t0 + static_cast<std::uint64_t>(sec) * kSec + 500 * kMs;
    quote(ts, 2, "AAA", a);
    quote(ts, 3, "BBB", b);
    quote(ts + 1000, 1, "ETF", na * a + nb * b);
  }
  return buf;
}

BacktestConfig basket_config() {
  BacktestConfig cfg;
  cfg.etf = "ETF";
  cfg.holdings = {"AAA", "BBB"};
  cfg.calib_start = hhmm(9, 30);
  cfg.calib_end = hhmm(9, 33);
  cfg.test_start = hhmm(9, 33);
  cfg.test_end = hhmm(9, 35);
  cfg.microprice_constituents = false;
  return cfg;
}

BacktestResult run(const BacktestConfig& cfg, const std::vector<std::uint8_t>& buf) {
  EtfBacktest bt(cfg);
  itch::Parser<EtfBacktest> p(bt);
  p.parse(buf.data(), buf.size());
  return bt.finish();
}
}  // namespace

// End to end: the backtest must learn the basket from the data and close every position.
TEST(bt_end_to_end_learns_basket_and_flattens) {
  const std::vector<std::uint8_t> buf = basket_feed();
  BacktestConfig cfg = basket_config();
  cfg.strategies = {{"naive", Signal::None, -1e9, 0.0, 100, 1000, 0},
                    {"comb", Signal::Combined, 0.0, 0.0, 100, 1000, 300},
                    {"pull_all", Signal::None, -1e9, 0.0, 100, 1000, 0, 1000}};
  const BacktestResult r = run(cfg, buf);

  CHECK(r.etf_found);
  CHECK_EQ(r.holdings_found, 2u);
  CHECK(r.signal.calibrated);
  CHECK(r.signal.r2_in > 0.8);
  // ETF return = 0.5 * rA + 0.5 * rB (equal dollar weights at the start).
  CHECK(std::fabs(r.signal.beta[0] - 0.5) < 0.1);
  CHECK(std::fabs(r.signal.beta[1] - 0.5) < 0.1);
  CHECK_EQ(r.strategies.size(), 3u);
  // Every level in this feed holds 500 shares, so a 1,000-share pull threshold never quotes.
  CHECK_EQ(r.strategies[2].fills.size(), 0u);
  CHECK_EQ(r.strategies[2].orders_sent, 0L);
  for (const StrategyResult& s : r.strategies) {
    CHECK_EQ(s.pos, 0);
    for (long n : s.stock_pos) CHECK_EQ(n, 0L);
    CHECK(std::isfinite(s.final_pnl));
  }
  CHECK(!r.series.empty());
}

// Cautious fill mode: with cross_fill = 0 a new contra order at our price never trades with us.
TEST(bt_cross_fill_zero_removes_crossing_fills) {
  const std::vector<std::uint8_t> buf = basket_feed();
  auto crosses = [](const BacktestResult& r) {
    long n = 0;
    for (const FillRecord& f : r.strategies[0].fills) n += f.kind == 'X';
    return n;
  };
  BacktestConfig cfg = basket_config();
  cfg.strategies = {{"naive", Signal::None, -1e9, 0.0, 100, 1000, 0}};
  const BacktestResult full = run(cfg, buf);
  cfg.cross_fill = 0.0;
  const BacktestResult none = run(cfg, buf);
  CHECK(crosses(full) > 0);
  CHECK_EQ(crosses(none), 0L);
  CHECK_EQ(none.strategies[0].pos, 0);
}
