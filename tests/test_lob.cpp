// Unit tests and randomized differential tests for the order book and
// matching engine.

#include <random>
#include <sstream>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "lob/id_map.hpp"
#include "lob/matching_engine.hpp"
#include "lob/order_book.hpp"
#include "lob/reference_engine.hpp"
#include "test.hpp"

using namespace lob;

namespace {

// Records every engine event as text so two engines can be compared exactly.
struct Recorder : NullListener {
  std::vector<std::string> events;
  std::vector<Fill> fills;
  void on_accept(OrderId id) { log("A", id); }
  void on_fill(const Fill& f) {
    fills.push_back(f);
    std::ostringstream os;
    os << "F " << f.taker_id << ' ' << f.maker_id << ' ' << f.price << ' ' << f.qty << ' ' << f.maker_remaining;
    events.push_back(os.str());
  }
  void on_rest(OrderId id, Side s, Price p, Qty q) {
    std::ostringstream os;
    os << "R " << id << ' ' << int(s) << ' ' << p << ' ' << q;
    events.push_back(os.str());
  }
  void on_cancel(OrderId id, Qty q, CancelReason r) {
    std::ostringstream os;
    os << "C " << id << ' ' << q << ' ' << int(r);
    events.push_back(os.str());
  }
  void on_reject(OrderId id, RejectReason r) {
    std::ostringstream os;
    os << "X " << id << ' ' << int(r);
    events.push_back(os.str());
  }
  void on_modify(OrderId id, Price p, Qty q) {
    std::ostringstream os;
    os << "M " << id << ' ' << p << ' ' << q;
    events.push_back(os.str());
  }
  void log(const char* k, OrderId id) { events.push_back(std::string(k) + " " + std::to_string(id)); }
};

}  // namespace

// ---------------------------------------------------------------- IdMap ----

TEST(idmap_insert_find_erase) {
  IdMap m(16);
  CHECK(m.insert(5, 50));
  CHECK(!m.insert(5, 51));
  CHECK(m.find(5) && *m.find(5) == 50);
  CHECK(m.find(6) == nullptr);
  CHECK(m.erase(5));
  CHECK(!m.erase(5));
  CHECK(m.find(5) == nullptr);
  CHECK_EQ(m.size(), 0u);
}

TEST(idmap_randomized_against_unordered_map) {
  IdMap m(16);
  std::unordered_map<std::uint64_t, std::uint32_t> ref;
  std::mt19937_64 rng(42);
  for (int i = 0; i < 200000; ++i) {
    const std::uint64_t k = rng() % 5000;  // dense keys -> long clusters, exercises backward shift
    const int op = static_cast<int>(rng() % 3);
    if (op == 0) {
      const bool a = m.insert(k, static_cast<std::uint32_t>(i));
      const bool b = ref.emplace(k, static_cast<std::uint32_t>(i)).second;
      CHECK_EQ(a, b);
    } else if (op == 1) {
      CHECK_EQ(m.erase(k), ref.erase(k) == 1);
    } else {
      const std::uint32_t* v = m.find(k);
      auto it = ref.find(k);
      CHECK_EQ(v != nullptr, it != ref.end());
      if (v && it != ref.end()) CHECK_EQ(*v, it->second);
    }
  }
  CHECK_EQ(m.size(), ref.size());
}

// ------------------------------------------------------------ OrderBook ----

