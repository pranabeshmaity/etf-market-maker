// ETF market-making simulation: runs one trading day and prints a PnL
// attribution, markout (adverse selection) analysis and risk stats, or a
// parameter sweep. Writes per-second and per-fill CSVs for plotting.
//
// Usage:
//   etf_sim [--seed N] [--hours H] [--half-spread $] [--skew $/share]
//           [--hedge-threshold SHARES] [--informed-rate /s] [--noise-rate /s]
//           [--out DIR] [--sweep] [--quiet]

#include <sys/stat.h>

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "etf/simulator.hpp"

using namespace etf;

namespace {

struct Markout {
  double per_share[5] = {0, 0, 0, 0, 0};  // cents/share at horizons below
  long shares = 0;
};
constexpr double kHorizons[5] = {0, 1, 5, 30, 60};  // seconds

// Markout: how much a fill is worth h seconds later, from the MM's side:
// sign * (NAV(t+h) - fill price). At h=0 it is the edge captured at the fill;
// the decay as h grows is the adverse selection.
Markout markouts(const SimResult& r, int counterparty /* -1 = all */) {
  Markout m;
  double sum[5] = {0, 0, 0, 0, 0};
  const long n = static_cast<long>(r.nav_path.size()) - 1;
  for (const MmFill& f : r.fills) {
    if (counterparty >= 0 && static_cast<int>(f.counterparty) != counterparty) continue;
    const double px = static_cast<double>(f.price) * r.cfg.tick;
    for (int h = 0; h < 5; ++h) {
      const long k = std::min(n, f.step + std::lround(kHorizons[h] / r.cfg.dt));
      sum[h] += f.sign * (r.nav_path[static_cast<std::size_t>(k)] - px) * static_cast<double>(f.qty);
    }
    m.shares += f.qty;
  }
  for (int h = 0; h < 5; ++h) m.per_share[h] = m.shares ? 100.0 * sum[h] / static_cast<double>(m.shares) : 0;
  return m;
}

struct RiskStats {
  double sharpe_annual = 0;
  double pct_up_minutes = 0;
  double max_drawdown = 0;
};

RiskStats risk(const SimResult& r) {
  RiskStats s;
  std::vector<double> mins;
  double prev = 0, peak = 0;
  for (std::size_t i = 59; i < r.series.size(); i += 60) {
    mins.push_back(r.series[i].pnl - prev);
    prev = r.series[i].pnl;
  }
  for (const TimePoint& p : r.series) {
    peak = std::max(peak, p.pnl);
    s.max_drawdown = std::max(s.max_drawdown, peak - p.pnl);
  }
  if (mins.size() < 2) return s;
  double mean = 0, var = 0;
  long up = 0;
  for (double x : mins) {
    mean += x;
    up += x > 0;
  }
  mean /= static_cast<double>(mins.size());
  for (double x : mins) var += (x - mean) * (x - mean);
  var /= static_cast<double>(mins.size() - 1);
  const double minutes_per_year = 252.0 * 390.0;
  s.sharpe_annual = var > 0 ? mean / std::sqrt(var) * std::sqrt(minutes_per_year) : 0;
  s.pct_up_minutes = 100.0 * static_cast<double>(up) / static_cast<double>(mins.size());
  return s;
}

void print_report(const SimResult& r) {
  const Accounting& a = r.acct;
  const SimConfig& c = r.cfg;
  std::printf("ETF market-making simulation  (seed %llu, %.1f h, %d-stock basket, %.0f ms steps)\n",
              static_cast<unsigned long long>(c.seed), c.session_seconds / 3600, c.num_stocks, c.dt * 1000);
  std::printf("  NAV open %.2f  close %.2f  (%+.2f%%)\n", r.nav_open(), r.nav_close(),
              100 * (r.nav_close() / r.nav_open() - 1));
  std::printf("  ETF volume %ld shares in %ld trades; market maker share %.1f%%; arbitrage takes %ld\n", r.etf_volume,
              r.trades, 100.0 * static_cast<double>(r.mm_volume) / static_cast<double>(std::max(1L, r.etf_volume)),
              r.arb_takes);

  std::printf("\nMarket maker activity\n");
  std::printf("  fills %ld (maker %ld, taker %ld), %ld shares\n", a.maker_fills + a.taker_fills, a.maker_fills,
              a.taker_fills, a.shares_traded);
  std::printf("  basket hedges %ld (%ld shares), creations %ld, redemptions %ld\n", a.hedges, a.hedge_shares, a.creations,
              a.redemptions);
  std::printf("  max |net delta| %ld shares, max |ETF position| %ld shares\n", a.max_abs_delta, a.max_abs_etf);
  std::printf("  end of day: ETF %ld, basket %ld (net %ld)\n", a.etf, a.hedge, a.delta());

  std::printf("\nPnL attribution ($, marked at NAV)\n");
  std::printf("  spread capture (edge at fill)  %+12.2f\n", a.edge);
  std::printf("  inventory mark-to-market       %+12.2f\n", a.inventory);
  std::printf("  maker rebates                  %+12.2f\n", a.rebates);
  std::printf("  taker fees                     %+12.2f\n", -a.taker_fees);
  std::printf("  basket hedging costs           %+12.2f\n", -a.hedge_cost);
  std::printf("  create/redeem fees             %+12.2f\n", -a.cr_fees);
  std::printf("  -------------------------------------------\n");
  std::printf("  total                          %+12.2f   (attribution error %.2e)\n", r.pnl(), r.identity_error);
  std::printf("  per share traded               %+12.4f\n", r.pnl() / static_cast<double>(std::max(1L, a.shares_traded)));

  const RiskStats rs = risk(r);
  std::printf("\nRisk\n  annualised Sharpe (1-min PnL) %.1f, up minutes %.0f%%, max drawdown $%.2f\n", rs.sharpe_annual,
              rs.pct_up_minutes, rs.max_drawdown);

  std::printf("\nMarkouts (cents/share, MM perspective; decay = adverse selection)\n");
  std::printf("  %-14s %9s %8s %8s %8s %8s %10s\n", "counterparty", "at fill", "1s", "5s", "30s", "60s", "shares");
  const char* names[] = {"all", "noise", "informed"};
  const int who[] = {-1, kNoise, kInformed};
  for (int i = 0; i < 3; ++i) {
    const Markout m = markouts(r, who[i]);
    std::printf("  %-14s %9.3f %8.3f %8.3f %8.3f %8.3f %10ld\n", names[i], m.per_share[0], m.per_share[1],
                m.per_share[2], m.per_share[3], m.per_share[4], m.shares);
  }

  std::printf("\nEdge at fill by participant ($; zero-sum across participants)\n");
  double sum = 0;
  for (double e : r.participant_edge) sum += e;
  std::printf("  market maker %+10.2f   rival %+10.2f   noise %+10.2f   informed %+10.2f   (sum %+.1e)\n",
              r.participant_edge[kMM], r.participant_edge[kRival], r.participant_edge[kNoise],
              r.participant_edge[kInformed], sum);
}

void write_csv(const SimResult& r, const std::string& dir) {
  ::mkdir(dir.c_str(), 0755);
  if (std::FILE* f = std::fopen((dir + "/timeseries.csv").c_str(), "w")) {
    std::fprintf(f, "t,nav,best_bid,best_ask,mm_bid,mm_ask,etf_pos,hedge_pos,pnl,edge,inventory,fees_net,hedge_cost,cr_fees\n");
    for (const TimePoint& p : r.series)
      std::fprintf(f, "%.0f,%.5f,%.2f,%.2f,%.2f,%.2f,%ld,%ld,%.4f,%.4f,%.4f,%.4f,%.4f,%.4f\n", p.t, p.nav, p.best_bid,
                   p.best_ask, p.mm_bid, p.mm_ask, p.etf, p.hedge, p.pnl, p.edge, p.inventory, p.fees_net, p.hedge_cost,
                   p.cr_fees);
    std::fclose(f);
  }
  if (std::FILE* f = std::fopen((dir + "/fills.csv").c_str(), "w")) {
    std::fprintf(f, "t,side,price,qty,maker,counterparty,nav,markout_5s\n");
    const long n = static_cast<long>(r.nav_path.size()) - 1;
    const long h5 = std::lround(5.0 / r.cfg.dt);
    for (const MmFill& x : r.fills) {
      const double px = static_cast<double>(x.price) * r.cfg.tick;
      const double nav = r.nav_path[static_cast<std::size_t>(x.step)];
      const double fut = r.nav_path[static_cast<std::size_t>(std::min(n, x.step + h5))];
      std::fprintf(f, "%.2f,%s,%.2f,%ld,%d,%s,%.5f,%.5f\n", static_cast<double>(x.step) * r.cfg.dt,
                   x.sign > 0 ? "B" : "S", px, x.qty, x.maker ? 1 : 0, x.counterparty == kInformed ? "informed" : "noise",
                   nav, x.sign * (fut - px));
    }
    std::fclose(f);
  }
}

void sweep(SimConfig base) {
  std::printf("Parameter sweep: each cell is one simulated day.\n");
  std::printf("  PnL $ | MM share of ETF volume | adverse selection (edge at fill - 5s markout, c/share)\n\n");
  const double spreads[] = {0.003, 0.006, 0.010, 0.015};
  const double informed[] = {0.0, 0.25, 0.6};
  std::printf("  %-14s", "half-spread $");
  for (double inf : informed) std::printf("     informed %.2f/s       ", inf);
  std::printf("\n");
  for (double hs : spreads) {
    std::printf("  %-14.3f", hs);
    for (double inf : informed) {
      SimConfig c = base;
      c.mm_half_spread = hs;
      c.informed_rate = inf;
      const SimResult r = Simulator(c).run();
      const Markout m = markouts(r, -1);
      std::printf("  %+8.0f %4.0f%% %5.2fc   ", r.pnl(),
                  100.0 * static_cast<double>(r.mm_volume) / static_cast<double>(std::max(1L, r.etf_volume)),
                  m.per_share[0] - m.per_share[2]);
    }
    std::printf("\n");
  }
  std::printf("\nHedge threshold sweep (half-spread %.3f, informed %.2f/s)\n", base.mm_half_spread, base.informed_rate);
  std::printf("  %-10s %12s %12s %12s %12s\n", "threshold", "PnL $", "hedge cost", "inventory", "max |delta|");
  for (long th : {500L, 2000L, 4000L, 8000L, 15000L}) {
    SimConfig c = base;
    c.mm_hedge_threshold = th;
    const SimResult r = Simulator(c).run();
    std::printf("  %-10ld %+12.0f %12.0f %+12.0f %12ld\n", th, r.pnl(), -r.acct.hedge_cost, r.acct.inventory,
                r.acct.max_abs_delta);
  }
}

}  // namespace

