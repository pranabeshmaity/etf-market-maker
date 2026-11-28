// ETF simulator tests: determinism, bookkeeping identities and invariants.

#include <cmath>

#include "etf/accounting.hpp"
#include "etf/basket.hpp"
#include "etf/simulator.hpp"
#include "test.hpp"

using namespace etf;

namespace {
SimConfig short_day(std::uint64_t seed) {
  SimConfig c;
  c.seed = seed;
  c.session_seconds = 1800;  // 30 minutes keeps the test fast
  return c;
}
}  // namespace

TEST(etf_basket_deterministic_and_starts_at_nav0) {
  SimConfig c;
  Basket a(c), b(c);
  CHECK(std::fabs(a.nav() - c.nav0) < 1e-9);
  for (int i = 0; i < 1000; ++i) {
    a.step();
    b.step();
  }
  CHECK_EQ(a.nav(), b.nav());
  CHECK(a.nav() != c.nav0);
}

TEST(etf_accounting_identity_holds_for_every_operation) {
  Accounting a;
  double nav = 100.0;
  a.etf_fill(+500, 99.99, nav, true, 0.002, 0.003);   // bought below NAV as maker
  a.etf_fill(-200, 100.02, nav, false, 0.002, 0.003); // sold above NAV as taker
  a.mark(0.05);
  nav += 0.05;
  a.hedge_trade(-300, nav, 0.6);
  a.mark(-0.10);
  nav -= 0.10;
  a.etf_fill(+10000, nav - 0.01, nav, true, 0.002, 0.003);
  a.hedge_trade(-10000, nav, 0.6);
  a.redeem(10000, 250.0);
  CHECK(std::fabs(a.identity_error(nav)) < 1e-9);
  CHECK_EQ(a.delta(), 0L);
  CHECK_EQ(a.redemptions, 1L);
  CHECK(std::fabs(a.edge - (500 * 0.01 + 200 * 0.02 + 10000 * 0.01)) < 1e-9);
}

TEST(etf_simulation_bookkeeping_and_invariants) {
  const SimResult r = Simulator(short_day(3)).run();
  CHECK(!r.fills.empty());
  CHECK(std::fabs(r.identity_error) < 1e-6);
  double sum = 0;
  for (double e : r.participant_edge) sum += e;
  CHECK(std::fabs(sum) < 1e-6);                 // edge at fill is zero-sum
  CHECK_EQ(r.acct.delta(), 0L);                 // flat at the close
  for (const TimePoint& p : r.series) {
    if (p.best_bid > 0 && p.best_ask > 0) CHECK(p.best_bid < p.best_ask);  // exchange never crossed
    if (p.mm_bid > 0 && p.mm_ask > 0) CHECK(p.mm_bid < p.mm_ask);
  }
  CHECK(r.acct.max_abs_etf <= r.cfg.mm_gross_limit + r.cfg.mm_arb_max + r.cfg.mm_quote_size * 4);
}

TEST(etf_simulation_is_deterministic_per_seed) {
  const SimResult a = Simulator(short_day(11)).run();
  const SimResult b = Simulator(short_day(11)).run();
  const SimResult c = Simulator(short_day(12)).run();
  CHECK_EQ(a.pnl(), b.pnl());
  CHECK_EQ(a.fills.size(), b.fills.size());
  CHECK(a.pnl() != c.pnl());
}

TEST(etf_no_flow_means_no_trades) {
  SimConfig c = short_day(5);
  c.noise_rate = 0;
  c.informed_rate = 0;
  c.rival_enabled = false;
  const SimResult r = Simulator(c).run();
  CHECK_EQ(r.trades, 0L);
  CHECK(std::fabs(r.pnl()) < 1e-9);
}

TEST(etf_informed_flow_is_adverse_to_the_market_maker) {
  SimConfig c = short_day(9);
  c.session_seconds = 3 * 3600;
  c.informed_rate = 1.0;
  const SimResult r = Simulator(c).run();
  // Informed fills look fine at the fill but lose money 5 s later.
  double at_fill = 0, later = 0;
  long shares = 0;
  const long h = std::lround(5.0 / c.dt);
  for (const MmFill& f : r.fills) {
    if (f.counterparty != kInformed) continue;
    const double px = static_cast<double>(f.price) * c.tick;
    at_fill += f.sign * (r.nav_path[static_cast<std::size_t>(f.step)] - px) * static_cast<double>(f.qty);
    const std::size_t k = static_cast<std::size_t>(std::min<long>(static_cast<long>(r.nav_path.size()) - 1, f.step + h));
    later += f.sign * (r.nav_path[k] - px) * static_cast<double>(f.qty);
    shares += f.qty;
  }
  CHECK(shares > 0);
  CHECK(later < at_fill);
  CHECK(later < 0);
}
