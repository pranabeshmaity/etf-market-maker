#pragma once
// Agent-based simulation of an ETF market maker.
//
// The ETF trades on a price-time-priority exchange (lob::MatchingEngine).
// Each 50 ms step:
//   1. the basket moves and the market maker recomputes fair value (NAV)
//      from constituent prices; positions are marked to the new NAV;
//   2. noise traders arrive: they take liquidity (only within a tolerance of
//      what they think the ETF is worth) or post limit orders priced off a
//      *stale* NAV, so their orders are sometimes mispriced;
//      a rival liquidity provider, slower and inventory-blind, competes for
//      the same flow by re-quoting around a lagged NAV;
//   3. informed traders arrive: they know NAV a few seconds ahead and pick
//      off quotes that will be wrong (adverse selection);
//   4. the market maker:
//        a. takes resting orders mispriced vs NAV when the mispricing beats
//           its all-in cost: just the taker fee if the trade reduces its
//           risk, plus the basket hedge cost if it has to be hedged;
//        b. hedges accumulated net delta with the basket past a threshold;
//        c. when its gross ETF position hits a balance-sheet limit,
//           collapses offsetting ETF/basket positions through the issuer
//           (create/redeem whole creation units);
//        d. re-quotes bid/ask around a reservation price skewed by inventory.
// At the close it collapses whole units and hedges any residual delta.
// Because the MM reacts once per step, it is one step "slower" than the
// fastest informed flow, which is what makes adverse selection real.

#include <algorithm>
#include <cmath>
#include <optional>
#include <queue>
#include <random>
#include <utility>
#include <vector>

#include "etf/accounting.hpp"
#include "etf/basket.hpp"
#include "etf/config.hpp"
#include "lob/matching_engine.hpp"

namespace etf {

enum Owner : std::uint32_t { kNone = 0, kMM = 1, kNoise = 2, kInformed = 3, kRival = 4 };

struct MmFill {
  long step;
  int sign;           // +1 MM bought, -1 MM sold
  lob::Price price;   // ticks
  long qty;
  bool maker;
  std::uint32_t counterparty;
};

struct TimePoint {
  double t;           // seconds since open
  double nav;
  double best_bid, best_ask;  // $ (0 if side empty)
  double mm_bid, mm_ask;      // $ (0 if not quoting)
  long etf, hedge;
  double pnl, edge, inventory, fees_net, hedge_cost, cr_fees;
};

struct SimResult {
  SimConfig cfg;
  Accounting acct;
  std::vector<double> nav_path;  // NAV per step
  std::vector<MmFill> fills;
  std::vector<TimePoint> series;  // one point per second
  double participant_edge[5] = {0, 0, 0, 0, 0};  // $ edge at fill by owner (sums to ~0)
  long etf_volume = 0;
  long trades = 0;
  long mm_volume = 0;
  long arb_takes = 0;
  double identity_error = 0;

  double nav_open() const { return nav_path.front(); }
  double nav_close() const { return nav_path.back(); }
  double pnl() const { return acct.value(nav_close()); }
};

class Simulator {
 public:
  explicit Simulator(const SimConfig& c) : cfg_(c), listener_(this), engine_(listener_), rng_(c.seed) {}

  SimResult run() {
    const long steps = std::lround(cfg_.session_seconds / cfg_.dt);
    res_.cfg = cfg_;

    // Pass 1: NAV path (informed traders peek into it; noise traders use a lagged copy).
    {
      Basket b(cfg_);
      res_.nav_path.reserve(static_cast<std::size_t>(steps) + 1);
      res_.nav_path.push_back(b.nav());
      for (long k = 1; k <= steps; ++k) {
        b.step();
        res_.nav_path.push_back(b.nav());
      }
    }

    // Pass 2: live market. The MM computes NAV from live constituents.
    Basket live(cfg_);
    nav_ = live.nav();
    double prev_nav = nav_;
    const long stale = std::lround(cfg_.noise_stale_seconds / cfg_.dt);
    const long horizon = std::lround(cfg_.informed_horizon_seconds / cfg_.dt);
    const long per_second = std::lround(1.0 / cfg_.dt);
    const long rival_lag = std::lround(cfg_.rival_latency_seconds / cfg_.dt);
    const long rival_every = std::max(1L, std::lround(cfg_.rival_refresh_seconds / cfg_.dt));
    std::poisson_distribution<int> noise_n(cfg_.noise_rate * cfg_.dt), inf_n(cfg_.informed_rate * cfg_.dt);

    for (step_ = 1; step_ <= steps; ++step_) {
      live.step();
      nav_ = live.nav();
      acct().mark(nav_ - prev_nav);
      prev_nav = nav_;

      expire_noise_orders();
      for (int i = noise_n(rng_); i > 0; --i) noise_trader(res_.nav_path[static_cast<std::size_t>(std::max(0L, step_ - stale))]);
      for (int i = inf_n(rng_); i > 0; --i)
        informed_trader(res_.nav_path[static_cast<std::size_t>(std::min(steps, step_ + horizon))]);
      if (cfg_.rival_enabled && step_ % rival_every == 0)
        rival(res_.nav_path[static_cast<std::size_t>(std::max(0L, step_ - rival_lag))]);
      market_maker();

      if (step_ % per_second == 0) record();
    }
    if (cfg_.mm_flat_at_close) {
      collapse_units();
      if (acct().delta() != 0) acct().hedge_trade(-acct().delta(), nav_, cost_bps());
      record();
    }
    res_.identity_error = acct().identity_error(nav_);
    return std::move(res_);
  }

