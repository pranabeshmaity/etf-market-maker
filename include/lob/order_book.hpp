#pragma once
// Single-instrument limit order book with price-time priority.
//
// Layout (all contiguous, no per-order heap allocation):
//   * orders_  : pool of Order nodes, recycled through a free list. Orders at
//                the same price are linked in FIFO order by pool index
//                (intrusive doubly-linked list), so cancel is O(1) once found.
//   * bids_/asks_ : sorted vectors of price levels with the BEST level at the
//                back. Almost all activity happens at or near the top of the
//                book, so inserting/removing the best level is a push_back /
//                pop_back, and a lookup is a short scan over a cache-friendly
//                array instead of a red-black-tree walk. Levels that empty
//                out below the top are left in place (lazy deletion) and are
//                reused when liquidity returns to that price; they are only
//                compacted when they outnumber live levels, so cancelling
//                deep orders never triggers a large memmove.
//   * ids_     : open-addressing hash map OrderId -> pool index.
//
// The book itself never matches; it only stores resting liquidity. Matching
// lives in MatchingEngine, and the ITCH BookBuilder drives the same book
// directly from exchange messages.

#include <algorithm>
#include <cassert>
#include <cstddef>
#include <optional>
#include <vector>

#include "lob/id_map.hpp"
#include "lob/types.hpp"

namespace lob {

struct Order {
  OrderId id;
  Price price;
  Qty qty;  // remaining quantity
  std::uint32_t prev;
  std::uint32_t next;
  std::uint32_t owner;  // participant id (0 = anonymous); used for self-trade prevention
  Side side;
};

struct Level {
  Price price;
  Qty total;           // sum of remaining qty at this price
  std::uint32_t head;  // oldest order (fills first)
  std::uint32_t tail;  // newest order
  std::uint32_t count;
};

struct TopOfBook {
  std::optional<Price> bid;
  Qty bid_qty = 0;
  std::optional<Price> ask;
  Qty ask_qty = 0;
};

class OrderBook {
 public:
  explicit OrderBook(std::size_t expected_orders = 1024) : ids_(expected_orders * 2) {
    orders_.reserve(expected_orders);
  }

  // ---- mutation -----------------------------------------------------------

  // Adds a resting order at the back of its price level. Returns false if the
  // id is already live or qty <= 0.
  bool add(OrderId id, Side side, Price price, Qty qty, std::uint32_t owner = 0) {
    if (qty <= 0 || id == IdMap::kEmptyKey) return false;
    const std::uint32_t idx = alloc();
    if (!ids_.insert(id, idx)) {  // duplicate live id: one probe detects it
      free_.push_back(idx);
      return false;
    }
    Order& o = orders_[idx];
    o = Order{id, price, qty, kNil, kNil, owner, side};

    Level& lvl = level_for_insert(side, price);
    o.prev = lvl.tail;
    if (lvl.tail != kNil)
      orders_[lvl.tail].next = idx;
    else
      lvl.head = idx;
    lvl.tail = idx;
    lvl.total += qty;
    ++lvl.count;
    return true;
  }

  // Removes an order entirely and returns the quantity it still had
  // (0 if the id is unknown). Single hash probe.
  Qty remove(OrderId id) {
    std::uint32_t idx;
    if (!ids_.take(id, idx)) return 0;
    const Qty q = orders_[idx].qty;
    unlink(idx);
    return q;
  }

  bool cancel(OrderId id) { return remove(id) != 0; }

  // Reduces an order by `by` shares (removes it if it reaches zero). Keeps
  // time priority. Returns false if unknown.
  bool reduce(OrderId id, Qty by) {
    const std::uint32_t* idx = ids_.find(id);
    if (idx == nullptr) return false;
    reduce_index(*idx, by);
    return true;
  }

  // Index-based variants used by the matching engine (no hash lookup).
  void reduce_index(std::uint32_t idx, Qty by) {
    Order& o = orders_[idx];
    if (by >= o.qty) {
      remove_index(idx);
      return;
    }
    o.qty -= by;
    level_ref(o.side, o.price).total -= by;
  }

  void remove_index(std::uint32_t idx) {
    ids_.erase(orders_[idx].id);
    unlink(idx);
  }

  void clear() {
    orders_.clear();
    free_.clear();
    bids_.clear();
    asks_.clear();
    empty_levels_[0] = empty_levels_[1] = 0;
    ids_.clear();
  }

  // ---- queries ------------------------------------------------------------

  const Order* find(OrderId id) const {
    const std::uint32_t* idx = ids_.find(id);
    return idx ? &orders_[*idx] : nullptr;
  }
  bool contains(OrderId id) const { return ids_.find(id) != nullptr; }
  const Order& order_at(std::uint32_t idx) const { return orders_[idx]; }

  // Best level on a side (highest bid / lowest ask), or nullptr if empty.
  const Level* best_level(Side side) const {
    const auto& levels = side_levels(side);
    return levels.empty() ? nullptr : &levels.back();
  }

  std::optional<Price> best_bid() const {
    return bids_.empty() ? std::nullopt : std::optional<Price>(bids_.back().price);
  }
  std::optional<Price> best_ask() const {
    return asks_.empty() ? std::nullopt : std::optional<Price>(asks_.back().price);
  }

  TopOfBook top() const {
    TopOfBook t;
    if (!bids_.empty()) {
      t.bid = bids_.back().price;
      t.bid_qty = bids_.back().total;
    }
    if (!asks_.empty()) {
      t.ask = asks_.back().price;
      t.ask_qty = asks_.back().total;
    }
    return t;
  }

