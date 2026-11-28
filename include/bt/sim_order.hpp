#pragma once
// A simulated resting order placed into a *real* historical order book.
//
// ITCH is order-by-order (L3) data, so we know exactly which displayed
// orders were ahead of us in the FIFO queue when our order arrived. The fill
// rules follow price-time priority:
//   * our order joins the back of its price level after the order-entry
//     latency; every displayed order resting there at that moment is ahead;
//   * an execution of an order that was ahead of us shrinks our queue;
//     cancels/deletes/replaces of those orders do too;
//   * an execution of an order that was *behind* us at our price means the
//     aggressor would have hit us first: we fill instead (up to its size);
//   * an execution at a price worse than ours (e.g. the bid trades below our
//     bid) means the aggressor swept through our level: we fill completely;
//   * a contra-side order added at a price that crosses ours would have
//     executed against us: we fill up to its size;
//   * the order is post-only: if the market has moved through our price by
//     the time it arrives, it is rejected rather than taking liquidity.
// Simplification (standard for this kind of backtest): our small order does
// not change other participants' behaviour.

#include <cstdint>
#include <limits>
#include <unordered_map>

#include "lob/order_book.hpp"

namespace bt {

struct SimOrder {
  lob::Side side = lob::Side::Buy;
  lob::Price price = 0;
  lob::Qty qty = 0;  // remaining
  std::uint64_t activate_at = 0;
  std::uint64_t cancel_at = std::numeric_limits<std::uint64_t>::max();
  bool live = false;  // in the queue
  bool done = false;  // filled, cancelled or rejected
  char fill_kind = 0;  // how the last fill happened: 'Q' queue, 'S' sweep, 'X' crossing add

  lob::Qty ahead = 0;  // displayed shares still ahead of us
  lob::Qty queue_at_join = 0;
  std::uint64_t joined_at = 0;
  std::unordered_map<std::uint64_t, lob::Qty> ahead_orders;

  // `level` price is better than or equal to ours from our side's view.
  bool worse_than_ours(lob::Price p) const { return side == lob::Side::Buy ? p < price : p > price; }

  // Enter the queue. Returns false (and marks done) if it would cross.
  bool activate(const lob::OrderBook& book, std::uint64_t t) {
    const lob::Side contra = lob::opposite(side);
    if (const lob::Level* best = book.best_level(contra); best && lob::crosses(side, price, best->price)) {
      done = true;  // post-only reject
      return false;
    }
    live = true;
    joined_at = t;
    ahead = 0;
    ahead_orders.clear();
    if (const lob::Level* lvl = book.level_at(side, price)) {
      book.for_each_order(*lvl, [&](const lob::Order& o) {
        ahead_orders.emplace(o.id, o.qty);
        ahead += o.qty;
      });
    }
    queue_at_join = ahead;
    return true;
  }

  // Real execution of resting order `ref` (side s, price p). Returns our fill.
  lob::Qty on_exec(std::uint64_t ref, lob::Side s, lob::Price p, lob::Qty shares) {
    if (!live || s != side) return 0;
    if (p == price) {
      auto it = ahead_orders.find(ref);
      if (it != ahead_orders.end()) {
        const lob::Qty used = shares < it->second ? shares : it->second;
        it->second -= used;
        ahead -= used;
        if (it->second == 0) ahead_orders.erase(it);
        return 0;
      }
      fill_kind = 'Q';
      return take(shares);  // an order behind us traded: we were first in line
    }
    if (worse_than_ours(p)) {
      fill_kind = 'S';
      return take(qty);  // swept through our level
    }
    return 0;
  }

  // Ahead-of-us order reduced or removed (partial cancel, delete, replace).
  void on_reduce(std::uint64_t ref, lob::Qty shares) {
    if (!live) return;
    auto it = ahead_orders.find(ref);
    if (it == ahead_orders.end()) return;
    const lob::Qty used = shares < it->second ? shares : it->second;
    it->second -= used;
    ahead -= used;
    if (it->second == 0) ahead_orders.erase(it);
  }
  void on_remove(std::uint64_t ref) { on_reduce(ref, std::numeric_limits<lob::Qty>::max()); }

  // A new real order added on side s at p. Returns our fill if it crosses us.
  lob::Qty on_add(lob::Side s, lob::Price p, lob::Qty shares) {
    if (!live || s == side) return 0;
    if (!lob::crosses(s, p, price)) return 0;
    fill_kind = 'X';
    return take(shares);
  }

 private:
  lob::Qty take(lob::Qty shares) {
    const lob::Qty f = shares < qty ? shares : qty;
    qty -= f;
    if (qty == 0) {
      done = true;
      live = false;
    }
    return f;
  }
};

}  // namespace bt
