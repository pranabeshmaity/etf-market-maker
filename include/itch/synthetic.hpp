#pragma once
// Synthetic ITCH 5.0 day generator with a ground-truth book model.
//
// Emits a plausible message mix (adds, executions, cancels, deletes,
// replaces, hidden trades) over many symbols. Like the real feed:
//   * passive adds are priced relative to the opposite best, so the visible
//     book is never crossed (marketable flow shows up as executions);
//   * executions always hit the oldest order at the best price;
//   * the number of resting orders per symbol stays roughly stationary.
// It tracks the true resting quantity of every order, so tests can compare
// the BookBuilder's reconstruction against the generator's truth.

#include <algorithm>
#include <cstdint>
#include <iterator>
#include <map>
#include <random>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

#include "itch/writer.hpp"

namespace itch {

class SyntheticFeed {
 public:
  struct TruthOrder {
    std::uint16_t locate;
    char side;
    std::uint32_t price;
    std::uint32_t shares;
  };

  SyntheticFeed(int num_symbols, std::uint64_t seed, std::size_t orders_per_symbol = 1500)
      : rng_(seed), w_(buf_), target_live_(orders_per_symbol * static_cast<std::size_t>(num_symbols)) {
    for (int i = 0; i < num_symbols; ++i) {
      symbols_.push_back(make_symbol(i));
      mids_.push_back(100 * (2000 + static_cast<std::uint32_t>(rng_() % 30000)));  // $20 - $320, whole cents
    }
    books_.resize(static_cast<std::size_t>(num_symbols) + 1);
  }

  // Start-of-day records: system event + stock directory for every symbol.
  void begin_day() {
    w_.system_event(ts_, 'O');
    for (std::size_t i = 0; i < symbols_.size(); ++i)
      w_.stock_directory(ts_, static_cast<std::uint16_t>(i + 1), symbols_[i], i == 0);
    ts_ = 34200ULL * 1'000'000'000ULL;  // 09:30:00
    w_.system_event(ts_, 'Q');
  }

  void end_day() { w_.system_event(ts_, 'M'); }

  // Emits one order-flow message.
  void step() {
    ts_ += 1 + rng_() % 20000;  // up to 20 us between messages
    const int r = static_cast<int>(rng_() % 100);
    // Message mix close to a real ITCH day: mostly adds and deletes, a few
    // partial cancels/replaces/executions, ~1% hidden trades. Below the
    // target book size adds win, above it deletes win, so the number of
    // resting orders stays roughly stationary.
    const int add_pct = live_.size() < target_live_ ? 52 : 28;
    if (live_.size() < 64 || r < add_pct) {
      add();
    } else if (r < 77) {
      del();
    } else if (r < 85) {
      cancel_partial();
    } else if (r < 93) {
      replace();
    } else if (r < 98) {
      execute(false);
    } else if (r < 99) {
      execute(true);
    } else {
      hidden_trade();
    }
  }

  std::vector<std::uint8_t>& buffer() { return buf_; }
  const std::unordered_map<std::uint64_t, TruthOrder>& truth() const { return orders_; }
  const std::vector<std::string>& symbols() const { return symbols_; }

 private:
  static std::string make_symbol(int i) {
    std::string s;
    int v = i;
    do {
      s.insert(s.begin(), static_cast<char>('A' + v % 26));
      v = v / 26 - 1;
    } while (v >= 0);
    return "S" + s;  // SA, SB, ... SAA ...
  }

  std::uint16_t pick_locate() { return static_cast<std::uint16_t>(1 + rng_() % symbols_.size()); }

  void add() {
    const std::uint16_t loc = pick_locate();
    const char side = (rng_() & 1) ? 'B' : 'S';
    const std::uint32_t depth_cents = static_cast<std::uint32_t>(std::geometric_distribution<int>(0.3)(rng_));
    // Anchor on the opposite best (never cross it) or on the mid if empty.
    const Book& b = books_[loc];
    std::uint32_t px;
    if (side == 'B') {
      const std::uint32_t ref_px = b.asks.empty() ? mids_[loc - 1] : b.asks.begin()->first;
      px = ref_px - 100 * (1 + depth_cents);
    } else {
      const std::uint32_t ref_px = b.bids.empty() ? mids_[loc - 1] : b.bids.rbegin()->first;
      px = ref_px + 100 * (1 + depth_cents);
    }
    const std::uint32_t shares = 100 * (1 + static_cast<std::uint32_t>(rng_() % 10));
    const std::uint64_t ref = next_ref_++;
    w_.add(ts_, loc, ref, side, shares, symbols_[loc - 1], px, rng_() % 10 == 0);
    insert(ref, TruthOrder{loc, side, px, shares});
  }

  void del() {
    const std::uint64_t ref = random_live();
    w_.del(ts_, orders_[ref].locate, ref);
    erase(ref);
  }