TEST(book_levels_sorted_and_aggregated) {
  OrderBook b;
  CHECK(b.add(1, Side::Buy, 100, 10));
  CHECK(b.add(2, Side::Buy, 102, 5));
  CHECK(b.add(3, Side::Buy, 101, 7));
  CHECK(b.add(4, Side::Buy, 102, 3));
  CHECK(b.add(5, Side::Sell, 105, 4));
  CHECK(b.add(6, Side::Sell, 104, 6));
  CHECK(!b.add(6, Side::Sell, 110, 1));  // duplicate id
  CHECK(!b.add(7, Side::Sell, 110, 0));  // zero qty

  CHECK_EQ(*b.best_bid(), 102);
  CHECK_EQ(*b.best_ask(), 104);
  CHECK_EQ(b.volume_at(Side::Buy, 102), 8);
  CHECK_EQ(b.level_count(Side::Buy), 3u);
  CHECK_EQ(b.level_count(Side::Sell), 2u);

  std::vector<Price> prices;
  b.for_each_level(Side::Buy, [&](const Level& l) { prices.push_back(l.price); });
  CHECK(prices == (std::vector<Price>{102, 101, 100}));
}

TEST(book_fifo_within_level_and_cancel_middle) {
  OrderBook b;
  b.add(1, Side::Sell, 50, 1);
  b.add(2, Side::Sell, 50, 2);
  b.add(3, Side::Sell, 50, 3);
  CHECK(b.cancel(2));
  std::vector<OrderId> ids;
  b.for_each_order(*b.best_level(Side::Sell), [&](const Order& o) { ids.push_back(o.id); });
  CHECK(ids == (std::vector<OrderId>{1, 3}));
  CHECK_EQ(b.volume_at(Side::Sell, 50), 4);
  CHECK(b.cancel(1));
  CHECK(b.cancel(3));
  CHECK(!b.best_ask().has_value());
  CHECK(b.empty());
}

TEST(book_reduce_keeps_priority_and_removes_at_zero) {
  OrderBook b;
  b.add(1, Side::Buy, 10, 5);
  b.add(2, Side::Buy, 10, 5);
  CHECK(b.reduce(1, 3));
  CHECK_EQ(b.find(1)->qty, 2);
  CHECK_EQ(b.best_level(Side::Buy)->head, b.best_level(Side::Buy)->head);  // still first
  CHECK_EQ(b.order_at(b.best_level(Side::Buy)->head).id, 1u);
  CHECK(b.reduce(1, 10));  // over-reduce removes
  CHECK(!b.contains(1));
  CHECK_EQ(b.volume_at(Side::Buy, 10), 5);
}

TEST(book_lazy_level_deletion_and_revival) {
  OrderBook b;
  for (Price p = 100; p < 200; ++p) b.add(static_cast<OrderId>(p), Side::Buy, p, 1);  // best bid 199
  CHECK(b.cancel(150));  // deep level empties -> kept lazily
  CHECK_EQ(b.level_count(Side::Buy), 99u);
  CHECK_EQ(b.volume_at(Side::Buy, 150), 0);
  CHECK(b.add(1000, Side::Buy, 150, 7));  // revived in place
  CHECK_EQ(b.level_count(Side::Buy), 100u);
  CHECK_EQ(b.volume_at(Side::Buy, 150), 7);
  // Empty many deep levels (triggers compaction), then the top: the best
  // bid must skip over every lazily-deleted level.
  for (Price p = 100; p < 199; ++p) b.cancel(static_cast<OrderId>(p));
  CHECK_EQ(b.level_count(Side::Buy), 2u);  // 150 (order 1000) and 199
  CHECK(b.cancel(199));
  CHECK_EQ(*b.best_bid(), 150);
  CHECK_EQ(b.level_count(Side::Buy), 1u);
  std::size_t visited = 0;
  b.for_each_level(Side::Buy, [&](const Level&) { ++visited; });
  CHECK_EQ(visited, 1u);
}

// ------------------------------------------------------- MatchingEngine ----

