#pragma once
// Rebuilds the full-depth NASDAQ order book for every instrument from an
// ITCH 5.0 stream, using the same lob::OrderBook as the matching engine.
//
// The exchange has already matched the orders, so the builder never matches:
// it applies adds, executions, cancels, deletes and replaces to per-stock
// books (indexed by stock locate, O(1) routing) and optionally reports
// top-of-book changes for a watch-list of symbols.

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

#include "itch/messages.hpp"
#include "lob/order_book.hpp"

namespace itch {

struct StockState {
  std::string symbol;
  std::unique_ptr<lob::OrderBook> book;
  bool watched = false;
  std::uint64_t messages = 0;
  std::uint64_t volume = 0;       // printable executed shares
  std::uint32_t last_price = 0;   // last printable execution price (1e-4 $)
  lob::TopOfBook last_top;        // for change detection
};

struct BuilderStats {
  std::uint64_t unknown_refs = 0;  // execute/cancel/delete/replace for an order we never saw
  std::uint64_t executions = 0;
};

// Called on every top-of-book change of a watched stock:
//   cb(timestamp_ns, const StockState&, const lob::TopOfBook&)
struct NoBboCallback {
  void operator()(std::uint64_t, const StockState&, const lob::TopOfBook&) const {}
};

template <class BboCallback = NoBboCallback>
class BookBuilder {
 public:
  explicit BookBuilder(BboCallback cb = {}) : stocks_(65536), cb_(std::forward<BboCallback>(cb)) {}

  // Symbols to report BBO changes for. Call before parsing (directory
  // messages arrive at the start of the day).
  void watch(std::string_view symbol) { watch_.insert(std::string(symbol)); }

  // ---- message handlers (called by itch::Parser) ---------------------------

  void on(const StockDirectory& m) {
    StockState& s = stocks_[m.h.locate];
    s.symbol = std::string(m.stock.view());
    s.watched = watch_.count(s.symbol) != 0;
  }

  void on(const AddOrder& m) {
    StockState& s = touch(m.h.locate);
    book(s).add(m.order_ref, m.side == 'B' ? lob::Side::Buy : lob::Side::Sell, m.price, m.shares);
    changed(s, m.h.timestamp);
  }

  void on(const OrderExecuted& m) {
    StockState& s = touch(m.h.locate);
    const lob::Order* o = book(s).find(m.order_ref);
    if (o == nullptr) {
      ++stats_.unknown_refs;
      return;
    }
    s.last_price = static_cast<std::uint32_t>(o->price);  // executes at the resting price
    s.volume += m.shares;
    ++stats_.executions;
    book(s).reduce(m.order_ref, m.shares);
    changed(s, m.h.timestamp);
  }

  void on(const OrderExecutedWithPrice& m) {
    StockState& s = touch(m.h.locate);
    if (!book(s).reduce(m.order_ref, m.shares)) {
      ++stats_.unknown_refs;
      return;
    }
    ++stats_.executions;
    if (m.printable == 'Y') {
      s.last_price = m.price;
      s.volume += m.shares;
    }
    changed(s, m.h.timestamp);
  }

  void on(const OrderCancel& m) {
    StockState& s = touch(m.h.locate);
    if (!book(s).reduce(m.order_ref, m.shares)) {
      ++stats_.unknown_refs;
      return;
    }
    changed(s, m.h.timestamp);
  }

  void on(const OrderDelete& m) {
    StockState& s = touch(m.h.locate);
    if (!book(s).cancel(m.order_ref)) {
      ++stats_.unknown_refs;
      return;
    }
    changed(s, m.h.timestamp);
  }

  // Replace = delete the original and add a new order (new ref, same side),
  // which loses time priority exactly as on the exchange.
  void on(const OrderReplace& m) {
    StockState& s = touch(m.h.locate);
    const lob::Order* o = book(s).find(m.orig_ref);
    if (o == nullptr) {
      ++stats_.unknown_refs;
      return;
    }
    const lob::Side side = o->side;
    book(s).cancel(m.orig_ref);
    book(s).add(m.new_ref, side, m.price, m.shares);
    changed(s, m.h.timestamp);
  }

  void on(const Trade& m) {  // hidden liquidity: affects volume, not the book
    StockState& s = touch(m.h.locate);
    s.last_price = m.price;
    s.volume += m.shares;
  }

  void on(const CrossTrade& m) {
    StockState& s = touch(m.h.locate);
    if (m.shares > 0) {
      s.last_price = m.cross_price;
      s.volume += m.shares;
    }
  }

  // ---- results --------------------------------------------------------------

  const StockState& stock(std::uint16_t locate) const { return stocks_[locate]; }
  const StockState* find_symbol(std::string_view sym) const {
    for (const StockState& s : stocks_)
      if (s.symbol == sym) return &s;
    return nullptr;
  }
  const std::vector<StockState>& stocks() const { return stocks_; }
  const BuilderStats& stats() const { return stats_; }

  std::size_t live_orders() const {
    std::size_t n = 0;
    for (const StockState& s : stocks_)
      if (s.book) n += s.book->order_count();
    return n;
  }

 private:
  StockState& touch(std::uint16_t locate) {
    StockState& s = stocks_[locate];
    ++s.messages;
    return s;
  }
  static lob::OrderBook& book(StockState& s) {
    if (!s.book) s.book = std::make_unique<lob::OrderBook>(256);
    return *s.book;
  }
  void changed(StockState& s, std::uint64_t ts) {
    if (!s.watched) return;
    const lob::TopOfBook t = s.book->top();
    if (t.bid != s.last_top.bid || t.bid_qty != s.last_top.bid_qty || t.ask != s.last_top.ask ||
        t.ask_qty != s.last_top.ask_qty) {
      s.last_top = t;
      cb_(ts, s, t);
    }
  }

  std::vector<StockState> stocks_;
  std::unordered_set<std::string> watch_;
  BboCallback cb_;
  BuilderStats stats_;
};

}  // namespace itch