  void cancel_partial() {
    const std::uint64_t ref = random_live();
    TruthOrder& o = orders_[ref];
    const std::uint32_t n = 1 + static_cast<std::uint32_t>(rng_() % o.shares);
    w_.cancel(ts_, o.locate, ref, n);
    reduce(ref, n);
  }

  void replace() {
    const std::uint64_t ref = random_live();
    TruthOrder o = orders_[ref];
    const std::uint64_t neu = next_ref_++;
    const int move = static_cast<int>(rng_() % 5) - 2;
    o.price = static_cast<std::uint32_t>(static_cast<int>(o.price) + move * 100);
    const Book& b = books_[o.locate];  // a replace must not cross the opposite side
    if (o.side == 'B' && !b.asks.empty()) o.price = std::min(o.price, b.asks.begin()->first - 100);
    if (o.side == 'S' && !b.bids.empty()) o.price = std::max(o.price, b.bids.rbegin()->first + 100);
    o.shares = 100 * (1 + static_cast<std::uint32_t>(rng_() % 10));
    w_.replace(ts_, o.locate, ref, neu, o.shares, o.price);
    erase(ref);
    insert(neu, o);
  }

  // A marketable order arrives: it executes against the oldest order at the
  // best price on one side (as the exchange's matching engine would).
  void execute(bool with_price) {
    const std::uint16_t loc = pick_locate();
    const Book& b = books_[loc];
    const bool hit_bid = (rng_() & 1) ? !b.bids.empty() : b.asks.empty();
    if (b.bids.empty() && b.asks.empty()) return add();
    const std::uint64_t ref = hit_bid ? *b.bids.rbegin()->second.begin() : *b.asks.begin()->second.begin();
    TruthOrder& o = orders_[ref];
    const std::uint32_t n = 1 + static_cast<std::uint32_t>(rng_() % o.shares);
    if (with_price)
      w_.executed_with_price(ts_, o.locate, ref, n, ++match_, o.price);
    else
      w_.executed(ts_, o.locate, ref, n, ++match_);
    reduce(ref, n);
  }

  void hidden_trade() {
    const std::uint16_t loc = pick_locate();
    const Book& b = books_[loc];
    std::uint32_t px = mids_[loc - 1];
    if (!b.bids.empty() && !b.asks.empty()) px = (b.bids.rbegin()->first + b.asks.begin()->first) / 2;
    w_.trade(ts_, loc, 'B', 100, symbols_[loc - 1], px, ++match_);
  }

  // Per-symbol price levels: price -> refs (smaller ref = older order).
  struct Book {
    std::map<std::uint32_t, std::set<std::uint64_t>> bids, asks;
  };
  std::map<std::uint32_t, std::set<std::uint64_t>>& side_map(const TruthOrder& o) {
    return o.side == 'B' ? books_[o.locate].bids : books_[o.locate].asks;
  }

  // live-order bookkeeping with O(1) random selection
  void insert(std::uint64_t ref, const TruthOrder& o) {
    orders_[ref] = o;
    pos_[ref] = live_.size();
    live_.push_back(ref);
    side_map(o)[o.price].insert(ref);
  }
  void erase(std::uint64_t ref) {
    const TruthOrder& o = orders_[ref];
    auto& m = side_map(o);
    auto lvl = m.find(o.price);
    lvl->second.erase(ref);
    if (lvl->second.empty()) {
      if (o.side == 'B' ? lvl == std::prev(m.end()) : lvl == m.begin()) mids_[o.locate - 1] = o.price;  // remember last touch
      m.erase(lvl);
    }
    const std::size_t p = pos_[ref];
    live_[p] = live_.back();
    pos_[live_[p]] = p;
    live_.pop_back();
    pos_.erase(ref);
    orders_.erase(ref);
  }
  void reduce(std::uint64_t ref, std::uint32_t n) {
    TruthOrder& o = orders_[ref];
    if (n >= o.shares)
      erase(ref);
    else
      o.shares -= n;
  }
  // Real order flow is dominated by short-lived orders (quotes that are
  // placed and pulled within milliseconds), so most deletes/cancels/replaces
  // target recently added orders; the rest hit anything in the book.
  std::uint64_t random_live() {
    const std::size_t n = live_.size();
    if (rng_() % 4 != 0) {
      const std::size_t window = n < 4096 ? n : 4096;
      return live_[n - 1 - rng_() % window];
    }
    return live_[rng_() % n];
  }

  std::mt19937_64 rng_;
  std::vector<std::uint8_t> buf_;
  Writer w_;
  std::vector<std::string> symbols_;
  std::vector<std::uint32_t> mids_;
  std::vector<Book> books_;
  std::size_t target_live_;
  std::unordered_map<std::uint64_t, TruthOrder> orders_;
  std::unordered_map<std::uint64_t, std::size_t> pos_;
  std::vector<std::uint64_t> live_;
  std::uint64_t next_ref_ = 1;
  std::uint64_t match_ = 0;
  std::uint64_t ts_ = 4ULL * 3600 * 1'000'000'000ULL;  // 04:00
};

}  // namespace itch
