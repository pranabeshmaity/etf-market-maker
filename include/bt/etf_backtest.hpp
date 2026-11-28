#pragma once
// Event-driven backtest of ETF market making on real NASDAQ ITCH 5.0 data.
//
// One pass over the capture rebuilds the ETF's and its holdings' order books
// (itch::BookBuilder) and, on a fixed time grid, does three things:
//
// 1. Fair value. During a calibration window it samples 1-second log returns
//    and fits ETF returns on constituent returns (ridge regression), which
//    learns the basket weights from data instead of hard-coding them. After
//    that, the basket index is L(t) = sum_i beta_i * ln mid_i(t), the basis
//    b(t) = ln mid_ETF(t) - L(t) is tracked with a slow EMA (it absorbs the
//    holdings we do not model), and fair value is FV = exp(L + EMA(b)).
//    The ETF trades in 1-cent ticks, so its mid moves in big discrete steps;
//    the queue imbalance at the touch says which way the next step is more
//    likely to go. The microprice (bid and ask weighted by the opposite
//    queue sizes) captures that, and is used for the constituents and as a
//    second signal for the ETF itself:
//      basket signal    = ln FV_basket - ln mid
//      imbalance signal = (microprice - mid) / mid
//      combined         = basket + imbalance
//    All in bps; positive means "the ETF should trade higher".
//
// 2. Signal evaluation (out of sample): does the signal predict the ETF's
//    next move? Correlation with forward returns, conditional means, and the
//    out-of-sample R^2 of the basket model.
//
// 3. Market making. Several strategies run side by side on the same replay,
//    each with its own simulated orders (bt::SimOrder: L3 queue position,
//    order-entry latency, post-only) and its own PnL:
//      - naive:    always join the best bid and offer;
//      - skew:     join, but skew by inventory around the mid;
//      - fv*:      quote a side only if fair value says it has edge,
//                  optionally hedging inventory with the basket at real
//                  constituent bid/ask prices.
//    Everything is strictly causal: decisions at time T only see messages
//    with timestamps <= T, and orders reach the book `latency` later.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

#include "bt/ridge.hpp"
#include "bt/sim_order.hpp"
#include "itch/book_builder.hpp"
#include "itch/messages.hpp"

namespace bt {

inline constexpr std::uint64_t kSec = 1'000'000'000ULL;
inline constexpr std::uint64_t kMs = 1'000'000ULL;
inline std::uint64_t hhmm(int h, int m, int s = 0) {
  return static_cast<std::uint64_t>(h * 3600 + m * 60 + s) * kSec;
}
inline constexpr double kPx = 1e-4;  // ITCH price unit in $

enum class Signal : int { None = 0, Basket = 1, Imbalance = 2, Combined = 3 };

struct StrategyParams {
  std::string name;
  Signal signal = Signal::Combined;  // reference price = mid adjusted by this signal
  double edge = 0.0;           // $ the reference must clear our quote by (-inf = always quote)
  double skew = 0.0;           // $ shift of reference per share of net position
  lob::Qty quote_size = 100;
  lob::Qty max_position = 2000;
  lob::Qty hedge_threshold = 0;  // hedge net position with the basket beyond this (0 = never)
  lob::Qty pull_below = 0;  // cancel (and don't join) when our price level holds fewer real shares (0 = off)
};

struct BacktestConfig {
  std::string etf = "QQQ";
  std::vector<std::string> holdings;
  std::uint64_t calib_start = hhmm(9, 35), calib_end = hhmm(10, 0);
  std::uint64_t test_start = hhmm(10, 0), test_end = hhmm(15, 55);
  std::uint64_t tick_ns = 10 * kMs;     // decision / sampling grid
  std::uint64_t latency_ns = 200'000;   // order entry and cancel latency (200 us)
  double basis_tau_seconds = 60;
  double ridge_lambda = 1e-3;
  bool microprice_constituents = true;  // basket index from constituent microprices (else mids)
  double maker_rebate = 0.0020;  // $/share for providing liquidity
  double taker_fee = 0.0030;     // $/share for taking liquidity
  // Share of a new contra order at our price that trades with us. 1 = all of it;
  // 0 = assume every such order was post-only and would have been rejected.
  double cross_fill = 1.0;
  std::vector<StrategyParams> strategies;
};

struct FillRecord {
  std::uint64_t t;
  int sign;  // +1 bought, -1 sold
  lob::Price price;
  lob::Qty qty;
  double mid;  // ETF mid at the fill ($)
  double fv;   // fair value at the fill ($)
  lob::Qty queue_at_join;
  std::uint64_t wait_ns;
  char kind;   // 'Q' an order behind us traded, 'S' market traded through us, 'X' contra order crossed us
  bool alone;  // every real order at our price had already left: we were the last one at the level
};

struct StrategyResult {
  StrategyParams params;
  std::vector<FillRecord> fills;
  double cash = 0;
  lob::Qty pos = 0;
  lob::Qty hedge_equiv = 0;  // ETF-equivalent shares hedged with the basket
  std::vector<long> stock_pos;
  double rebates = 0, taker_fees = 0, crossing_cost = 0, capture_vs_mid = 0, capture_vs_fv = 0;
  long orders_sent = 0, rejects = 0, hedges = 0, pulls = 0;
  lob::Qty max_abs_pos = 0;
  double final_pnl = 0;
  std::vector<double> pnl_series;  // one value per second of the test window

