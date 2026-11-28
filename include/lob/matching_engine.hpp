#pragma once
// Price-time priority matching engine on top of OrderBook.
//
// Supported: limit and market orders, GTC / IOC / FOK, cancel, modify
// (reduce-in-place keeps priority; price change or size increase loses it),
// and cancel-resting self-trade prevention by participant id.
//
// Events are delivered to a Listener chosen at compile time (static
// dispatch, no virtual calls on the hot path). Derive from NullListener and
// override only what you need.

#include <cstdint>

#include "lob/order_book.hpp"

namespace lob {

enum class OrderType : std::uint8_t { Limit, Market };
enum class TimeInForce : std::uint8_t { GTC, IOC, FOK };
enum class RejectReason : std::uint8_t { DuplicateId, InvalidQty, UnknownOrder, FokNotFillable };
enum class CancelReason : std::uint8_t { User, Unfilled, SelfTrade };

struct Fill {
  OrderId taker_id;
  OrderId maker_id;
  std::uint32_t taker_owner;
  std::uint32_t maker_owner;
  Side taker_side;
  Price price;          // always the resting (maker) price
  Qty qty;
  Qty maker_remaining;  // maker qty left after this fill
  std::uint64_t seq;    // engine-wide trade sequence number
};

struct NullListener {
  void on_accept(OrderId) {}
  void on_fill(const Fill&) {}
  void on_rest(OrderId, Side, Price, Qty) {}
  void on_cancel(OrderId, Qty /*remaining*/, CancelReason) {}
  void on_reject(OrderId, RejectReason) {}
  void on_modify(OrderId, Price, Qty) {}
};

struct SubmitResult {
  bool accepted = false;
  Qty filled = 0;
  Qty rested = 0;
};

template <class Listener = NullListener>
class MatchingEngine {
 public:
  explicit MatchingEngine(Listener& listener, std::size_t expected_orders = 4096)
      : book_(expected_orders), listener_(listener) {}

  SubmitResult submit(OrderId id, Side side, OrderType type, TimeInForce tif, Price price, Qty qty,
                      std::uint32_t owner = 0) {
    if (qty <= 0) {
      listener_.on_reject(id, RejectReason::InvalidQty);
      return {};
    }
    if (book_.contains(id)) {
      listener_.on_reject(id, RejectReason::DuplicateId);
      return {};
    }
    if (tif == TimeInForce::FOK && available(side, type, price) < qty) {
      listener_.on_reject(id, RejectReason::FokNotFillable);
      return {};
    }
    listener_.on_accept(id);
    return match_and_rest(id, side, type, tif, price, qty, owner);
  }

  bool cancel(OrderId id) {
    const Qty remaining = book_.remove(id);
    if (remaining == 0) {
      listener_.on_reject(id, RejectReason::UnknownOrder);
      return false;
    }
    listener_.on_cancel(id, remaining, CancelReason::User);
    return true;
  }

  // Changes price and/or quantity of a live order. A pure size reduction at
  // the same price keeps queue position; anything else is cancel/replace and
  // the order may trade immediately at its new price.
  SubmitResult modify(OrderId id, Price new_price, Qty new_qty) {
    const Order* o = book_.find(id);
    if (o == nullptr) {
      listener_.on_reject(id, RejectReason::UnknownOrder);
      return {};
    }
    if (new_qty <= 0) {
      cancel(id);
      return {true, 0, 0};
    }
    listener_.on_modify(id, new_price, new_qty);
    if (new_price == o->price && new_qty <= o->qty) {
      book_.reduce(id, o->qty - new_qty);
      return {true, 0, new_qty};
    }
    const Side side = o->side;
    const std::uint32_t owner = o->owner;
    book_.cancel(id);
    return match_and_rest(id, side, OrderType::Limit, TimeInForce::GTC, new_price, new_qty, owner);
  }

  const OrderBook& book() const { return book_; }
  std::uint64_t trade_count() const { return seq_; }

 private:
  SubmitResult match_and_rest(OrderId id, Side side, OrderType type, TimeInForce tif, Price price, Qty qty,
                              std::uint32_t owner) {
    SubmitResult r;
    r.accepted = true;
    Qty remaining = qty;
    const Side contra = opposite(side);

    while (remaining > 0) {
      const Level* lvl = book_.best_level(contra);
      if (lvl == nullptr) break;
      if (type == OrderType::Limit && !crosses(side, price, lvl->price)) break;

      const std::uint32_t idx = lvl->head;
      const Order& maker = book_.order_at(idx);

      if (owner != 0 && maker.owner == owner) {  // self-trade prevention: cancel resting
        const OrderId mid = maker.id;
        const Qty mq = maker.qty;
        book_.remove_index(idx);
        listener_.on_cancel(mid, mq, CancelReason::SelfTrade);
        continue;
      }

      const Qty q = remaining < maker.qty ? remaining : maker.qty;
      const Fill f{id, maker.id, owner, maker.owner, side, maker.price, q, maker.qty - q, ++seq_};
      book_.reduce_index(idx, q);  // may invalidate `lvl` and `maker`
      remaining -= q;
      r.filled += q;
      listener_.on_fill(f);
    }

    if (remaining > 0) {
      if (type == OrderType::Limit && tif == TimeInForce::GTC) {
        book_.add(id, side, price, remaining, owner);
        r.rested = remaining;
        listener_.on_rest(id, side, price, remaining);
      } else {
        listener_.on_cancel(id, remaining, CancelReason::Unfilled);
      }
    }
    return r;
  }

  // Liquidity available to an incoming order (used for FOK).
  Qty available(Side side, OrderType type, Price price) const {
    Qty total = 0;
    book_.for_each_level(opposite(side), [&](const Level& l) {
      if (type == OrderType::Market || crosses(side, price, l.price)) total += l.total;
    });
    return total;
  }

  OrderBook book_;
  Listener& listener_;
  std::uint64_t seq_ = 0;
};

}  // namespace lob
