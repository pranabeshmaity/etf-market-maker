// ITCH 5.0 decoder, parser and book-builder tests.

#include <map>
#include <random>
#include <tuple>

#include "itch/book_builder.hpp"
#include "itch/parser.hpp"
#include "itch/synthetic.hpp"
#include "itch/writer.hpp"
#include "test.hpp"

using namespace itch;

namespace {

struct Capture {
  std::vector<AddOrder> adds;
  std::vector<OrderExecuted> execs;
  std::vector<OrderReplace> replaces;
  std::vector<StockDirectory> dirs;
  void on(const AddOrder& m) { adds.push_back(m); }
  void on(const OrderExecuted& m) { execs.push_back(m); }
  void on(const OrderReplace& m) { replaces.push_back(m); }
  void on(const StockDirectory& m) { dirs.push_back(m); }
};

}  // namespace

TEST(itch_roundtrip_field_offsets) {
  std::vector<std::uint8_t> buf;
  Writer w(buf);
  w.stock_directory(123, 7, "AAPL");
  w.add(0x0000123456789ABCULL, 7, 0x1122334455667788ULL, 'S', 300, "AAPL", 1895000);
  w.add(5, 7, 99, 'B', 100, "AAPL", 1894900, /*with_mpid=*/true);
  w.executed(6, 7, 99, 40, 0xDEADBEEFULL);
  w.replace(7, 7, 0x1122334455667788ULL, 500, 200, 1895100);

  Capture c;
  Parser<Capture> p(c);
  CHECK_EQ(p.parse(buf.data(), buf.size()), buf.size());
  CHECK_EQ(p.stats().messages, 5u);
  CHECK_EQ(p.stats().malformed, 0u);

  CHECK_EQ(c.dirs.size(), 1u);
  CHECK(c.dirs[0].stock.view() == "AAPL");
  CHECK_EQ(c.dirs[0].h.locate, 7);
  CHECK_EQ(c.dirs[0].round_lot_size, 100u);

  CHECK_EQ(c.adds.size(), 2u);
  CHECK_EQ(c.adds[0].h.timestamp, 0x0000123456789ABCULL);  // full 48-bit timestamp
  CHECK_EQ(c.adds[0].order_ref, 0x1122334455667788ULL);
  CHECK_EQ(c.adds[0].side, 'S');
  CHECK_EQ(c.adds[0].shares, 300u);
  CHECK_EQ(c.adds[0].price, 1895000u);
  CHECK(c.adds[1].stock.view() == "AAPL");  // 'F' decoded with the same layout
  CHECK_EQ(c.adds[1].side, 'B');

  CHECK_EQ(c.execs[0].shares, 40u);
  CHECK_EQ(c.execs[0].match_number, 0xDEADBEEFULL);
  CHECK_EQ(c.replaces[0].new_ref, 500u);
  CHECK_EQ(c.replaces[0].price, 1895100u);
}

TEST(itch_malformed_and_partial_records) {
  std::vector<std::uint8_t> buf;
  Writer w(buf);
  w.raw({'A', 0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 1, 2, 3});  // AddOrder truncated to 14 bytes
  w.add(1, 1, 1, 'B', 100, "X", 10000);
  const std::size_t full = buf.size();
  buf.push_back(0);  // dangling half of a length prefix

  Capture c;
  Parser<Capture> p(c);
  CHECK_EQ(p.parse(buf.data(), buf.size()), full);  // stops before the incomplete record
  CHECK_EQ(p.stats().malformed, 1u);
  CHECK_EQ(c.adds.size(), 1u);
}

TEST(itch_book_builder_matches_ground_truth) {
  SyntheticFeed feed(25, 7);
  feed.begin_day();
  for (int i = 0; i < 300000; ++i) feed.step();
  feed.end_day();
  auto& buf = feed.buffer();

  BookBuilder<> bb;
  Parser<BookBuilder<>> p(bb);
  // Feed the stream in random-sized chunks, carrying incomplete records over
  // to the next read exactly as a network/file reader would.
  std::mt19937_64 rng(3);
  std::vector<std::uint8_t> carry;
  std::size_t off = 0;
  while (off < buf.size()) {
    const std::size_t chunk = std::min<std::size_t>(buf.size() - off, 1 + rng() % 5000);
    carry.insert(carry.end(), buf.begin() + static_cast<std::ptrdiff_t>(off),
                 buf.begin() + static_cast<std::ptrdiff_t>(off + chunk));
    off += chunk;
    const std::size_t used = p.parse(carry.data(), carry.size());
    carry.erase(carry.begin(), carry.begin() + static_cast<std::ptrdiff_t>(used));
  }
  CHECK(carry.empty());
  CHECK_EQ(p.stats().bytes, buf.size());
  CHECK_EQ(bb.stats().unknown_refs, 0u);
  CHECK_EQ(bb.live_orders(), feed.truth().size());

  // Aggregate truth by (locate, side, price) and compare every level.
  std::map<std::tuple<std::uint16_t, char, std::uint32_t>, lob::Qty> levels;
  for (const auto& [ref, o] : feed.truth()) {
    levels[{o.locate, o.side, o.price}] += o.shares;
    const lob::Order* bo = bb.stock(o.locate).book->find(ref);
    CHECK(bo != nullptr);
    if (bo) CHECK_EQ(bo->qty, static_cast<lob::Qty>(o.shares));
  }
  for (const auto& [key, qty] : levels) {
    const auto [loc, side, px] = key;
    CHECK_EQ(bb.stock(loc).book->volume_at(side == 'B' ? lob::Side::Buy : lob::Side::Sell, px), qty);
  }
  CHECK(bb.find_symbol("SA") != nullptr);
}

TEST(itch_bbo_callback_fires_only_on_change) {
  std::vector<lob::TopOfBook> seen;
  auto cb = [&](std::uint64_t, const StockState&, const lob::TopOfBook& t) { seen.push_back(t); };
  BookBuilder<decltype(cb)> bb(cb);
  bb.watch("MSFT");

  std::vector<std::uint8_t> buf;
  Writer w(buf);
  w.stock_directory(0, 3, "MSFT");
  w.stock_directory(0, 4, "IBM");
  w.add(1, 3, 1, 'B', 100, "MSFT", 4000000);  // BBO change
  w.add(2, 3, 2, 'B', 100, "MSFT", 3990000);  // deeper: no change
  w.add(3, 4, 3, 'B', 100, "IBM", 1500000);   // not watched
  w.add(4, 3, 4, 'S', 200, "MSFT", 4001000);  // change
  w.executed(5, 3, 1, 100, 1);                // best bid gone -> 399.00
  Parser<decltype(bb)> p(bb);
  p.parse(buf.data(), buf.size());

  CHECK_EQ(seen.size(), 3u);
  CHECK_EQ(*seen.back().bid, 3990000);
  CHECK_EQ(*seen.back().ask, 4001000);
  CHECK_EQ(bb.stock(3).volume, 100u);
  CHECK_EQ(bb.stock(3).last_price, 4000000u);
}