  lob::Qty net() const { return pos + hedge_equiv; }
  lob::Qty shares_filled() const {
    lob::Qty s = 0;
    for (const FillRecord& f : fills) s += f.qty;
    return s;
  }
};

// Out-of-sample predictive power of one signal vs forward ETF mid returns.
struct SignalEval {
  std::string name;
  double sd_bps = 0;
  double corr[3] = {0, 0, 0};      // vs forward 1 s, 5 s, 30 s returns
  double spread[3] = {0, 0, 0};    // mean fwd return (bps) when signal > +th minus when < -th
  double hit[3] = {0, 0, 0};       // P(next nonzero move has the signal's sign | |signal| > th)
  std::size_t n_signals = 0;       // samples with |signal| > th
};

struct SignalStats {
  bool calibrated = false;
  std::size_t calib_samples = 0;
  double r2_in = 0, r2_out = 0, beta_sum = 0;
  std::vector<double> beta;
  std::vector<std::string> names;
  std::size_t n = 0;                // samples on the 100 ms grid
  double threshold_bps = 0.25;      // ~half a cent on a $190 ETF
  SignalEval eval[3];               // basket, imbalance, combined
};

struct SeriesPoint {
  std::uint64_t t;
  double mid, fv, signal_bps;
};

struct BacktestResult {
  BacktestConfig cfg;
  std::vector<StrategyResult> strategies;
  SignalStats signal;
  std::vector<SeriesPoint> series;  // once per second in the test window
  std::vector<double> mid_grid;     // ETF mid on the tick grid from calib_start (for markouts)
  std::uint64_t grid_start = 0;
  std::uint64_t first_ts = 0, last_ts = 0;
  std::uint64_t messages = 0;
  bool etf_found = false;
  std::size_t holdings_found = 0;
  long etf_volume_test = 0;  // shares executed in the ETF on the exchange during the test window

  double mid_at(std::uint64_t t) const {
    if (mid_grid.empty() || t < grid_start) return std::numeric_limits<double>::quiet_NaN();
    std::size_t i = static_cast<std::size_t>((t - grid_start) / cfg.tick_ns);
    if (i >= mid_grid.size()) i = mid_grid.size() - 1;
    return mid_grid[i];
  }
};

class EtfBacktest {
 public:
  explicit EtfBacktest(BacktestConfig cfg) : cfg_(std::move(cfg)), loc_index_(65536, -1) {
    res_.cfg = cfg_;
    for (const StrategyParams& p : cfg_.strategies) {
      Strat s;
      s.r.params = p;
      s.r.stock_pos.assign(cfg_.holdings.size(), 0);
      strats_.push_back(std::move(s));
    }
    hold_loc_.assign(cfg_.holdings.size(), 0);
    res_.grid_start = std::min(cfg_.calib_start, cfg_.test_start);
    next_tick_ = res_.grid_start;
  }

