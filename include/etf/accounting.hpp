#pragma once
// Market-maker position keeping and PnL attribution.
//
// Everything is marked at fair value (NAV). With that convention the total
// mark-to-market PnL splits exactly into:
//   spread capture   sum over ETF fills of (NAV - price) * signed qty
//   inventory        net delta * change in NAV, accumulated every step
//   rebates/fees     exchange maker rebates and taker fees
//   hedging cost     half-spread + fees paid trading the basket
//   create/redeem    fixed fees paid to the ETF issuer
// identity() checks that the parts add up to cash + positions at NAV,
// which catches any bookkeeping bug.

#include <cmath>
#include <cstdlib>

namespace etf {

struct Accounting {
  double cash = 0;
  long etf = 0;    // ETF shares held
  long hedge = 0;  // basket position in ETF-equivalent shares

  // attribution ($)
  double edge = 0;
  double inventory = 0;
  double rebates = 0;
  double taker_fees = 0;
  double hedge_cost = 0;
  double cr_fees = 0;

  // activity counters
  long maker_fills = 0, taker_fills = 0;
  long shares_traded = 0;
  long hedges = 0, hedge_shares = 0;
  long creations = 0, redemptions = 0;
  long max_abs_delta = 0, max_abs_etf = 0;

  long delta() const { return etf + hedge; }
  double value(double nav) const { return cash + static_cast<double>(delta()) * nav; }
  double attributed() const { return edge + inventory + rebates - taker_fees - hedge_cost - cr_fees; }
  double identity_error(double nav) const { return value(nav) - attributed(); }

  // ETF fill at `price` ($). qty > 0 buy, < 0 sell.
  void etf_fill(long qty, double price, double nav, bool maker, double rebate, double fee) {
    cash -= static_cast<double>(qty) * price;
    etf += qty;
    edge += static_cast<double>(qty) * (nav - price);
    const double shares = static_cast<double>(std::labs(qty));
    if (maker) {
      cash += shares * rebate;
      rebates += shares * rebate;
      ++maker_fills;
    } else {
      cash -= shares * fee;
      taker_fees += shares * fee;
      ++taker_fills;
    }
    shares_traded += std::labs(qty);
    track();
  }

  // Trade the basket (qty ETF-equivalent shares) at NAV plus costs.
  void hedge_trade(long qty, double nav, double cost_bps) {
    if (qty == 0) return;
    const double cost = static_cast<double>(std::labs(qty)) * nav * cost_bps / 1e4;
    cash -= static_cast<double>(qty) * nav + cost;
    hedge += qty;
    hedge_cost += cost;
    ++hedges;
    hedge_shares += std::labs(qty);
    track();
  }

  // Redeem (etf -> basket) or create (basket -> etf) one creation unit.
  void redeem(long unit, double fee) {
    etf -= unit;
    hedge += unit;
    cash -= fee;
    cr_fees += fee;
    ++redemptions;
  }
  void create(long unit, double fee) {
    etf += unit;
    hedge -= unit;
    cash -= fee;
    cr_fees += fee;
    ++creations;
  }

  void mark(double nav_change) { inventory += static_cast<double>(delta()) * nav_change; }

 private:
  void track() {
    if (std::labs(delta()) > max_abs_delta) max_abs_delta = std::labs(delta());
    if (std::labs(etf) > max_abs_etf) max_abs_etf = std::labs(etf);
  }
};

}  // namespace etf
