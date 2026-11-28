# etf-market-maker

[![CI](https://github.com/pranabeshmaity/etf-market-maker/actions/workflows/ci.yml/badge.svg)](https://github.com/pranabeshmaity/etf-market-maker/actions/workflows/ci.yml)

A from-scratch C++20 trading stack in four layers:

1. **Limit order book + matching engine**: price-time priority, limit/market orders, GTC/IOC/FOK, cancel/modify, self-trade prevention.
2. **NASDAQ TotalView-ITCH 5.0 feed handler**: zero-copy parser and full-depth book builder for every listed instrument.
3. **ETF market-making and arbitrage engine**: an agent-based market where a market maker quotes an ETF against its 20-stock basket, hedges, arbitrages and creates/redeems units, with exact PnL attribution and markout analysis.
4. **Real-data backtest: QQQ market making on a full NASDAQ trading day.** QQQ's fair value is learned from 30 of its holdings, an order-level queue-position fill model is applied with order-entry latency, and eight quoting strategies are compared on real order flow.

It's header-only with no third-party dependencies (tests use a tiny built-in framework). Every push is built and tested by GitHub Actions on Linux (GCC 13 and Clang 18 with `-Wall -Wextra -Wpedantic -Werror`, plus an AddressSanitizer/UBSan build) and on macOS (Apple Silicon).

```
                    ┌──────────────────────────────────────────────┐
   ITCH 5.0 file ──▶│ itch::Parser ──▶ itch::BookBuilder           │──▶ BBO CSV, stats
   (mmap)           │  (switch on type, big-endian decode)         │
                    └──────────────────────┬───────────────────────┘
                                           │ same book
                    ┌──────────────────────▼───────────────────────┐
                    │ lob::OrderBook   (pool + intrusive FIFO +    │
                    │                   level vectors + IdMap)     │
                    │ lob::MatchingEngine (matching, STP, events)  │
                    └──────────────────────┬───────────────────────┘
                                           │ the ETF's exchange
   basket of 20 stocks ─▶ NAV ─────────────▼───────────────────────┐
   noise / informed / rival agents ─▶ etf::Simulator ─▶ market maker│──▶ PnL attribution,
                                      (quote, skew, arb, hedge,    │    markouts, CSVs
                                       create/redeem)              │
                    └──────────────────────────────────────────────┘
```

## Build

```bash
# macOS: xcode-select --install && brew install cmake
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure        # 30 tests

# sanitizers
cmake -S . -B build-asan -DTE_SANITIZE=ON -DCMAKE_BUILD_TYPE=Debug && cmake --build build-asan -j && ./build-asan/unit_tests
```

## 1. Order book and matching engine (`include/lob/`)

| File | What it does |
|---|---|
| `order_book.hpp` | Resting liquidity for one instrument. No per-order heap allocation. |
| `matching_engine.hpp` | Matching, order types, modify semantics, self-trade prevention; events go to a compile-time listener (no virtual calls). |
| `id_map.hpp` | Open-addressing hash map (linear probing, backward-shift deletion) from order id to pool slot. |
| `reference_engine.hpp` | A "textbook" `std::map` + `std::list` + `std::unordered_map` engine with identical semantics, used as the test oracle and the benchmark baseline. |

**Design decisions**

- **Orders live in a contiguous pool** and are recycled through a free list. Orders at one price form an intrusive doubly-linked FIFO (by pool index), so cancel is O(1) once the order is found.
- **Price levels are a sorted `std::vector` with the best price at the back.** Most activity is at the touch, so adding or removing the best level is a `push_back`/`pop_back`. Lookups scan up to 8 levels from the top before falling back to binary search.
- **Lazy level deletion.** A level that empties below the top is left in place and reused if liquidity returns to that price. Levels are compacted only when empty ones outnumber live ones, so cancelling a deep order never triggers a large `memmove`.
- **One hash probe per add or cancel.** Duplicate detection uses the result of `insert`, and cancel uses `take`, which finds and erases in a single probe sequence.
- **Modify semantics** match real exchanges: reducing size at the same price keeps queue priority; changing price or increasing size is a cancel/replace and may trade immediately.

**Correctness.** A differential fuzz test runs 20 seeds × 20,000 random operations (all order types, modifies, cancels, self-trade prevention) through both engines and requires **identical event streams and identical books** afterwards.

**Benchmark** (`./build/bench_lob [ops] [seed] [book_size]`): 5M operations on a stationary, realistic flow. About 45% are passive adds clustered near the touch, about 45% are cancels (mostly of recent orders, like HFT quote updates), and 10% are aggressive IOCs. Per-operation latency is measured with `rdtsc` (calibrated, with timer overhead subtracted).

| Throughput | MatchingEngine | std::map baseline | speed-up |
|---|---|---|---|
| Apple Silicon MacBook Pro | **24.1 M ops/s** (41 ns/op) | 14.5 M ops/s (69 ns/op) | **1.66×** |
| 2-vCPU cloud VM (Xeon 2.1 GHz) | 19–26 M ops/s | 15–20 M ops/s | 1.3–1.5× |

Per-operation latency on the x86 VM (TSC timer):

| 2-vCPU cloud VM | MatchingEngine | std::map baseline |
|---|---|---|
| add, p50 / p99 | **47 / 176 ns** | 66 / 251 ns |
| cancel, p50 / p99 | **44 / 158 ns** | 80 / 203 ns |
| aggressive IOC, p50 / p99 | **55 / 225 ns** | 65 / 293 ns |

Numbers on a shared VM are noisy, so treat them as ranges. On Apple Silicon the user-space clock ticks at 24 MHz (~42 ns), which is coarser than a single operation, so `bench_lob` automatically switches to timing batches of 64 consecutive operations (force this anywhere with `--batch`). The workload differs slightly between macOS and Linux because libc++ and libstdc++ implement the random distributions differently.

## 2. ITCH 5.0 feed handler (`include/itch/`)

- `messages.hpp`: all book-relevant ITCH 5.0 messages (`A F E C X D U P Q B R H S`), decoded field by field from big-endian bytes. No `reinterpret_cast` of packed structs, so there are no alignment or UB issues.
- `parser.hpp`: walks `[u16 length][message]` records and dispatches statically to whichever `on(const Msg&)` overloads the handler defines (checked with C++20 `requires`). Truncated messages are counted and skipped; incomplete trailing records are left for the next chunk, so it also works on streaming input.
- `book_builder.hpp`: one `lob::OrderBook` per stock locate (O(1) routing). Applies add/execute/cancel/delete/replace, tracks last price and volume, and reports BBO changes for a watch-list.
- `mapped_file.hpp`: `mmap` + `MADV_SEQUENTIAL`.
- `synthetic.hpp` / `itch_gen`: generates a realistic synthetic day: book never crossed, executions hit the top of book, stationary book size, and short-lived quotes. It keeps a ground-truth model that the tests compare against.

**Run on real NASDAQ data.** NASDAQ publishes free full-day TotalView-ITCH 5.0 captures (every order for every Nasdaq-traded stock, about 3.5–5.5 GB compressed) at `https://emi.nasdaq.com/ITCH/Nasdaq%20ITCH/`:

```bash
curl -O "https://emi.nasdaq.com/ITCH/Nasdaq%20ITCH/07302019.NASDAQ_ITCH50.gz"

# stream it straight from the .gz (no 10+ GB file on disk)
gunzip -c 07302019.NASDAQ_ITCH50.gz | ./build/itch_replay - --watch AAPL,MSFT,QQQ --bbo-csv bbo.csv --top 10

# or decompress once and mmap it (fastest; measures the parser, not gunzip)
gunzip -k 07302019.NASDAQ_ITCH50.gz
./build/itch_replay 07302019.NASDAQ_ITCH50 --watch AAPL,MSFT,QQQ --top 10
```

On a correct replay of a real day, `unknown order refs` must be 0: every execution, cancel, delete and replace refers to an order the builder already knows.

**Results on synthetic captures.** The message mix is close to a real day: about 40% adds, 36% deletes, 8% replaces, 8% partial cancels, 6% executions and 1% hidden trades. Every run ended with 0 unknown order references.

| machine | capture | parse only | parse + full-depth book build |
|---|---|---|---|
| Apple Silicon MacBook Pro | 5M messages, 100 symbols | not measured | **11.7 M msg/s** (85 ns/msg) |
| 2-vCPU cloud VM (Xeon 2.1 GHz) | 30M messages, 200 symbols | ~79 M msg/s, 2.4 GB/s | ~7.8 M msg/s (128 ns/msg) |

The book build is memory-bound: messages jump randomly between 200 books. Ground-truth tests check every resting order and every price level of every book after 300k messages fed in random-size chunks.

## 3. ETF market-making and arbitrage engine (`include/etf/`)

An ETF on a 20-stock basket trades on the matching engine above. Every 50 ms:

1. **The basket moves** (one market factor plus idiosyncratic noise). The market maker recomputes **fair value = NAV = Σ sharesᵢ × priceᵢ** from live constituent prices.
2. **Noise traders** either take liquidity, paying at most a random tolerance through their own *stale* view of NAV, or post limit orders priced off a 3-second-old NAV. Those stale orders are sometimes mispriced.
3. **Informed traders** know NAV 5 seconds ahead and pick off quotes that are about to be wrong.
4. **A rival liquidity provider**, slower (250 ms-old NAV) and inventory-blind, competes for the same flow and loses queue priority every time it re-quotes.
5. **The market maker:**
   - **Arbitrage:** takes resting orders mispriced vs NAV, but only when the mispricing beats its *all-in* cost. If the trade reduces risk, that's just the taker fee; otherwise the basket hedge cost is added and the trade is hedged immediately.
   - **Hedging:** hedges net delta with the basket once it passes a threshold.
   - **Create/redeem:** when its gross ETF position hits a balance-sheet limit, it nets ETF against basket through the issuer one creation unit at a time.
   - **Quoting:** re-quotes post-only around a **reservation price skewed by inventory** (`r = NAV − skew × delta`). It keeps queue priority when the price hasn't changed.
   - **Close:** finishes the day flat.

Positions are marked at NAV, so total PnL decomposes **exactly** into spread capture + inventory + rebates − fees − hedging − create/redeem. The simulator checks this identity, and it holds to about 1e-8 $. Edge at fill across all participants is checked to be zero-sum.

```bash
./build/etf_sim                       # one day, full report + CSVs in etf_out/
./build/etf_sim --sweep               # spread × informed-flow grid, hedge-threshold sweep
python3 scripts/plot_etf.py etf_out docs
```

**One simulated day** (seed 1, Apple Silicon MacBook Pro; the random path differs between libc++ and libstdc++, so Linux runs simulate a different day):

```
PnL attribution ($, marked at NAV)
  spread capture (edge at fill)     +82256.48
  inventory mark-to-market           -7020.04
  maker rebates                     +12528.20
  taker fees                         -6283.20
  basket hedging costs               -9302.09
  create/redeem fees                 -3250.00
  total                             +68929.35   (attribution error 7.67e-09)

Markouts (cents/share, MM perspective; decay = adverse selection)
  counterparty     at fill       1s       5s      30s      60s
  noise              0.991    0.992    0.988    0.945    0.968
  informed           0.827    0.424   -1.330   -1.169   -1.356
```

![PnL attribution](docs/pnl_attribution.png)
![Markouts](docs/markouts.png)
![Positions](docs/positions.png)
![Quotes](docs/quotes_zoom.png)

**What the sweeps show** (`etf_sim --sweep`; PnL $ | market-maker share of volume | adverse selection in c/share):

```
  half-spread $      informed 0.00/s            informed 0.25/s            informed 0.60/s
  0.003             +71014   80%  0.02c       +65962   77%  0.09c       +62349   73%  0.22c
  0.006             +73084   75%  0.03c       +68929   70%  0.09c       +67565   66%  0.21c
  0.010             +67956   65%  0.02c       +66223   61%  0.09c       +64867   55%  0.20c
  0.015             +46412   49%  0.02c       +44855   44%  0.08c       +43055   39%  0.15c

  hedge threshold    PnL $   hedge cost    inventory   max |delta|
  500              +50928       -36849        -1256         2600
  2000             +67348       -13745        -5778         4000
  4000             +68929        -9302        -7020         5200
  8000             +68929        -9302        -7020         5200
```

- **Spread trade-off.** Quoting tighter wins market share from the rival but gets picked off more by informed flow. Quoting wider protects each fill but loses volume. PnL peaks in the middle.
- **Adverse selection grows with informed flow**, and is concentrated at tight spreads.
- **Over-hedging is expensive.** Hedging at 500 shares instead of 4,000 costs about $27.5k a day more in basket transaction costs to save about $5.8k of inventory loss.
- **Skew does most of the risk management for free.** Thresholds of 4,000 and above give identical results: the inventory skew in the quotes already keeps net delta under about 5,200 shares, so the hedge rarely needs to fire.

**Limitations (on purpose).** The market maker sees NAV with zero latency, the basket is hedged at NAV plus a fixed cost (no constituent order books, no market impact), and the noise flow is stylised. Absolute PnL and Sharpe are therefore far higher than a real desk's. The point of the model is the *trade-offs* and the *attribution machinery*, not the level.

## 4. Real-data backtest: QQQ market making on NASDAQ ITCH (`include/bt/`)

This section replays the real NASDAQ order flow of 30 July 2019: QQQ and 30 of its largest holdings, rebuilt order by order with the ITCH handler above. It covers 16M messages, and a full day replays in 5 s.

**Fair value.** From 09:35 to 10:00 the backtest regresses QQQ's 1-second log returns on its holdings' returns with ridge regression (`ridge.hpp`), so the basket weights are learned from the data instead of hard-coded. From 10:00 it:

- tracks the basket index `L = Σ βᵢ ln(microprice_i)`;
- smooths the QQQ-vs-basket basis with a 60-second EMA, which absorbs the holdings left out of the model;
- defines three signals:
  - **basket** = ln(basket fair value) − ln(QQQ mid);
  - **imbalance** = (QQQ microprice − mid) / mid. QQQ trades in 1-cent ticks, so the sizes of the bid and ask queues say which way the next tick is more likely to go;
  - **combined** = basket + imbalance.

**Fill model (`sim_order.hpp`).** ITCH is order-by-order data, so the backtest knows exactly which real orders were ahead of a simulated order in the FIFO queue.

- A simulated order joins the back of its price level 200 µs after the decision. It is post-only: if the market has moved through its price by then, it's rejected.
- Executions, cancels and replaces of the orders ahead of it shrink its queue.
- It fills in one of three ways, and every fill is tagged with which one:
  - **queue**: an order *behind* it trades;
  - **sweep**: the market trades through its price;
  - **cross**: a new contra order arrives at its price.
- Decisions run on a 10 ms grid and only ever see past messages.

**Strategies.** Each one adds a single idea to the previous one:

| strategy | quoting rule |
|---|---|
| `naive` | always join the best bid and offer |
| `skew` | + shift quotes with inventory |
| `basket`, `imbalance`, `combined` | + quote a side only when that signal says it has edge |
| `comb_hedged` | + hedge inventory above 1,000 shares by trading the regression basket at the holdings' real bid/ask |
| `naive_pull`, `comb_pull` | + **event-driven quote pulling**: cancel as soon as the real queue at our price falls below 1,000 shares, and never join a thinner level (the cancel still takes 200 µs to land) |

```bash
# cut QQQ + its 30 holdings out of the full day once (about 75 s, 486 MB)...
gunzip -c 07302019.NASDAQ_ITCH50.gz | ./build/itch_filter - qqq_day.itch QQQ,MSFT,AAPL,AMZN,FB,GOOGL,GOOG,INTC,CSCO,CMCSA,PEP,ADBE,NFLX,PYPL,NVDA,AMGN,COST,TXN,AVGO,CHTR,GILD,SBUX,QCOM,BKNG,MDLZ,TMUS,ADP,INTU,ISRG,CSX,MU
# ...then iterate on it in seconds
./build/etf_backtest qqq_day.itch --test 10:00-15:55
python3 scripts/plot_backtest.py backtest_out docs
# (or stream straight from the archive: gunzip -c 07302019.NASDAQ_ITCH50.gz | ./build/etf_backtest - --test 10:00-15:55)
```

**Results, 10:00–15:55, all out of sample for the model** (full report: [`docs/backtest_report.txt`](docs/backtest_report.txt)):

```
Fair value model: in-sample R^2 0.748, out-of-sample R^2 0.550 (1-second returns), sum of betas 0.891
  largest weights: MSFT 0.185 AAPL 0.143 CSCO 0.087 FB 0.064 AMZN 0.047 ...

Signals vs forward QQQ mid returns (100 ms grid, n = 213,000)
  signal      correlation (1s / 5s / 30s)    hit rate (1s / 5s / 30s)
  basket      0.104  0.066  0.055            61.3%  56.3%  55.2%
  imbalance   0.296  0.203  0.093            79.7%  71.1%  58.2%
  combined    0.180  0.119  0.076            68.6%  60.5%  56.6%

Market making (100-share quotes, 200 us latency; edge and markouts in cents/share)
  strategy     fills   shares  edge@fill  markout 1s    5s    30s   rebates    costs     PnL $
  naive         9905   921437    0.110     -0.215  -0.216  -0.222   1842.87     4.68   -948.13
  skew          9744   906262    0.111     -0.214  -0.214  -0.231   1812.52     3.12   -460.66
  basket        6118   571814    0.113     -0.199  -0.195  -0.142   1143.63     1.82   +549.67
  imbalance     8761   820041    0.113     -0.199  -0.186  -0.156   1640.08     0.86   +180.36
  combined      4140   389247    0.123     -0.186  -0.172  -0.070    778.49     0.76   +659.38
  comb_hedged   4279   402312    0.124     -0.194  -0.203  -0.130    804.62  2454.28   -333.68
  naive_pull     627    58457    0.451     +0.094  +0.079  -0.034    116.91    14.20  +1098.92
  comb_pull      418    38721    0.509     +0.217  +0.236  +0.157     77.44     9.37   +374.34

How each strategy got filled
  strategy      queue  sweep  cross  | last order left at our price
  naive          25%     0%    75%   |  75%
  combined       25%     0%    74%   |  75%
  naive_pull     74%     1%    25%   |  26%
  comb_pull      80%     1%    19%   |  20%
```

![Edge at fill](docs/backtest_edge_at_fill.png)
![Markouts](docs/backtest_markouts.png)
![Fair value](docs/backtest_fair_value.png)
![PnL](docs/backtest_pnl.png)

**What the real data says**

- **In a 1-cent-tick ETF, the danger is being last in line.**
  - A naive order joins behind about 1,800 shares. Three quarters of its fills come after every real order at its price has already gone, so it is the last bid left when the level flips and the first seller to post there trades with it.
  - Those fills capture no spread against the mid just before the fill. The fills that come from an order *behind* it trading earn the full half-cent.
  - A 10 ms decision loop reacts too slowly to escape this, and the tagged fill types show the mechanism directly.
- **Pulling quotes when the queue thins fixes most of it.** Watching the same feed and cancelling when the real queue at our price drops below 1,000 shares:
  - cuts last-in-line fills from 75% to 20–26%;
  - raises the spread captured from 0.11¢ to 0.45–0.51¢ a share;
  - turns markouts positive (`comb_pull`: +0.22¢ at 1 s, +0.24¢ at 5 s, +0.16¢ at 30 s, before the 0.2¢ rebate).

  The threshold was picked on 10:00–11:00. From 11:00 to 15:55, out of sample, `comb_pull` earns +0.27¢ at 1 s and +0.37¢ at 5 s, against −0.19¢ for `naive`. The cost is volume: 10–20× fewer shares traded.
- **The signals stack.** The basket explains 55% of QQQ's 1-second moves out of sample, and order-book imbalance calls the next tick 80% of the time. Measured by adverse selection at 30 s, each layer helps: naive −0.22¢, basket −0.14¢, imbalance −0.16¢, combined −0.07¢, comb_pull +0.16¢.
- **Hedging with the basket costs more than it saves at this horizon.** Crossing 30 stocks' spreads cost $2,454, against $805 of rebates.
- **One day of PnL is mostly inventory noise.** Most of naive's −$948 comes from a 45-cent rally just after 14:00, which caught it short close to its 2,000-share limit. That's why the analysis leans on markouts and fill decomposition rather than on PnL.

**Robustness checks** (`scripts/sweep.py`)

```bash
python3 scripts/sweep.py latency qqq_day.itch   # 7 latencies + a pessimistic fill model; writes docs/sweep_latency.csv
```

*Speed is the edge.* The same day was replayed with order entry and cancel latency from 20 µs to 2 ms:

```
1-second markout (cents/share) by order latency
latency      20 us   50 us  100 us  200 us  500 us    1 ms    2 ms
naive       -0.216  -0.216  -0.215  -0.215  -0.216  -0.217  -0.221
combined    -0.184  -0.183  -0.184  -0.186  -0.182  -0.185  -0.190
naive_pull  +0.304  +0.171  +0.106  +0.094  -0.014  -0.094  -0.132
comb_pull   +0.434  +0.342  +0.251  +0.217  +0.062  -0.028  -0.091
```

![Latency](docs/backtest_latency.png)

- Strategies that never react (`naive`, `combined`) lose the same amount at every speed.
- Quote pulling only pays when the cancel lands before the level flips. At 20 µs `comb_pull` is the last order left in only 2% of its fills, against 67% at 2 ms, and its edge disappears somewhere between 0.5 and 1 ms. That puts a number on why market makers spend so much on latency.

*Pessimistic fill model.* `--cross-fill 0` assumes every contra order that arrived at our price was post-only, so it never trades with us. That removes the "cross" fills, the model's most optimistic assumption:

```
no crossing fills (200 us)  fills  edge@fill  markout 1s    5s     30s
naive                        2522    0.501     -0.219    -0.238  -0.215
combined                     1213    0.514     -0.054    -0.032  +0.057
naive_pull                    460    0.617     +0.295    +0.310  +0.341
comb_pull                     336    0.635     +0.366    +0.418  +0.429
```

The conclusion holds. Even when every remaining fill earns the full half spread, joining the queue naively loses 0.22¢ a share within a second, while the pull strategies earn +0.30¢ to +0.37¢.

**Caveats.**

- Fills are optimistic: the simulated orders add liquidity without displacing anyone, and the busiest strategy's fills equal 33% of QQQ's NASDAQ volume.
- A "cross" fill assumes the contra order would have traded with us, when a post-only order would have been rejected. The pessimistic run above removes those fills, and the conclusion holds.
- Only NASDAQ's own book is visible.
- It is one day, and fees and rebates are flat approximations of the 2019 schedule.

## Repository layout

```
include/lob/     order book, matching engine, hash map, reference engine
include/itch/    ITCH 5.0 messages, parser, book builder, mmap, writer, synthetic feed
include/etf/     config, basket model, accounting, simulator
include/bt/      real-data backtest: ridge regression, queue-position order, ETF backtest
apps/            itch_replay, itch_gen, itch_filter, etf_sim, etf_backtest
bench/           bench_lob
tests/           unit, differential-fuzz and ground-truth tests
scripts/         plot_etf.py, plot_backtest.py, sweep.py (latency / multi-day robustness)
.github/         CI: build + tests on Linux (GCC, Clang, sanitizers) and macOS
docs/            charts
```

## Roadmap

- Price-indexed ladder (array by tick, with a bitmap for the best price) for O(1) level access in banded instruments.
- Ladder quoting (resting one tick behind the touch) to win queue priority before a level becomes the best price.
- A combined signal weighted by regression on forward returns, and hedging with futures instead of the basket.
- Options market-making module: Heston simulation, SVI surface, delta hedging.
- Pin threads to cores, use huge pages, and run the latency benchmark on bare metal.