  // ---- ITCH handlers ---------------------------------------------------------

  void on(const itch::StockDirectory& m) {
    bb_.on(m);
    const std::string sym(m.stock.view());
    if (sym == cfg_.etf) {
      etf_loc_ = m.h.locate;
      res_.etf_found = true;
    }
    for (std::size_t i = 0; i < cfg_.holdings.size(); ++i)
      if (sym == cfg_.holdings[i]) {
        hold_loc_[i] = m.h.locate;
        loc_index_[m.h.locate] = static_cast<int>(i);
        ++res_.holdings_found;
      }
  }

  void on(const itch::AddOrder& m) {
    advance(m.h.timestamp);
    if (m.h.locate == etf_loc_ && etf_loc_) etf_add(m.side == 'B' ? lob::Side::Buy : lob::Side::Sell, m.price, m.shares);
    bb_.on(m);
  }

  void on(const itch::OrderExecuted& m) {
    advance(m.h.timestamp);
    if (m.h.locate == etf_loc_ && etf_loc_) etf_exec(m.order_ref, m.shares);
    bb_.on(m);
    if (m.h.locate == etf_loc_ && etf_loc_) check_pull();
  }

  void on(const itch::OrderExecutedWithPrice& m) {
    advance(m.h.timestamp);
    if (m.h.locate == etf_loc_ && etf_loc_) etf_exec(m.order_ref, m.shares);
    bb_.on(m);
    if (m.h.locate == etf_loc_ && etf_loc_) check_pull();
  }

  void on(const itch::OrderCancel& m) {
    advance(m.h.timestamp);
    if (m.h.locate == etf_loc_ && etf_loc_)
      for_each_order([&](SimOrder& o) { o.on_reduce(m.order_ref, m.shares); });
    bb_.on(m);
    if (m.h.locate == etf_loc_ && etf_loc_) check_pull();
  }

  void on(const itch::OrderDelete& m) {
    advance(m.h.timestamp);
    if (m.h.locate == etf_loc_ && etf_loc_) for_each_order([&](SimOrder& o) { o.on_remove(m.order_ref); });
    bb_.on(m);
    if (m.h.locate == etf_loc_ && etf_loc_) check_pull();
  }

  void on(const itch::OrderReplace& m) {
    advance(m.h.timestamp);
    if (m.h.locate == etf_loc_ && etf_loc_) {
      const lob::OrderBook* b = book(etf_loc_);
      const lob::Order* o = b ? b->find(m.orig_ref) : nullptr;
      for_each_order([&](SimOrder& so) { so.on_remove(m.orig_ref); });  // replace loses priority
      if (o) etf_add(o->side, m.price, m.shares);  // the new order may cross our quote
    }
    bb_.on(m);
    if (m.h.locate == etf_loc_ && etf_loc_) check_pull();
  }

  void on(const itch::Trade& m) {
    advance(m.h.timestamp);
    bb_.on(m);
  }

  // Call after the last message: flattens and computes statistics.
  BacktestResult finish() {
    if (!flattened_) {
      for (Strat& s : strats_) flatten(s);
      flattened_ = true;
    }
    for (Strat& s : strats_) {
      s.r.final_pnl = s.r.cash;
      res_.strategies.push_back(std::move(s.r));
    }
    analyse_signal();
    res_.last_ts = now_;
    return std::move(res_);
  }

 private:
  struct Strat {
    StrategyResult r;
    std::vector<SimOrder> bids, asks;
  };

  const lob::OrderBook* book(std::uint16_t loc) const { return bb_.stock(loc).book.get(); }

  // Mid of a stock's book in $, or NaN if one side is missing / implausible.
  double mid(std::uint16_t loc) const {
    const lob::OrderBook* b = loc ? book(loc) : nullptr;
    if (!b) return std::numeric_limits<double>::quiet_NaN();
    const auto t = b->top();
    if (!t.bid || !t.ask || *t.ask <= *t.bid) return std::numeric_limits<double>::quiet_NaN();
    const double m = 0.5 * static_cast<double>(*t.bid + *t.ask) * kPx;
    if (static_cast<double>(*t.ask - *t.bid) * kPx > 0.005 * m) return std::numeric_limits<double>::quiet_NaN();
    return m;
  }