TEST(engine_limit_cross_walks_levels_at_maker_prices) {
  Recorder r;
  MatchingEngine<Recorder> e(r);
  e.submit(1, Side::Sell, OrderType::Limit, TimeInForce::GTC, 101, 5);
  e.submit(2, Side::Sell, OrderType::Limit, TimeInForce::GTC, 102, 5);
  e.submit(3, Side::Sell, OrderType::Limit, TimeInForce::GTC, 103, 5);
  auto res = e.submit(4, Side::Buy, OrderType::Limit, TimeInForce::GTC, 102, 12);
  CHECK_EQ(res.filled, 10);
  CHECK_EQ(res.rested, 2);
  CHECK_EQ(r.fills.size(), 2u);
  CHECK_EQ(r.fills[0].price, 101);
  CHECK_EQ(r.fills[1].price, 102);
  CHECK_EQ(*e.book().best_bid(), 102);
  CHECK_EQ(*e.book().best_ask(), 103);
}

TEST(engine_price_time_priority) {
  Recorder r;
  MatchingEngine<Recorder> e(r);
  e.submit(1, Side::Buy, OrderType::Limit, TimeInForce::GTC, 100, 5);
  e.submit(2, Side::Buy, OrderType::Limit, TimeInForce::GTC, 100, 5);
  e.submit(3, Side::Sell, OrderType::Limit, TimeInForce::GTC, 100, 7);
  CHECK_EQ(r.fills.size(), 2u);
  CHECK_EQ(r.fills[0].maker_id, 1u);
  CHECK_EQ(r.fills[0].qty, 5);
  CHECK_EQ(r.fills[1].maker_id, 2u);
  CHECK_EQ(r.fills[1].qty, 2);
  CHECK_EQ(e.book().find(2)->qty, 3);
}

TEST(engine_market_ioc_fok) {
  Recorder r;
  MatchingEngine<Recorder> e(r);
  e.submit(1, Side::Sell, OrderType::Limit, TimeInForce::GTC, 100, 5);
  e.submit(2, Side::Sell, OrderType::Limit, TimeInForce::GTC, 105, 5);

  auto fok = e.submit(3, Side::Buy, OrderType::Limit, TimeInForce::FOK, 100, 6);  // only 5 at <=100
  CHECK(!fok.accepted);
  CHECK_EQ(e.book().volume_at(Side::Sell, 100), 5);

  auto ioc = e.submit(4, Side::Buy, OrderType::Limit, TimeInForce::IOC, 100, 8);
  CHECK_EQ(ioc.filled, 5);
  CHECK_EQ(ioc.rested, 0);
  CHECK(!e.book().contains(4));

  auto mkt = e.submit(5, Side::Buy, OrderType::Market, TimeInForce::IOC, 0, 3);
  CHECK_EQ(mkt.filled, 3);
  CHECK_EQ(r.fills.back().price, 105);
  CHECK_EQ(e.book().volume_at(Side::Sell, 105), 2);
}

TEST(engine_modify_priority_rules) {
  Recorder r;
  MatchingEngine<Recorder> e(r);
  e.submit(1, Side::Buy, OrderType::Limit, TimeInForce::GTC, 100, 10);
  e.submit(2, Side::Buy, OrderType::Limit, TimeInForce::GTC, 100, 10);
  e.modify(1, 100, 4);  // reduce: keeps first place
  CHECK_EQ(e.book().order_at(e.book().best_level(Side::Buy)->head).id, 1u);
  e.modify(1, 100, 6);  // increase: goes to back
  CHECK_EQ(e.book().order_at(e.book().best_level(Side::Buy)->head).id, 2u);
  e.submit(3, Side::Sell, OrderType::Limit, TimeInForce::GTC, 101, 5);
  auto res = e.modify(1, 101, 6);  // reprice through the ask -> trades
  CHECK_EQ(res.filled, 5);
  CHECK_EQ(res.rested, 1);
  CHECK_EQ(*e.book().best_bid(), 101);
}

