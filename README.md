# etf-market-maker

[![CI](https://github.com/pranabeshmaity/etf-market-maker/actions/workflows/ci.yml/badge.svg)](https://github.com/pranabeshmaity/etf-market-maker/actions/workflows/ci.yml)

A C++ trading stack built from scratch in three layers: a limit order book and matching engine, a NASDAQ ITCH 5.0 feed handler, and an ETF market-making and arbitrage simulator. Header-only with no third-party dependencies, clean under `-Wall -Wextra -Wpedantic`, and tested under AddressSanitizer and UBSan.

## Highlights

**1. Order book and matching engine** (`include/lob/`)
- Price-time priority, limit/market orders, GTC/IOC/FOK, cancel/modify with exchange-style queue priority, self-trade prevention
- No per-order heap allocation: contiguous order pool, intrusive FIFOs, sorted price levels, custom open-addressing hash map
- Verified against a reference `std::map` engine with a differential fuzz test (20 seeds × 20,000 random operations)
- **24.1M ops/s on Apple Silicon, 1.66× faster than the std::map baseline**; p50 add/cancel latency of 47/44 ns on an x86 VM

**2. ITCH 5.0 feed handler** (`include/itch/`)
- Zero-copy mmap parser with compile-time dispatch (C++20 `requires`) and a full-depth book for every instrument
- **68–77M messages/s parsing (2.3–2.6 GB/s)**, about 7M messages/s with full book building

**3. ETF market making and arbitrage** (`include/etf/`)
- A market maker quotes an ETF against its 20-stock basket, skews quotes by inventory, hedges, arbitrages and creates/redeems units
- It competes with noise traders, informed traders and a slower rival liquidity provider
- PnL splits **exactly** into spread capture, inventory, rebates, fees, hedging and create/redeem costs (error about 1e-8 $), with markouts to measure adverse selection
- Parameter sweeps show the spread vs adverse-selection trade-off, and that inventory skew does most of the risk management

![PnL attribution](docs/pnl_attribution.png)

## Build and run

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure   # 23 tests
./build/bench_lob                            # order book benchmark
./build/etf_sim                              # one simulated trading day
```

To replay real NASDAQ data, download an ITCH sample from https://emi.nasdaq.com/ITCH/Nasdaq%20ITCH/ and run `./build/itch_replay <file> --watch AAPL,SPY`.

## Layout

```
include/lob/   order book, matching engine, hash map, reference engine
include/itch/  ITCH parser, book builder, synthetic feed
include/etf/   basket model, accounting, simulator
apps/  bench/  tests/  scripts/  docs/
```

The ETF model is deliberately simplified (zero-latency NAV, fixed hedging cost), so its value is in the trade-offs and the attribution, not the absolute PnL.