  // Microprice: bid and ask weighted by the opposite queue sizes, so a thin
  // ask queue pulls the estimate toward the ask.
  double micro(std::uint16_t loc) const {
    const lob::OrderBook* b = loc ? book(loc) : nullptr;
    if (!b) return std::numeric_limits<double>::quiet_NaN();
    const auto t = b->top();
    if (!t.bid || !t.ask || *t.ask <= *t.bid || t.bid_qty <= 0 || t.ask_qty <= 0)
      return std::numeric_limits<double>::quiet_NaN();
    const double bq = static_cast<double>(t.bid_qty), aq = static_cast<double>(t.ask_qty);
    return (static_cast<double>(*t.bid) * aq + static_cast<double>(*t.ask) * bq) / (aq + bq) * kPx;
  }

  template <class F>
  void for_each_order(F&& f) {
    for (Strat& s : strats_) {
      for (SimOrder& o : s.bids) f(o);
      for (SimOrder& o : s.asks) f(o);
    }
  }

  // ---- ETF events -> simulated fills ----------------------------------------

  void etf_exec(std::uint64_t ref, std::uint32_t shares) {
    const lob::OrderBook* b = book(etf_loc_);
    const lob::Order* o = b ? b->find(ref) : nullptr;
    if (!o) return;
    const lob::Side side = o->side;
    const lob::Price px = o->price;
    if (now_ >= cfg_.test_start && now_ < cfg_.test_end) res_.etf_volume_test += shares;
    for (Strat& s : strats_) {
      for (SimOrder& so : side == lob::Side::Buy ? s.bids : s.asks) {
        const lob::Qty f = so.on_exec(ref, side, px, shares);
        if (f > 0) record_fill(s, so, f);
      }
    }
  }

  void etf_add(lob::Side side, lob::Price px, lob::Qty shares) {
    if (cfg_.cross_fill < 1.0)
      shares = static_cast<lob::Qty>(std::floor(static_cast<double>(shares) * std::max(0.0, cfg_.cross_fill)));
    if (shares <= 0) return;
    for (Strat& s : strats_)
      for (SimOrder& so : side == lob::Side::Buy ? s.asks : s.bids) {
        const lob::Qty f = so.on_add(side, px, shares);
        if (f > 0) record_fill(s, so, f);
      }
  }

  void record_fill(Strat& s, const SimOrder& so, lob::Qty q) {
    const int sign = so.side == lob::Side::Buy ? 1 : -1;
    const double px = static_cast<double>(so.price) * kPx;
    const double m = mid(etf_loc_);
    const lob::OrderBook* b = book(etf_loc_);
    const bool alone = !b || !b->level_at(so.side, so.price);
    StrategyResult& r = s.r;
    r.pos += sign * q;
    r.cash -= sign * static_cast<double>(q) * px;
    const double rebate = static_cast<double>(q) * cfg_.maker_rebate;
    r.cash += rebate;
    r.rebates += rebate;
    if (!std::isnan(m)) r.capture_vs_mid += sign * (m - px) * static_cast<double>(q);
    if (fv_valid_) r.capture_vs_fv += sign * (fv_ - px) * static_cast<double>(q);
    r.fills.push_back({now_, sign, so.price, q, m, fv_valid_ ? fv_ : m, so.queue_at_join, now_ - so.joined_at,
                       so.fill_kind, alone});
    r.max_abs_pos = std::max(r.max_abs_pos, std::abs(r.net()));
  }

  // ---- clock ----------------------------------------------------------------

  void advance(std::uint64_t ts) {
    if (!res_.first_ts) res_.first_ts = ts;
    ++res_.messages;
    while (next_tick_ <= ts) {
      process_pending(next_tick_);
      tick(next_tick_);
      next_tick_ += cfg_.tick_ns;
    }
    process_pending(ts);
    now_ = ts;
  }