TEST(engine_self_trade_prevention_cancels_resting) {
  Recorder r;
  MatchingEngine<Recorder> e(r);
  e.submit(1, Side::Sell, OrderType::Limit, TimeInForce::GTC, 100, 5, /*owner=*/7);
  e.submit(2, Side::Sell, OrderType::Limit, TimeInForce::GTC, 100, 5, /*owner=*/8);
  auto res = e.submit(3, Side::Buy, OrderType::Limit, TimeInForce::GTC, 100, 5, /*owner=*/7);
  CHECK_EQ(res.filled, 5);
  CHECK(!e.book().contains(1));          // own resting order cancelled
  CHECK_EQ(r.fills[0].maker_owner, 8u);  // traded against someone else
}

TEST(engine_rejects) {
  Recorder r;
  MatchingEngine<Recorder> e(r);
  CHECK(!e.submit(1, Side::Buy, OrderType::Limit, TimeInForce::GTC, 100, 0).accepted);
  e.submit(2, Side::Buy, OrderType::Limit, TimeInForce::GTC, 100, 1);
  CHECK(!e.submit(2, Side::Buy, OrderType::Limit, TimeInForce::GTC, 100, 1).accepted);
  CHECK(!e.cancel(99));
}

// ------------------------------------------------ differential (fuzz) ----

TEST(engine_matches_reference_on_random_flow) {
  for (std::uint64_t seed = 1; seed <= 20; ++seed) {
    Recorder ra, rb;
    MatchingEngine<Recorder> fast(ra, 64);  // tiny capacity forces pool/hash growth
    ReferenceEngine<Recorder> ref(rb);
    std::mt19937_64 rng(seed);
    std::vector<OrderId> ids;
    OrderId next = 1;
    for (int i = 0; i < 20000; ++i) {
      const int op = static_cast<int>(rng() % 100);
      if (op < 55 || ids.empty()) {
        const Side s = (rng() & 1) ? Side::Buy : Side::Sell;
        const Price p = 1000 + static_cast<Price>(rng() % 40) - 20;
        const Qty q = 1 + static_cast<Qty>(rng() % 50);
        const int kind = static_cast<int>(rng() % 10);
        const OrderType type = kind == 0 ? OrderType::Market : OrderType::Limit;
        const TimeInForce tif = kind <= 6 ? TimeInForce::GTC : (kind <= 8 ? TimeInForce::IOC : TimeInForce::FOK);
        const std::uint32_t owner = static_cast<std::uint32_t>(rng() % 4);  // 0 = no STP
        const OrderId id = next++;
        fast.submit(id, s, type, tif, p, q, owner);
        ref.submit(id, s, type, tif, p, q, owner);
        ids.push_back(id);
      } else if (op < 85) {
        const OrderId id = ids[rng() % ids.size()];
        fast.cancel(id);
        ref.cancel(id);
      } else {
        const OrderId id = ids[rng() % ids.size()];
        const Price p = 1000 + static_cast<Price>(rng() % 40) - 20;
        const Qty q = static_cast<Qty>(rng() % 60);
        fast.modify(id, p, q);
        ref.modify(id, p, q);
      }
    }
    CHECK_EQ(ra.events.size(), rb.events.size());
    bool same = ra.events == rb.events;
    CHECK(same);
    CHECK_EQ(fast.book().order_count(), ref.order_count());
    CHECK_EQ(fast.book().level_count(Side::Buy), ref.level_count(Side::Buy));
    CHECK_EQ(fast.book().level_count(Side::Sell), ref.level_count(Side::Sell));
    CHECK(fast.book().best_bid() == ref.best_bid());
    CHECK(fast.book().best_ask() == ref.best_ask());
    for (Price p = 970; p <= 1030; ++p) {
      CHECK_EQ(fast.book().volume_at(Side::Buy, p), ref.volume_at(Side::Buy, p));
      CHECK_EQ(fast.book().volume_at(Side::Sell, p), ref.volume_at(Side::Sell, p));
    }
    // Book invariant: never crossed after matching.
    if (fast.book().best_bid() && fast.book().best_ask()) CHECK(*fast.book().best_bid() < *fast.book().best_ask());
  }
}