int main(int argc, char** argv) {
  SimConfig c;
  std::string out = "etf_out";
  bool do_sweep = false, quiet = false;
  for (int i = 1; i < argc; ++i) {
    const std::string a = argv[i];
    auto next = [&]() -> const char* {
      if (i + 1 >= argc) {
        std::fprintf(stderr, "missing value for %s\n", a.c_str());
        std::exit(2);
      }
      return argv[++i];
    };
    if (a == "--seed") c.seed = std::strtoull(next(), nullptr, 10);
    else if (a == "--hours") c.session_seconds = std::atof(next()) * 3600;
    else if (a == "--half-spread") c.mm_half_spread = std::atof(next());
    else if (a == "--skew") c.mm_skew = std::atof(next());
    else if (a == "--hedge-threshold") c.mm_hedge_threshold = std::atol(next());
    else if (a == "--informed-rate") c.informed_rate = std::atof(next());
    else if (a == "--noise-rate") c.noise_rate = std::atof(next());
    else if (a == "--no-rival") c.rival_enabled = false;
    else if (a == "--out") out = next();
    else if (a == "--sweep") do_sweep = true;
    else if (a == "--quiet") quiet = true;
    else {
      std::fprintf(stderr,
                   "usage: %s [--seed N] [--hours H] [--half-spread $] [--skew $/share] [--hedge-threshold N]\n"
                   "          [--informed-rate /s] [--noise-rate /s] [--no-rival] [--out DIR] [--sweep] [--quiet]\n",
                   argv[0]);
      return 2;
    }
  }
  if (do_sweep) {
    sweep(c);
    return 0;
  }
  const SimResult r = Simulator(c).run();
  if (!quiet) print_report(r);
  write_csv(r, out);
  if (!quiet) std::printf("\nWrote %s/timeseries.csv and %s/fills.csv\n", out.c_str(), out.c_str());
  return std::fabs(r.identity_error) < 1e-6 * std::max(1.0, std::fabs(r.pnl())) ? 0 : 1;
}