  void process_pending(std::uint64_t t) {
    const lob::OrderBook* b = etf_loc_ ? book(etf_loc_) : nullptr;
    for (Strat& s : strats_) {
      for (auto* list : {&s.bids, &s.asks}) {
        for (SimOrder& o : *list) {
          if (!o.done && !o.live && o.activate_at <= t && b) {
            if (!o.activate(*b, o.activate_at)) ++s.r.rejects;
          }
          if (!o.done && o.cancel_at <= t) {
            o.done = true;
            o.live = false;
          }
        }
        list->erase(std::remove_if(list->begin(), list->end(), [](const SimOrder& o) { return o.done; }), list->end());
      }
    }
  }

  void tick(std::uint64_t T) {
    const double q = mid(etf_loc_);
    if (!std::isnan(q)) last_mid_ = q;
    res_.mid_grid.push_back(last_mid_);

    const std::size_t k = cfg_.holdings.size();
    lnS_.assign(k, 0.0);
    bool all_valid = !std::isnan(q);
    for (std::size_t i = 0; i < k && all_valid; ++i) {
      const double m = cfg_.microprice_constituents ? micro(hold_loc_[i]) : mid(hold_loc_[i]);
      if (std::isnan(m)) all_valid = false;
      lnS_[i] = std::log(m);
    }
    const double q_micro = micro(etf_loc_);

    // 1. calibration samples and fit
    if (T >= cfg_.calib_start && T < cfg_.calib_end && (T - cfg_.calib_start) % kSec == 0 && all_valid) {
      calib_lnQ_.push_back(std::log(q));
      calib_lnS_.push_back(lnS_);
    }
    if (!calibrated_ && !calib_failed_ && T >= cfg_.calib_end) fit();

    // 2. fair value
    fv_valid_ = false;
    if (calibrated_ && all_valid) {
      double L = 0;
      for (std::size_t i = 0; i < k; ++i) L += beta_[i] * lnS_[i];
      const double basis = std::log(q) - L;
      if (!have_basis_) {
        ema_basis_ = basis;
        have_basis_ = true;
      } else {
        const double dt = static_cast<double>(T - last_basis_t_) / 1e9;
        const double a = 1.0 - std::exp(-dt / cfg_.basis_tau_seconds);
        ema_basis_ += a * (basis - ema_basis_);
      }
      last_basis_t_ = T;
      sig_basket_ = 1e4 * (ema_basis_ - basis);
      sig_imb_ = std::isnan(q_micro) ? 0.0 : 1e4 * (q_micro - q) / q;
      fv_valid_ = true;
      fv_ = q * std::exp((sig_basket_ + sig_imb_) / 1e4);  // combined fair value
      if (T >= cfg_.test_start && T < cfg_.test_end) {
        if ((T - cfg_.test_start) % (100 * kMs) == 0) {
          sig_[0].push_back(sig_basket_);
          sig_[1].push_back(sig_imb_);
          sig_[2].push_back(sig_basket_ + sig_imb_);
          sig_lnQ_.push_back(std::log(q));
        }
        if ((T - cfg_.test_start) % kSec == 0) {
          oos_lnQ_.push_back(std::log(q));
          oos_L_.push_back(L);
        }
      }
    }

    // 3. strategies
    if (T >= cfg_.test_start && T < cfg_.test_end && !std::isnan(q)) {
      for (Strat& s : strats_) decide(s, T, q);
      if ((T - cfg_.test_start) % kSec == 0) {
        res_.series.push_back({T, q, fv_valid_ ? fv_ : q, fv_valid_ ? 1e4 * (std::log(fv_) - std::log(q)) : 0.0});
        for (Strat& s : strats_) s.r.pnl_series.push_back(value(s));
      }
    }
    if (T >= cfg_.test_end && !flattened_) {
      for (Strat& s : strats_) flatten(s);
      flattened_ = true;
    }
  }

  // ---- strategy ---------------------------------------------------------------