  // ---- exchange callbacks ---------------------------------------------------
  void on_fill(const lob::Fill& f) {
    res_.etf_volume += f.qty;
    ++res_.trades;
    const double px = static_cast<double>(f.price) * cfg_.tick;
    const double q = static_cast<double>(f.qty);
    const std::uint32_t buyer = f.taker_side == lob::Side::Buy ? f.taker_owner : f.maker_owner;
    const std::uint32_t seller = f.taker_side == lob::Side::Buy ? f.maker_owner : f.taker_owner;
    res_.participant_edge[buyer] += (nav_ - px) * q;
    res_.participant_edge[seller] += (px - nav_) * q;

    bool maker;
    lob::Side mm_side;
    std::uint32_t cp;
    if (f.maker_owner == kMM) {
      maker = true;
      mm_side = lob::opposite(f.taker_side);
      cp = f.taker_owner;
    } else if (f.taker_owner == kMM) {
      maker = false;
      mm_side = f.taker_side;
      cp = f.maker_owner;
    } else {
      return;
    }
    const long signed_qty = mm_side == lob::Side::Buy ? f.qty : -f.qty;
    acct().etf_fill(signed_qty, px, nav_, maker, cfg_.maker_rebate, cfg_.taker_fee);
    res_.mm_volume += f.qty;
    res_.fills.push_back({step_, mm_side == lob::Side::Buy ? 1 : -1, f.price, static_cast<long>(f.qty), maker, cp});
  }

 private:
  struct Listener : lob::NullListener {
    explicit Listener(Simulator* s) : sim(s) {}
    Simulator* sim;
    void on_fill(const lob::Fill& f) { sim->on_fill(f); }
  };

  struct Quote {
    lob::OrderId id = 0;
  };

  Accounting& acct() { return res_.acct; }
  const lob::OrderBook& book() const { return engine_.book(); }
  double cost_bps() const { return cfg_.basket_half_spread_bps + cfg_.basket_fee_bps; }
  lob::Price to_ticks_floor(double usd) const { return static_cast<lob::Price>(std::floor(usd / cfg_.tick + 1e-9)); }
  lob::Price to_ticks_ceil(double usd) const { return static_cast<lob::Price>(std::ceil(usd / cfg_.tick - 1e-9)); }

  // Best price on `side` excluding the market maker's own quote.
  std::optional<std::pair<lob::Price, lob::Qty>> best_other(lob::Side side) const {
    const lob::Order* own = nullptr;
    const Quote& q = side == lob::Side::Buy ? bid_ : ask_;
    if (q.id) own = book().find(q.id);
    std::optional<std::pair<lob::Price, lob::Qty>> out;
    book().for_each_level(
        side,
        [&](const lob::Level& l) {
          if (out) return;
          const lob::Qty other = l.total - ((own && own->price == l.price) ? own->qty : 0);
          if (other > 0) out = std::make_pair(l.price, other);
        },
        3);
    return out;
  }

  // ---- agents ---------------------------------------------------------------

