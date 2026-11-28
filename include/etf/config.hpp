#pragma once
// Parameters for the ETF market-making simulation. Defaults describe a
// liquid, tick-constrained $100 ETF on a 20-stock basket during a 6.5-hour
// US session; every field can be overridden from the etf_sim command line.

#include <cstdint>

namespace etf {

struct SimConfig {
  // ---- simulation ----------------------------------------------------------
  std::uint64_t seed = 1;
  double session_seconds = 6.5 * 3600;  // 09:30-16:00
  double dt = 0.05;                     // 50 ms time step

  // ---- underlying basket ---------------------------------------------------
  int num_stocks = 20;
  double nav0 = 100.0;             // ETF NAV per share at the open ($)
  double factor_vol = 0.15;        // annualised market-factor volatility
  double idio_vol = 0.25;          // annualised stock-specific volatility
  double basket_half_spread_bps = 0.5;  // cost to trade the basket (per side, large-cap program trade)
  double basket_fee_bps = 0.1;

  // ---- ETF listing ---------------------------------------------------------
  double tick = 0.01;              // $ per tick; exchange prices are integer ticks
  long creation_unit = 10'000;     // ETF shares per creation/redemption unit
  double creation_fee = 250.0;     // $ per create/redeem
  double maker_rebate = 0.0020;    // $ per share, paid to liquidity provider
  double taker_fee = 0.0030;       // $ per share, paid by liquidity taker

  // ---- noise traders (uninformed, quote off a stale NAV) -------------------
  double noise_rate = 3.0;         // arrivals per second
  double noise_market_frac = 0.35; // fraction that take liquidity
  double noise_take_tolerance = 0.015;  // mean $ a taker will pay through its (stale) NAV view
  double noise_stale_seconds = 3.0;
  double noise_lifetime_seconds = 20.0;  // mean resting time of noise limit orders
  long noise_lot = 100;            // order sizes are 1..10 lots

  // ---- informed traders (know NAV a few seconds ahead) ---------------------
  double informed_rate = 0.25;     // arrivals per second
  double informed_horizon_seconds = 5.0;
  double informed_threshold = 0.006;  // $ edge required to trade
  long informed_size = 500;

  // ---- rival liquidity provider (slower, inventory-blind competitor) --------
  bool rival_enabled = true;
  double rival_half_spread = 0.01;
  long rival_size = 800;
  double rival_latency_seconds = 0.25;  // quotes off NAV this old
  double rival_refresh_seconds = 0.5;   // cancel/replace cadence

  // ---- market maker --------------------------------------------------------
  double mm_half_spread = 0.006;   // $ quoted either side of the reservation price
  long mm_quote_size = 600;
  double mm_skew = 0.004 / 1000;   // $ shift of reservation price per share of net delta
  long mm_max_delta = 15'000;      // stop quoting the side that would add risk beyond this
  long mm_hedge_threshold = 4'000; // hedge net delta back to 0 with the basket beyond this
  double mm_arb_edge = 0.002;      // profit margin required on top of all-in costs to take a mispriced order
  long mm_arb_max = 2'000;         // max shares per arbitrage take
  long mm_gross_limit = 30'000;    // balance-sheet limit on |ETF position|; create/redeem above it
  bool mm_flat_at_close = true;    // collapse units and hedge residual delta at the close
};

}  // namespace etf