  void decide(Strat& s, std::uint64_t T, double q_mid) {
    const StrategyParams& p = s.r.params;
    const lob::OrderBook* b = book(etf_loc_);
    if (!b) return;
    if (p.signal != Signal::None && !fv_valid_) {
      cancel_all(s, T);
      return;
    }
    if (p.hedge_threshold > 0 && calibrated_ && std::abs(s.r.net()) > p.hedge_threshold) hedge(s, -s.r.net(), q_mid);

    const auto top = b->top();
    const lob::Qty net = s.r.net();
    double sig = 0;  // bps
    if (p.signal == Signal::Basket) sig = sig_basket_;
    else if (p.signal == Signal::Imbalance) sig = sig_imb_;
    else if (p.signal == Signal::Combined) sig = sig_basket_ + sig_imb_;
    const double ref = q_mid * std::exp(sig / 1e4) - p.skew * static_cast<double>(net);
    const bool want_bid =
        top.bid && net < p.max_position && ref - static_cast<double>(*top.bid) * kPx >= p.edge;
    const bool want_ask =
        top.ask && net > -p.max_position && static_cast<double>(*top.ask) * kPx - ref >= p.edge;
    manage(s, s.bids, lob::Side::Buy, want_bid, top.bid.value_or(0), T);
    manage(s, s.asks, lob::Side::Sell, want_ask, top.ask.value_or(0), T);
  }

  void manage(Strat& s, std::vector<SimOrder>& list, lob::Side side, bool want, lob::Price px, std::uint64_t T) {
    SimOrder* cur = nullptr;
    for (SimOrder& o : list)
      if (!o.done && o.cancel_at == std::numeric_limits<std::uint64_t>::max()) cur = &o;
    // Don't join a level that is already thin: it is the one most likely to flip.
    if (want && s.r.params.pull_below > 0 && level_size(side, px) < s.r.params.pull_below) want = false;
    if (want && cur && cur->price == px) return;  // keep queue position
    if (cur) cur->cancel_at = T + cfg_.latency_ns;
    if (!want) return;
    SimOrder o;
    o.side = side;
    o.price = px;
    o.qty = s.r.params.quote_size;
    o.activate_at = T + cfg_.latency_ns;
    list.push_back(std::move(o));
    ++s.r.orders_sent;
  }

  // Real displayed shares at a price level of the ETF book (our orders excluded).
  lob::Qty level_size(lob::Side side, lob::Price px) const {
    const lob::OrderBook* b = book(etf_loc_);
    const lob::Level* l = b ? b->level_at(side, px) : nullptr;
    return l ? l->total : 0;
  }

  // Event-driven quote pulling: the strategy watches the same feed, so when the
  // queue at our price thins out (the level is about to flip) it cancels
  // without waiting for the next decision tick. The cancel still takes the
  // order-entry latency to land, so a fast flip can still fill us.
  void check_pull() {
    for (Strat& s : strats_) {
      const lob::Qty th = s.r.params.pull_below;
      if (th <= 0) continue;
      for (auto* list : {&s.bids, &s.asks})
        for (SimOrder& o : *list)
          if (!o.done && o.cancel_at == std::numeric_limits<std::uint64_t>::max() && o.live &&
              level_size(o.side, o.price) < th) {
            o.cancel_at = now_ + cfg_.latency_ns;
            ++s.r.pulls;
          }
    }
  }

  void cancel_all(Strat& s, std::uint64_t T) {
    for (auto* list : {&s.bids, &s.asks})
      for (SimOrder& o : *list)
        if (!o.done && o.cancel_at == std::numeric_limits<std::uint64_t>::max()) o.cancel_at = T + cfg_.latency_ns;
  }

  // Trade `k` ETF-equivalent shares of the regression basket, crossing each
  // constituent's real spread (plus taker fees).
  void hedge(Strat& s, lob::Qty k, double q_mid) {
    StrategyResult& r = s.r;
    for (std::size_t i = 0; i < cfg_.holdings.size(); ++i) {
      const lob::OrderBook* b = book(hold_loc_[i]);
      if (!b) continue;
      const auto t = b->top();
      if (!t.bid || !t.ask) continue;
      const double m = 0.5 * static_cast<double>(*t.bid + *t.ask) * kPx;
      const long n = std::lround(static_cast<double>(k) * beta_[i] * q_mid / m);
      if (n == 0) continue;
      const double px = static_cast<double>(n > 0 ? *t.ask : *t.bid) * kPx;
      r.cash -= static_cast<double>(n) * px + static_cast<double>(std::labs(n)) * cfg_.taker_fee;
      r.crossing_cost += static_cast<double>(std::labs(n)) * std::fabs(px - m);
      r.taker_fees += static_cast<double>(std::labs(n)) * cfg_.taker_fee;
      r.stock_pos[i] += n;
    }
    r.hedge_equiv += k;
    ++r.hedges;
  }

