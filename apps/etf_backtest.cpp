// Real-data ETF market-making backtest on a NASDAQ TotalView-ITCH 5.0 capture.
//
// Usage:
//   etf_backtest FILE|- [--etf QQQ] [--holdings MSFT,AAPL,...]
//                [--calib 09:35-10:00] [--test 10:00-15:55]
//                [--latency-us 200] [--size 100] [--out DIR]
//
// Example (full day, streamed from the compressed sample file):
//   gunzip -c 07302019.NASDAQ_ITCH50.gz | ./build/etf_backtest - --test 10:00-15:55
// or on a slice cut with itch_filter:
//   ./build/etf_backtest qqq_slice.itch --test 10:00-11:00


#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "bt/etf_backtest.hpp"
#include "itch/mapped_file.hpp"
#include "itch/parser.hpp"

using namespace bt;

namespace {

const char* kDefaultHoldings =
    "MSFT,AAPL,AMZN,FB,GOOGL,GOOG,INTC,CSCO,CMCSA,PEP,ADBE,NFLX,PYPL,NVDA,AMGN,COST,TXN,AVGO,CHTR,GILD,SBUX,QCOM,"
    "BKNG,MDLZ,TMUS,ADP,INTU,ISRG,CSX,MU";

std::vector<std::string> split(const std::string& s) {
  std::vector<std::string> out;
  std::size_t start = 0;
  while (start <= s.size()) {
    const std::size_t end = s.find(',', start);
    const std::string tok = s.substr(start, end == std::string::npos ? std::string::npos : end - start);
    if (!tok.empty()) out.push_back(tok);
    if (end == std::string::npos) break;
    start = end + 1;
  }
  return out;
}

bool parse_window(const char* s, std::uint64_t& a, std::uint64_t& b) {
  int h1, m1, h2, m2;
  if (std::sscanf(s, "%d:%d-%d:%d", &h1, &m1, &h2, &m2) != 4) return false;
  a = hhmm(h1, m1);
  b = hhmm(h2, m2);
  return a < b;
}

std::string clock(std::uint64_t ns) {
  const std::uint64_t s = ns / kSec;
  char buf[32];
  std::snprintf(buf, sizeof buf, "%02llu:%02llu:%02llu", static_cast<unsigned long long>(s / 3600),
                static_cast<unsigned long long>(s / 60 % 60), static_cast<unsigned long long>(s % 60));
  return buf;
}

// Volume-weighted markout in cents/share: sign * (mid(t + h) - fill price).
double markout(const BacktestResult& r, const StrategyResult& s, std::uint64_t h) {
  double sum = 0, shares = 0;
  for (const FillRecord& f : s.fills) {
    const double m = h == 0 ? f.mid : r.mid_at(f.t + h);
    if (std::isnan(m)) continue;
    sum += f.sign * (m - static_cast<double>(f.price) * kPx) * static_cast<double>(f.qty);
    shares += static_cast<double>(f.qty);
  }
  return shares > 0 ? 100.0 * sum / shares : 0.0;
}

void report(const BacktestResult& r) {
  const BacktestConfig& c = r.cfg;
  std::printf("Real-data ETF market-making backtest: %s vs %zu holdings (NASDAQ TotalView-ITCH 5.0)\n", c.etf.c_str(),
              c.holdings.size());
  std::printf("  data: %llu messages, %s - %s; found %s and %zu/%zu holdings\n",
              static_cast<unsigned long long>(r.messages), clock(r.first_ts).c_str(), clock(r.last_ts).c_str(),
              r.etf_found ? c.etf.c_str() : "NO ETF", r.holdings_found, c.holdings.size());
  const std::uint64_t test_end = std::min(c.test_end, r.last_ts);
  std::printf("  calibration %s-%s, test %s-%s, decision grid %llu ms, order latency %llu us\n",
              clock(c.calib_start).c_str(), clock(c.calib_end).c_str(), clock(c.test_start).c_str(),
              clock(test_end).c_str(), static_cast<unsigned long long>(c.tick_ns / kMs),
              static_cast<unsigned long long>(c.latency_ns / 1000));
  if (c.cross_fill < 1.0)
    std::printf("  cautious fills: a new contra order at our price fills only %.0f%% of its size against us\n",
                100.0 * c.cross_fill);

  const SignalStats& s = r.signal;
  if (!s.calibrated) {
    std::printf("\nCalibration failed (%zu samples); check the windows and symbols.\n", s.calib_samples);
    return;
  }
  std::printf("\nFair value model (basket learned by ridge regression on 1-second returns)\n");
  std::printf("  in-sample R^2 %.3f (%zu samples), out-of-sample R^2 %.3f, sum of betas %.3f\n", s.r2_in,
              s.calib_samples, s.r2_out, s.beta_sum);
  std::vector<std::size_t> idx(s.beta.size());
  for (std::size_t i = 0; i < idx.size(); ++i) idx[i] = i;
  std::sort(idx.begin(), idx.end(), [&](std::size_t a, std::size_t b) { return std::fabs(s.beta[a]) > std::fabs(s.beta[b]); });
  std::printf("  largest weights:");
  for (std::size_t j = 0; j < std::min<std::size_t>(10, idx.size()); ++j)
    std::printf(" %s %.3f", s.names[idx[j]].c_str(), s.beta[idx[j]]);
  std::printf("\n");

  std::printf("\nSignals vs forward %s mid returns, out of sample on a 100 ms grid (n = %zu, threshold %.2f bp)\n",
              c.etf.c_str(), s.n, s.threshold_bps);
  std::printf("  %-10s %7s | %21s | %21s | %21s\n", "signal", "sd bp", "correlation", "up-minus-down (bp)",
              "hit rate");
  std::printf("  %-10s %7s | %6s %6s %7s | %6s %6s %7s | %6s %6s %7s\n", "", "", "1s", "5s", "30s", "1s", "5s", "30s",
              "1s", "5s", "30s");
  for (const SignalEval& e : s.eval)
    std::printf("  %-10s %7.3f | %6.3f %6.3f %7.3f | %6.3f %6.3f %7.3f | %5.1f%% %5.1f%% %6.1f%%\n", e.name.c_str(),
                e.sd_bps, e.corr[0], e.corr[1], e.corr[2], e.spread[0], e.spread[1], e.spread[2], 100 * e.hit[0],
                100 * e.hit[1], 100 * e.hit[2]);
  std::printf("  hit rate = share of next nonzero mid moves in the signal's direction when |signal| > threshold\n");

  std::printf("\nMarket making (quote size %lld, maker rebate $%.4f, taker fee $%.4f; all positions closed at the end)\n",
              static_cast<long long>(c.strategies.empty() ? 0 : c.strategies[0].quote_size), c.maker_rebate,
              c.taker_fee);
  std::printf("  %-12s %7s %9s %8s %8s %8s %8s %9s %9s %10s %9s %8s\n", "strategy", "fills", "shares", "edge@fill",
              "1 s", "5 s", "30 s", "rebates", "costs", "PnL $", "PnL/sh", "max|pos|");
  std::printf("  %-12s %7s %9s %8s %8s %8s %8s %9s %9s %10s %9s %8s\n", "", "", "", "c/sh", "c/sh", "c/sh", "c/sh",
              "$", "$", "", "cents", "");
  long total_sh = 0;
  for (const StrategyResult& st : r.strategies) total_sh = std::max<long>(total_sh, st.shares_filled());
  for (const StrategyResult& st : r.strategies) {
    const double sh = static_cast<double>(st.shares_filled());
    std::printf("  %-12s %7zu %9lld %8.3f %8.3f %8.3f %8.3f %9.2f %9.2f %+10.2f %+9.3f %8lld\n", st.params.name.c_str(),
                st.fills.size(), static_cast<long long>(st.shares_filled()), markout(r, st, 0),
                markout(r, st, kSec), markout(r, st, 5 * kSec), markout(r, st, 30 * kSec), st.rebates,
                st.crossing_cost + st.taker_fees, st.final_pnl, sh > 0 ? 100.0 * st.final_pnl / sh : 0.0,
                static_cast<long long>(st.max_abs_pos));
  }
  std::printf("\n  edge@fill = mid of the real book just before the fill - our price (half the spread for a normal passive fill);\n");
  std::printf("  the 1/5/30 s columns are markouts: what each share is worth that long after the fill.\n");
  std::printf("  costs = spread crossed + taker fees on basket hedges and the final close-out.\n");
  std::printf("  %s traded %ld shares on NASDAQ in the test window; the busiest strategy's fills equal %.1f%% of that.\n",
              c.etf.c_str(), r.etf_volume_test,
              r.etf_volume_test ? 100.0 * static_cast<double>(total_sh) / static_cast<double>(r.etf_volume_test) : 0.0);
  std::printf("  (our simulated order adds liquidity without displacing anyone, so fill counts are optimistic.)\n");

  std::printf("\n  %-12s %8s %9s %10s %8s %8s | %22s %8s\n", "strategy", "orders", "rejected", "queue@join", "pulls",
              "hedges", "fills: queue sweep cross", "alone");
  for (const StrategyResult& st : r.strategies) {
    double q = 0, n = static_cast<double>(st.fills.size());
    double kq = 0, ks = 0, kx = 0, al = 0;
    for (const FillRecord& f : st.fills) {
      q += static_cast<double>(f.queue_at_join);
      kq += f.kind == 'Q';
      ks += f.kind == 'S';
      kx += f.kind == 'X';
      al += f.alone;
    }
    if (n == 0) n = 1;
    std::printf("  %-12s %8ld %9ld %10.0f %8ld %8ld | %13.0f%% %5.0f%% %5.0f%% %7.0f%%\n", st.params.name.c_str(),
                st.orders_sent, st.rejects, q / n, st.pulls, st.hedges, 100 * kq / n, 100 * ks / n, 100 * kx / n,
                100 * al / n);
  }
  std::printf("  queue = an order behind ours traded; sweep = the market traded through our price;\n"
              "  cross = a new contra order arrived at our price; alone = no real order was left at our price.\n");
}

void write_csv(const BacktestResult& r, const std::string& dir) {
  std::error_code ec;
  std::filesystem::create_directories(dir, ec);  // creates parent folders too
  // One row per strategy: the headline numbers, for sweeps across latencies, fill models and days.
  if (std::FILE* f = std::fopen((dir + "/summary.csv").c_str(), "w")) {
    std::fprintf(f, "strategy,latency_us,cross_fill,fills,shares,edge_c,markout_1s_c,markout_5s_c,markout_30s_c,"
                    "pnl,alone_pct,oos_r2\n");
    for (const StrategyResult& st : r.strategies) {
      double al = 0;
      for (const FillRecord& x : st.fills) al += x.alone;
      const double n = st.fills.empty() ? 1.0 : static_cast<double>(st.fills.size());
      std::fprintf(f, "%s,%llu,%.3f,%zu,%lld,%.4f,%.4f,%.4f,%.4f,%.2f,%.1f,%.4f\n", st.params.name.c_str(),
                   static_cast<unsigned long long>(r.cfg.latency_ns / 1000), r.cfg.cross_fill, st.fills.size(),
                   static_cast<long long>(st.shares_filled()), markout(r, st, 0), markout(r, st, kSec),
                   markout(r, st, 5 * kSec), markout(r, st, 30 * kSec), st.final_pnl, 100.0 * al / n,
                   r.signal.r2_out);
    }
    std::fclose(f);
  }
  if (std::FILE* f = std::fopen((dir + "/series.csv").c_str(), "w")) {
    std::fprintf(f, "t,mid,fv,signal_bps");
    for (const StrategyResult& s : r.strategies) std::fprintf(f, ",pnl_%s", s.params.name.c_str());
    std::fprintf(f, "\n");
    for (std::size_t i = 0; i < r.series.size(); ++i) {
      const SeriesPoint& p = r.series[i];
      std::fprintf(f, "%.0f,%.4f,%.5f,%.4f", static_cast<double>(p.t) / 1e9, p.mid, p.fv, p.signal_bps);
      for (const StrategyResult& s : r.strategies) std::fprintf(f, ",%.3f", i < s.pnl_series.size() ? s.pnl_series[i] : 0.0);
      std::fprintf(f, "\n");
    }
    std::fclose(f);
  }
  for (const StrategyResult& s : r.strategies) {
    if (std::FILE* f = std::fopen((dir + "/fills_" + s.params.name + ".csv").c_str(), "w")) {
      std::fprintf(f, "t,side,price,qty,mid,fv,queue_at_join,wait_ms,kind,alone,markout_1s,markout_5s\n");
      for (const FillRecord& x : s.fills) {
        const double px = static_cast<double>(x.price) * kPx;
        std::fprintf(f, "%.6f,%s,%.2f,%lld,%.4f,%.5f,%lld,%.3f,%c,%d,%.4f,%.4f\n", static_cast<double>(x.t) / 1e9,
                     x.sign > 0 ? "B" : "S", px, static_cast<long long>(x.qty), x.mid, x.fv,
                     static_cast<long long>(x.queue_at_join), static_cast<double>(x.wait_ns) / 1e6,
                     x.kind ? x.kind : '?', x.alone ? 1 : 0, x.sign * (r.mid_at(x.t + kSec) - px), x.sign * (r.mid_at(x.t + 5 * kSec) - px));
      }
      std::fclose(f);
    }
  }
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 2) {
    std::fprintf(stderr,
                 "usage: %s FILE|- [--etf QQQ] [--holdings A,B,..] [--calib HH:MM-HH:MM] [--test HH:MM-HH:MM]\n"
                 "          [--latency-us N] [--cross-fill F] [--size N] [--out DIR]\n",
                 argv[0]);
    return 2;
  }
  BacktestConfig cfg;
  cfg.holdings = split(kDefaultHoldings);
  std::string out = "backtest_out";
  lob::Qty size = 100;
  for (int i = 2; i < argc; ++i) {
    const std::string a = argv[i];
    auto next = [&]() -> const char* {
      if (i + 1 >= argc) {
        std::fprintf(stderr, "missing value for %s\n", a.c_str());
        std::exit(2);
      }
      return argv[++i];
    };
    if (a == "--etf") cfg.etf = next();
    else if (a == "--holdings") cfg.holdings = split(next());
    else if (a == "--calib") {
      if (!parse_window(next(), cfg.calib_start, cfg.calib_end)) return std::fprintf(stderr, "bad --calib\n"), 2;
    } else if (a == "--test") {
      if (!parse_window(next(), cfg.test_start, cfg.test_end)) return std::fprintf(stderr, "bad --test\n"), 2;
    } else if (a == "--latency-us") cfg.latency_ns = std::strtoull(next(), nullptr, 10) * 1000;
    else if (a == "--cross-fill") cfg.cross_fill = std::atof(next());
    else if (a == "--size") size = std::atol(next());
    else if (a == "--out") out = next();
    else {
      std::fprintf(stderr, "unknown argument %s\n", a.c_str());
      return 2;
    }
  }
  if (cfg.calib_end > cfg.test_start) {
    std::fprintf(stderr, "calibration window must end before the test window starts (no look-ahead)\n");
    return 2;
  }

