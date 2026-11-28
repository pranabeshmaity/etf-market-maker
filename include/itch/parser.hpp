#pragma once
// Zero-copy ITCH 5.0 stream parser.
//
// NASDAQ's historical sample files (and SoupBinTCP / MoldUDP payloads once
// de-framed) are a sequence of [2-byte big-endian length][message] records.
// The parser walks a byte buffer, dispatches each message to the handler by
// its type byte, and skips message types the handler does not care about.
//
// Dispatch is fully static: the handler only needs `on(const AddOrder&)`
// etc. for the messages it wants; unknown or unhandled types cost one switch
// and a length skip. A message shorter than its spec length is counted as
// malformed and skipped rather than read out of bounds.

#include <array>
#include <cstddef>
#include <cstdint>

#include "itch/messages.hpp"

namespace itch {

struct ParseStats {
  std::uint64_t messages = 0;
  std::uint64_t bytes = 0;
  std::uint64_t malformed = 0;
  std::array<std::uint64_t, 256> by_type{};
};

template <class Handler>
class Parser {
 public:
  explicit Parser(Handler& h) : h_(h) {}

  // Parses as many complete records as `buf` contains. Returns the number of
  // bytes consumed; an incomplete trailing record is left for the next call,
  // which makes this usable for chunked/streaming input too.
  std::size_t parse(const std::uint8_t* buf, std::size_t len) {
    std::size_t off = 0;
    while (off + 2 <= len) {
      const std::size_t mlen = be16(buf + off);
      if (off + 2 + mlen > len) break;  // incomplete record
      const std::uint8_t* m = buf + off + 2;
      if (mlen > 0) dispatch(m, mlen);
      off += 2 + mlen;
    }
    stats_.bytes += off;
    return off;
  }

  const ParseStats& stats() const { return stats_; }

 private:
  template <class M>
  void deliver(const std::uint8_t* m, std::size_t len, std::size_t need) {
    if (len < need) {
      ++stats_.malformed;
      return;
    }
    if constexpr (requires(Handler& h, const M& msg) { h.on(msg); }) h_.on(M::decode(m));
  }

  void dispatch(const std::uint8_t* m, std::size_t len) {
    ++stats_.messages;
    ++stats_.by_type[m[0]];
    switch (m[0]) {
      case 'A': deliver<AddOrder>(m, len, AddOrder::kSize); break;
      case 'F': deliver<AddOrder>(m, len, AddOrder::kSizeMpid); break;
      case 'E': deliver<OrderExecuted>(m, len, OrderExecuted::kSize); break;
      case 'C': deliver<OrderExecutedWithPrice>(m, len, OrderExecutedWithPrice::kSize); break;
      case 'X': deliver<OrderCancel>(m, len, OrderCancel::kSize); break;
      case 'D': deliver<OrderDelete>(m, len, OrderDelete::kSize); break;
      case 'U': deliver<OrderReplace>(m, len, OrderReplace::kSize); break;
      case 'P': deliver<Trade>(m, len, Trade::kSize); break;
      case 'Q': deliver<CrossTrade>(m, len, CrossTrade::kSize); break;
      case 'B': deliver<BrokenTrade>(m, len, BrokenTrade::kSize); break;
      case 'R': deliver<StockDirectory>(m, len, StockDirectory::kSize); break;
      case 'H': deliver<StockTradingAction>(m, len, StockTradingAction::kSize); break;
      case 'S': deliver<SystemEvent>(m, len, SystemEvent::kSize); break;
      default: break;  // Y, L, V, W, K, J, h, I, N, O ...: not needed for the book
    }
  }

  Handler& h_;
  ParseStats stats_;
};

}  // namespace itch
