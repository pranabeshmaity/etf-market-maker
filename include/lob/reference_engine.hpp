#pragma once
// Deliberately simple "textbook" matching engine built from std::map,
// std::list and std::unordered_map. It has exactly the same semantics and
// event order as MatchingEngine and exists for two reasons:
//   1. Differential testing: random order flow is fed to both engines and
//      every event and the final book must be identical.
//   2. Benchmark baseline: shows what the cache-friendly design buys you.

#include <algorithm>
#include <functional>
#include <iterator>
#include <list>
#include <map>
#include <unordered_map>

#include "lob/matching_engine.hpp"

namespace lob {

template <class Listener = NullListener>
class ReferenceEngine {
 public:
  explicit ReferenceEngine(Listener& listener) : listener_(listener) {}

  SubmitResult submit(OrderId id, Side side, OrderType type, TimeInForce tif, Price price, Qty qty,
                      std::uint32_t owner = 0) {
    if (qty <= 0) {
      listener_.on_reject(id, RejectReason::InvalidQty);
      return {};
    }
    if (index_.count(id)) {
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
    auto it = index_.find(id);
    if (it == index_.end()) {
      listener_.on_reject(id, RejectReason::UnknownOrder);
      return false;
    }
    const Qty remaining = it->second.it->qty;
    erase(it);
    listener_.on_cancel(id, remaining, CancelReason::User);
    return true;
  }

  SubmitResult modify(OrderId id, Price new_price, Qty new_qty) {
    auto it = index_.find(id);
    if (it == index_.end()) {
      listener_.on_reject(id, RejectReason::UnknownOrder);
      return {};
    }
    if (new_qty <= 0) {
      cancel(id);
      return {true, 0, 0};
    }
    listener_.on_modify(id, new_price, new_qty);
    RefOrder& o = *it->second.it;
    if (new_price == o.price && new_qty <= o.qty) {
      o.qty = new_qty;
      return {true, 0, new_qty};
    }
    const Side side = it->second.side;
    const std::uint32_t owner = o.owner;
    erase(it);
    return match_and_rest(id, side, OrderType::Limit, TimeInForce::GTC, new_price, new_qty, owner);
  }

  std::optional<Price> best_bid() const {
    return bids_.empty() ? std::nullopt : std::optional<Price>(bids_.begin()->first);
  }
  std::optional<Price> best_ask() const {
    return asks_.empty() ? std::nullopt : std::optional<Price>(asks_.begin()->first);
  }
  Qty volume_at(Side side, Price price) const {
    Qty t = 0;
    auto sum = [&](const auto& book) {
      auto it = book.find(price);
      if (it != book.end())
        for (const RefOrder& o : it->second) t += o.qty;
    };
    side == Side::Buy ? sum(bids_) : sum(asks_);
    return t;
  }
  std::size_t order_count() const { return index_.size(); }
  std::size_t level_count(Side side) const { return side == Side::Buy ? bids_.size() : asks_.size(); }

 private:
  struct RefOrder {
    OrderId id;
    Price price;
    Qty qty;
    std::uint32_t owner;
  };
  using Queue = std::list<RefOrder>;
  struct Loc {
    Side side;
    Price price;
    typename Queue::iterator it;
  };

  template <class Book>
  SubmitResult match_side(Book& book, OrderId id, Side side, OrderType type, TimeInForce tif, Price price, Qty qty,
                          std::uint32_t owner) {
    SubmitResult r;
    r.accepted = true;
    Qty remaining = qty;
    while (remaining > 0 && !book.empty()) {
      auto lvl = book.begin();
      if (type == OrderType::Limit && !crosses(side, price, lvl->first)) break;
      RefOrder& maker = lvl->second.front();
      if (owner != 0 && maker.owner == owner) {
        const OrderId mid = maker.id;
        const Qty mq = maker.qty;
        index_.erase(mid);
        lvl->second.pop_front();
        if (lvl->second.empty()) book.erase(lvl);
        listener_.on_cancel(mid, mq, CancelReason::SelfTrade);
        continue;
      }
      const Qty q = std::min(remaining, maker.qty);
      maker.qty -= q;
      const Fill f{id, maker.id, owner, maker.owner, side, maker.price, q, maker.qty, ++seq_};
      if (maker.qty == 0) {
        index_.erase(maker.id);
        lvl->second.pop_front();
        if (lvl->second.empty()) book.erase(lvl);
      }
      remaining -= q;
      r.filled += q;
      listener_.on_fill(f);
    }
    if (remaining > 0) {
      if (type == OrderType::Limit && tif == TimeInForce::GTC) {
        rest(id, side, price, remaining, owner);
        r.rested = remaining;
        listener_.on_rest(id, side, price, remaining);
      } else {
        listener_.on_cancel(id, remaining, CancelReason::Unfilled);
      }
    }
    return r;
  }

  SubmitResult match_and_rest(OrderId id, Side side, OrderType type, TimeInForce tif, Price price, Qty qty,
                              std::uint32_t owner) {
    return side == Side::Buy ? match_side(asks_, id, side, type, tif, price, qty, owner)
                             : match_side(bids_, id, side, type, tif, price, qty, owner);
  }

  void rest(OrderId id, Side side, Price price, Qty qty, std::uint32_t owner) {
    Queue& q = side == Side::Buy ? bids_[price] : asks_[price];
    q.push_back(RefOrder{id, price, qty, owner});
    index_[id] = Loc{side, price, std::prev(q.end())};
  }

  void erase(typename std::unordered_map<OrderId, Loc>::iterator it) {
    const Loc loc = it->second;
    auto drop = [&](auto& book) {
      auto lvl = book.find(loc.price);
      lvl->second.erase(loc.it);
      if (lvl->second.empty()) book.erase(lvl);
    };
    loc.side == Side::Buy ? drop(bids_) : drop(asks_);
    index_.erase(it);
  }

  Qty available(Side side, OrderType type, Price price) const {
    Qty total = 0;
    auto sum = [&](const auto& book) {
      for (const auto& [p, q] : book)
        if (type == OrderType::Market || crosses(side, price, p))
          for (const RefOrder& o : q) total += o.qty;
    };
    side == Side::Buy ? sum(asks_) : sum(bids_);
    return total;
  }

  std::map<Price, Queue, std::greater<Price>> bids_;
  std::map<Price, Queue, std::less<Price>> asks_;
  std::unordered_map<OrderId, Loc> index_;
  Listener& listener_;
  std::uint64_t seq_ = 0;
};

}  // namespace lob