  // Close everything at the current bid/ask.
  void flatten(Strat& s) {
    StrategyResult& r = s.r;
    s.bids.clear();
    s.asks.clear();
    if (const lob::OrderBook* b = etf_loc_ ? book(etf_loc_) : nullptr; b && r.pos != 0) {
      const auto t = b->top();
      const auto px_ticks = r.pos > 0 ? t.bid : t.ask;
      const double px = px_ticks ? static_cast<double>(*px_ticks) * kPx : last_mid_;
      const double q = static_cast<double>(std::labs(r.pos));
      r.cash += static_cast<double>(r.pos) * px - q * cfg_.taker_fee;
      r.crossing_cost += q * std::fabs(px - last_mid_);
      r.taker_fees += q * cfg_.taker_fee;
      r.pos = 0;
    }
    for (std::size_t i = 0; i < cfg_.holdings.size(); ++i) {
      const long n = r.stock_pos[i];
      const lob::OrderBook* b = book(hold_loc_[i]);
      if (n == 0 || !b) continue;
      const auto t = b->top();
      const auto px_ticks = n > 0 ? t.bid : t.ask;
      if (!px_ticks) continue;
      const double px = static_cast<double>(*px_ticks) * kPx;
      const double m = mid(hold_loc_[i]);
      r.cash += static_cast<double>(n) * px - static_cast<double>(std::labs(n)) * cfg_.taker_fee;
      if (!std::isnan(m)) r.crossing_cost += static_cast<double>(std::labs(n)) * std::fabs(px - m);
      r.taker_fees += static_cast<double>(std::labs(n)) * cfg_.taker_fee;
      r.stock_pos[i] = 0;
    }
    r.hedge_equiv = 0;
  }

  double value(const Strat& s) const {
    double v = s.r.cash + static_cast<double>(s.r.pos) * last_mid_;
    for (std::size_t i = 0; i < cfg_.holdings.size(); ++i)
      if (s.r.stock_pos[i]) {
        const double m = mid(hold_loc_[i]);
        if (!std::isnan(m)) v += static_cast<double>(s.r.stock_pos[i]) * m;
      }
    return v;
  }

  // ---- fair value model -------------------------------------------------------

  void fit() {
    calibrated_ = true;  // attempt once
    const std::size_t n = calib_lnQ_.size();
    SignalStats& st = res_.signal;
    st.names = cfg_.holdings;
    st.calib_samples = n;
    if (n < 60) {
      calibrated_ = false;
      calib_failed_ = true;
      return;
    }
    std::vector<std::vector<double>> X;
    std::vector<double> y;
    for (std::size_t t = 1; t < n; ++t) {
      std::vector<double> row(cfg_.holdings.size());
      for (std::size_t i = 0; i < row.size(); ++i) row[i] = calib_lnS_[t][i] - calib_lnS_[t - 1][i];
      X.push_back(std::move(row));
      y.push_back(calib_lnQ_[t] - calib_lnQ_[t - 1]);
    }
    const RidgeFit f = ridge(X, y, cfg_.ridge_lambda);
    beta_ = f.beta;
    st.beta = f.beta;
    st.r2_in = f.r2;
    st.beta_sum = 0;
    for (double b : beta_) st.beta_sum += b;
    st.calibrated = true;
  }