  void noise_trader(double stale_nav) {
    const lob::Side side = (rng_() & 1) ? lob::Side::Buy : lob::Side::Sell;
    const long qty = cfg_.noise_lot * (1 + static_cast<long>(rng_() % 10));
    const lob::OrderId id = next_id_++;
    if (std::uniform_real_distribution<double>(0, 1)(rng_) < cfg_.noise_market_frac) {
      // Marketable limit: pays at most `tol` through its own (stale) value.
      const double tol = std::exponential_distribution<double>(1.0 / cfg_.noise_take_tolerance)(rng_);
      const lob::Price limit = side == lob::Side::Buy ? to_ticks_floor(stale_nav + tol) : to_ticks_ceil(stale_nav - tol);
      engine_.submit(id, side, lob::OrderType::Limit, lob::TimeInForce::IOC, limit, qty, kNoise);
      return;
    }
    const lob::Price depth = std::geometric_distribution<int>(0.4)(rng_);
    const lob::Price px = side == lob::Side::Buy ? to_ticks_floor(stale_nav) - depth : to_ticks_ceil(stale_nav) + depth;
    if (engine_.submit(id, side, lob::OrderType::Limit, lob::TimeInForce::GTC, px, qty, kNoise).rested > 0) {
      const double life = std::exponential_distribution<double>(1.0 / cfg_.noise_lifetime_seconds)(rng_);
      expiries_.push({step_ + std::max(1L, std::lround(life / cfg_.dt)), id});
    }
  }

  void expire_noise_orders() {
    while (!expiries_.empty() && expiries_.top().first <= step_) {
      const lob::OrderId id = expiries_.top().second;
      expiries_.pop();
      if (book().contains(id)) engine_.cancel(id);
    }
  }

  void informed_trader(double future_nav) {
    const auto ask = book().best_level(lob::Side::Sell);
    const auto bid = book().best_level(lob::Side::Buy);
    if (ask && future_nav - static_cast<double>(ask->price) * cfg_.tick > cfg_.informed_threshold) {
      engine_.submit(next_id_++, lob::Side::Buy, lob::OrderType::Limit, lob::TimeInForce::IOC, ask->price,
                     cfg_.informed_size, kInformed);
    } else if (bid && static_cast<double>(bid->price) * cfg_.tick - future_nav > cfg_.informed_threshold) {
      engine_.submit(next_id_++, lob::Side::Sell, lob::OrderType::Limit, lob::TimeInForce::IOC, bid->price,
                     cfg_.informed_size, kInformed);
    }
  }

  // Competitor: cancels and re-posts both sides around a lagged NAV, losing
  // queue priority every time (post-only, never crosses).
  void rival(double lagged_nav) {
    for (lob::OrderId& id : rival_ids_)
      if (id && book().contains(id)) engine_.cancel(id);
    lob::Price bid = to_ticks_floor(lagged_nav - cfg_.rival_half_spread);
    lob::Price ask = to_ticks_ceil(lagged_nav + cfg_.rival_half_spread);
    if (const auto a = book().best_ask()) bid = std::min(bid, *a - 1);
    if (const auto b = book().best_bid()) ask = std::max(ask, *b + 1);
    rival_ids_[0] = next_id_++;
    engine_.submit(rival_ids_[0], lob::Side::Buy, lob::OrderType::Limit, lob::TimeInForce::GTC, bid, cfg_.rival_size, kRival);
    rival_ids_[1] = next_id_++;
    engine_.submit(rival_ids_[1], lob::Side::Sell, lob::OrderType::Limit, lob::TimeInForce::GTC, ask, cfg_.rival_size, kRival);
  }

  // ---- market maker ---------------------------------------------------------

  void market_maker() {
    arbitrage(lob::Side::Sell);  // cheap offers: buy ETF, sell basket
    arbitrage(lob::Side::Buy);   // rich bids: sell ETF, buy basket

    const long d = acct().delta();
    if (std::labs(d) > cfg_.mm_hedge_threshold) acct().hedge_trade(-d, nav_, cost_bps());

    if (std::labs(acct().etf) >= cfg_.mm_gross_limit) collapse_units();

    requote();
  }

  // Create/redeem whole creation units against offsetting basket positions.
  void collapse_units() {
    const long cu = cfg_.creation_unit;
    while (acct().etf >= cu && acct().hedge <= -cu) acct().redeem(cu, cfg_.creation_fee);
    while (acct().etf <= -cu && acct().hedge >= cu) acct().create(cu, cfg_.creation_fee);
  }