  // Live level at `price`, or nullptr if there is no resting order there.
  const Level* level_at(Side side, Price price) const {
    const auto& levels = side_levels(side);
    const std::size_t pos = find_level_pos(side, price);
    return (pos < levels.size() && levels[pos].price == price && levels[pos].count > 0) ? &levels[pos] : nullptr;
  }

  Qty volume_at(Side side, Price price) const {
    const auto& levels = side_levels(side);
    const std::size_t pos = find_level_pos(side, price);
    return (pos < levels.size() && levels[pos].price == price) ? levels[pos].total : 0;
  }

  // Visits up to `max_levels` non-empty levels from best to worst:
  // f(const Level&).
  template <class F>
  void for_each_level(Side side, F&& f, std::size_t max_levels = static_cast<std::size_t>(-1)) const {
    const auto& levels = side_levels(side);
    std::size_t n = 0;
    for (auto it = levels.rbegin(); it != levels.rend() && n < max_levels; ++it) {
      if (it->count == 0) continue;
      f(*it);
      ++n;
    }
  }

  // Visits orders at one level in time priority: f(const Order&).
  template <class F>
  void for_each_order(const Level& lvl, F&& f) const {
    for (std::uint32_t i = lvl.head; i != kNil; i = orders_[i].next) f(orders_[i]);
  }

  std::size_t order_count() const { return ids_.size(); }
  std::size_t level_count(Side side) const { return side_levels(side).size() - empty_levels_[static_cast<int>(side)]; }
  bool empty() const { return ids_.size() == 0; }

 private:
  // Bids are sorted ascending (best = highest = back); asks descending.
  std::vector<Level>& side_levels(Side s) { return s == Side::Buy ? bids_ : asks_; }
  const std::vector<Level>& side_levels(Side s) const { return s == Side::Buy ? bids_ : asks_; }

  // Position of `price` in the side's level vector: the index of its level if
  // it exists, otherwise the index where it would be inserted.
  //
  // Activity is concentrated at the top of the book (the back of the
  // vector), so we first scan a few levels linearly from the back, which is
  // branch-predictable and stays in one or two cache lines, and only fall
  // back to binary search for deep prices.
  std::size_t find_level_pos(Side side, Price price) const {
    return side == Side::Buy ? find_pos<true>(bids_, price) : find_pos<false>(asks_, price);
  }

  template <bool kBid>
  static std::size_t find_pos(const std::vector<Level>& levels, Price price) {
    constexpr std::size_t kLinear = 8;
    // `better(l)`: level l sits strictly closer to the top of book than `price`.
    auto better = [price](const Level& l) { return kBid ? l.price > price : l.price < price; };
    std::size_t i = levels.size();
    const std::size_t lim = i > kLinear ? i - kLinear : 0;
    while (i > lim && better(levels[i - 1])) --i;
    if (i == lim && i > 0 && better(levels[i - 1])) {
      auto it = std::partition_point(levels.begin(), levels.begin() + static_cast<std::ptrdiff_t>(i),
                                     [&](const Level& l) { return !better(l); });
      i = static_cast<std::size_t>(it - levels.begin());
    }
    if (i > 0 && levels[i - 1].price == price) return i - 1;
    return i;
  }

  Level& level_ref(Side side, Price price) {
    auto& levels = side_levels(side);
    const std::size_t pos = find_level_pos(side, price);
    assert(pos < levels.size() && levels[pos].price == price);
    return levels[pos];
  }

  Level& level_for_insert(Side side, Price price) {
    auto& levels = side_levels(side);
    const std::size_t pos = find_level_pos(side, price);
    if (pos < levels.size() && levels[pos].price == price) {
      if (levels[pos].count == 0) --empty_levels_[static_cast<int>(side)];  // revive a lazily-deleted level
      return levels[pos];
    }
    auto it = levels.insert(levels.begin() + static_cast<std::ptrdiff_t>(pos), Level{price, 0, kNil, kNil, 0});
    return *it;
  }

  // Detaches pool slot `idx` from its level and recycles it (id map untouched).
  void unlink(std::uint32_t idx) {
    Order& o = orders_[idx];
    auto& levels = side_levels(o.side);
    const std::size_t pos = find_level_pos(o.side, o.price);
    assert(pos < levels.size() && levels[pos].price == o.price);
    Level& lvl = levels[pos];

    if (o.prev != kNil)
      orders_[o.prev].next = o.next;
    else
      lvl.head = o.next;
    if (o.next != kNil)
      orders_[o.next].prev = o.prev;
    else
      lvl.tail = o.prev;

    lvl.total -= o.qty;
    if (--lvl.count == 0) {
      lvl.head = lvl.tail = kNil;
      std::size_t& empties = empty_levels_[static_cast<int>(o.side)];
      if (pos + 1 == levels.size()) {
        // Top level emptied: drop it and any lazily-deleted levels now
        // exposed, so the back of the vector is always the live best price.
        levels.pop_back();
        while (!levels.empty() && levels.back().count == 0) {
          levels.pop_back();
          --empties;
        }
      } else if (++empties > 32 && empties * 2 > levels.size()) {
        std::erase_if(levels, [](const Level& l) { return l.count == 0; });
        empties = 0;
      }
    }

    free_.push_back(idx);
  }

  std::uint32_t alloc() {
    if (!free_.empty()) {
      const std::uint32_t idx = free_.back();
      free_.pop_back();
      return idx;
    }
    orders_.push_back(Order{});
    return static_cast<std::uint32_t>(orders_.size() - 1);
  }

  std::vector<Order> orders_;
  std::vector<std::uint32_t> free_;
  std::vector<Level> bids_;
  std::vector<Level> asks_;
  std::size_t empty_levels_[2] = {0, 0};  // lazily-deleted levels per side
  IdMap ids_;
};

}  // namespace lob