  void analyse_signal() {
    SignalStats& st = res_.signal;
    // Out-of-sample R^2 of 1-second returns.
    if (oos_lnQ_.size() > 2) {
      double ss_res = 0, ss_tot = 0, ym = 0;
      const std::size_t n = oos_lnQ_.size() - 1;
      for (std::size_t t = 1; t <= n; ++t) ym += oos_lnQ_[t] - oos_lnQ_[t - 1];
      ym /= static_cast<double>(n);
      for (std::size_t t = 1; t <= n; ++t) {
        const double yv = oos_lnQ_[t] - oos_lnQ_[t - 1];
        const double pv = oos_L_[t] - oos_L_[t - 1];
        ss_res += (yv - pv) * (yv - pv);
        ss_tot += (yv - ym) * (yv - ym);
      }
      st.r2_out = ss_tot > 0 ? 1.0 - ss_res / ss_tot : 0;
    }
    // Forward-return predictability on the 100 ms grid.
    const std::size_t n = sig_lnQ_.size();
    st.n = n;
    const char* names[3] = {"basket", "imbalance", "combined"};
    const std::size_t horizons[3] = {10, 50, 300};  // x 100 ms = 1 s, 5 s, 30 s
    for (int k = 0; k < 3; ++k) {
      SignalEval& e = st.eval[k];
      e.name = names[k];
      const std::vector<double>& x = sig_[k];
      if (n < 400) continue;
      double mean = 0, var = 0;
      for (double v : x) mean += v;
      mean /= static_cast<double>(n);
      for (double v : x) var += (v - mean) * (v - mean);
      e.sd_bps = std::sqrt(var / static_cast<double>(n));
      for (int h = 0; h < 3; ++h) {
        const std::size_t H = horizons[h];
        double sx = 0, sy = 0, sxx = 0, syy = 0, sxy = 0, up = 0, dn = 0;
        std::size_t m = 0, nu = 0, nd = 0, hits = 0, moves = 0;
        for (std::size_t t = 0; t + H < n; ++t) {
          const double xv = x[t];
          const double y = 1e4 * (sig_lnQ_[t + H] - sig_lnQ_[t]);
          sx += xv;
          sy += y;
          sxx += xv * xv;
          syy += y * y;
          sxy += xv * y;
          ++m;
          if (std::fabs(xv) > st.threshold_bps) {
            (xv > 0 ? up : dn) += y;
            ++(xv > 0 ? nu : nd);
            if (y != 0) {
              ++moves;
              if ((y > 0) == (xv > 0)) ++hits;
            }
          }
        }
        const double dm = static_cast<double>(m);
        const double cov = sxy / dm - (sx / dm) * (sy / dm);
        const double vx = sxx / dm - (sx / dm) * (sx / dm);
        const double vy = syy / dm - (sy / dm) * (sy / dm);
        e.corr[h] = (vx > 0 && vy > 0) ? cov / std::sqrt(vx * vy) : 0;
        e.spread[h] = (nu ? up / static_cast<double>(nu) : 0) - (nd ? dn / static_cast<double>(nd) : 0);
        e.hit[h] = moves ? static_cast<double>(hits) / static_cast<double>(moves) : 0;
        if (h == 0) e.n_signals = nu + nd;
      }
    }
  }

  BacktestConfig cfg_;
  itch::BookBuilder<> bb_;
  BacktestResult res_;
  std::vector<Strat> strats_;
  std::uint16_t etf_loc_ = 0;
  std::vector<std::uint16_t> hold_loc_;
  std::vector<int> loc_index_;

  std::uint64_t next_tick_ = 0, now_ = 0;
  double last_mid_ = std::numeric_limits<double>::quiet_NaN();
  bool flattened_ = false;

  // fair value state
  bool calibrated_ = false, calib_failed_ = false;
  std::vector<double> beta_;
  bool have_basis_ = false;
  double ema_basis_ = 0;
  std::uint64_t last_basis_t_ = 0;
  double fv_ = 0;
  bool fv_valid_ = false;
  std::vector<double> lnS_;
  std::vector<double> calib_lnQ_;
  std::vector<std::vector<double>> calib_lnS_;
  double sig_basket_ = 0, sig_imb_ = 0;  // current signals (bps)
  std::vector<double> sig_[3], sig_lnQ_, oos_lnQ_, oos_L_;
};

}  // namespace bt