  void arbitrage(lob::Side resting_side) {
    const auto best = best_other(resting_side);
    if (!best) return;
    const lob::Side take_side = lob::opposite(resting_side);
    const double px = static_cast<double>(best->first) * cfg_.tick;
    const double mispricing = take_side == lob::Side::Buy ? nav_ - px : px - nav_;  // $ per share
    const long d = acct().delta();
    const bool reduces_risk = (take_side == lob::Side::Buy && d < 0) || (take_side == lob::Side::Sell && d > 0);
    const double hedge_cost = nav_ * cost_bps() / 1e4;

    lob::Qty qty = std::min<lob::Qty>(best->second, cfg_.mm_arb_max);
    bool hedge_after = false;
    if (reduces_risk && mispricing > cfg_.taker_fee + cfg_.mm_arb_edge) {
      qty = std::min<lob::Qty>(qty, std::labs(d));  // cheap: no hedge needed
    } else if (mispricing > cfg_.taker_fee + hedge_cost + cfg_.mm_arb_edge) {
      hedge_after = true;  // pure arbitrage: buy ETF / sell basket (or reverse)
    } else {
      return;
    }
    const auto r = engine_.submit(next_id_++, take_side, lob::OrderType::Limit, lob::TimeInForce::IOC, best->first, qty, kMM);
    if (r.filled > 0) {
      ++res_.arb_takes;
      if (hedge_after) acct().hedge_trade(take_side == lob::Side::Buy ? -r.filled : r.filled, nav_, cost_bps());
    }
  }

  void requote() {
    const long d = acct().delta();
    const double r = nav_ - cfg_.mm_skew * static_cast<double>(d);  // reservation price
    lob::Price bid = to_ticks_floor(r - cfg_.mm_half_spread);
    lob::Price ask = to_ticks_ceil(r + cfg_.mm_half_spread);
    if (ask <= bid) ask = bid + 1;
    // Post-only: never cross someone else's resting order.
    if (const auto oa = best_other(lob::Side::Sell)) bid = std::min(bid, oa->first - 1);
    if (const auto ob = best_other(lob::Side::Buy)) ask = std::max(ask, ob->first + 1);

    const bool want_bid = d < cfg_.mm_max_delta;
    const bool want_ask = d > -cfg_.mm_max_delta;
    // Move the side that is getting out of the way first, so the new bid
    // never trades against our own stale ask (or vice versa).
    const lob::Order* cur_ask = ask_.id ? book().find(ask_.id) : nullptr;
    if (cur_ask && bid >= cur_ask->price) {
      update(ask_, lob::Side::Sell, ask, want_ask);
      update(bid_, lob::Side::Buy, bid, want_bid);
    } else {
      update(bid_, lob::Side::Buy, bid, want_bid);
      update(ask_, lob::Side::Sell, ask, want_ask);
    }
  }

  void update(Quote& q, lob::Side side, lob::Price px, bool want) {
    const lob::Order* cur = q.id ? book().find(q.id) : nullptr;
    if (!want) {
      if (cur) engine_.cancel(q.id);
      q.id = 0;
      return;
    }
    if (cur) {
      if (cur->price == px && cur->qty * 4 >= cfg_.mm_quote_size) return;  // keep queue priority
      engine_.modify(q.id, px, cfg_.mm_quote_size);
      return;
    }
    q.id = next_id_++;
    engine_.submit(q.id, side, lob::OrderType::Limit, lob::TimeInForce::GTC, px, cfg_.mm_quote_size, kMM);
  }

  void record() {
    TimePoint p{};
    p.t = static_cast<double>(step_) * cfg_.dt;
    p.nav = nav_;
    const auto t = book().top();
    p.best_bid = t.bid ? static_cast<double>(*t.bid) * cfg_.tick : 0;
    p.best_ask = t.ask ? static_cast<double>(*t.ask) * cfg_.tick : 0;
    const lob::Order* b = bid_.id ? book().find(bid_.id) : nullptr;
    const lob::Order* a = ask_.id ? book().find(ask_.id) : nullptr;
    p.mm_bid = b ? static_cast<double>(b->price) * cfg_.tick : 0;
    p.mm_ask = a ? static_cast<double>(a->price) * cfg_.tick : 0;
    const Accounting& ac = res_.acct;
    p.etf = ac.etf;
    p.hedge = ac.hedge;
    p.pnl = ac.value(nav_);
    p.edge = ac.edge;
    p.inventory = ac.inventory;
    p.fees_net = ac.rebates - ac.taker_fees;
    p.hedge_cost = ac.hedge_cost;
    p.cr_fees = ac.cr_fees;
    res_.series.push_back(p);
  }

  SimConfig cfg_;
  Listener listener_;
  lob::MatchingEngine<Listener> engine_;
  std::mt19937_64 rng_;
  SimResult res_;
  long step_ = 0;
  double nav_ = 0;
  lob::OrderId next_id_ = 1;
  Quote bid_, ask_;
  lob::OrderId rival_ids_[2] = {0, 0};
  using Expiry = std::pair<long, lob::OrderId>;
  std::priority_queue<Expiry, std::vector<Expiry>, std::greater<Expiry>> expiries_;
};

}  // namespace etf