  // Strategy line-up: each adds one idea to the previous one.
  const double skew = 0.01 / 2000;  // 1 cent shift at 2,000 shares
  cfg.strategies = {
      {"naive", Signal::None, -1e9, 0.0, size, 2000, 0},           // always join best bid and offer
      {"skew", Signal::None, 0.0, skew, size, 2000, 0},            // + inventory skew around the mid
      {"basket", Signal::Basket, 0.0, skew, size, 2000, 0},        // + quote only sides the basket supports
      {"imbalance", Signal::Imbalance, 0.0, skew, size, 2000, 0},  // + ... the queue imbalance supports
      {"combined", Signal::Combined, 0.0, skew, size, 2000, 0},    // + both signals
      {"comb_hedged", Signal::Combined, 0.0, skew, size, 2000, 1000},  // combined + basket hedge >1,000 sh
      // + pull the quote when the real queue at our price drops below 1,000 shares
      {"naive_pull", Signal::None, -1e9, 0.0, size, 2000, 0, 1000},
      {"comb_pull", Signal::Combined, 0.0, skew, size, 2000, 0, 1000},
  };

  auto bt = std::make_unique<EtfBacktest>(cfg);
  itch::Parser<EtfBacktest> parser(*bt);
  const auto t0 = std::chrono::steady_clock::now();
  const std::string path = argv[1];
  if (path == "-") {
    std::vector<std::uint8_t> buf(16u << 20);
    std::size_t have = 0;
    while (true) {
      const std::size_t got = std::fread(buf.data() + have, 1, buf.size() - have, stdin);
      have += got;
      const std::size_t used = parser.parse(buf.data(), have);
      std::memmove(buf.data(), buf.data() + used, have - used);
      have -= used;
      if (got == 0) break;
    }
  } else {
    itch::MappedFile f(path);
    parser.parse(f.data(), f.size());
  }
  const BacktestResult r = bt->finish();
  const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
  report(r);
  write_csv(r, out);
  std::printf("\nReplayed in %.1f s. Wrote %s/series.csv and %s/fills_<strategy>.csv\n", secs, out.c_str(), out.c_str());
  return 0;
}
