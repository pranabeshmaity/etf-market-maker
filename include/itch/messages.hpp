#pragma once
// NASDAQ TotalView-ITCH 5.0 message definitions and big-endian decoders.
//
// Every message starts with the same 11-byte header:
//   [0]     message type (ASCII)
//   [1..2]  stock locate (per-day instrument index)
//   [3..4]  tracking number
//   [5..10] timestamp: nanoseconds since midnight (48-bit)
// Prices are 4-byte unsigned integers with 4 implied decimals ($1.2345 ->
// 12345). Field offsets below follow the official ITCH 5.0 specification.
//
// Messages are decoded field-by-field from raw bytes (no reinterpret_cast of
// packed structs) so the code is portable and free of alignment/UB issues.

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace itch {

inline std::uint16_t be16(const std::uint8_t* p) { return static_cast<std::uint16_t>((p[0] << 8) | p[1]); }
inline std::uint32_t be32(const std::uint8_t* p) {
  return (std::uint32_t{p[0]} << 24) | (std::uint32_t{p[1]} << 16) | (std::uint32_t{p[2]} << 8) | std::uint32_t{p[3]};
}
inline std::uint64_t be48(const std::uint8_t* p) {
  return (std::uint64_t{be16(p)} << 32) | std::uint64_t{be32(p + 2)};
}
inline std::uint64_t be64(const std::uint8_t* p) {
  return (std::uint64_t{be32(p)} << 32) | std::uint64_t{be32(p + 4)};
}

// 8-byte, space-padded ASCII symbol.
struct Symbol {
  char c[8];
  std::string_view view() const {
    std::size_t n = 8;
    while (n > 0 && c[n - 1] == ' ') --n;
    return {c, n};
  }
};
inline Symbol read_symbol(const std::uint8_t* p) {
  Symbol s;
  for (int i = 0; i < 8; ++i) s.c[i] = static_cast<char>(p[i]);
  return s;
}

struct Header {
  char type;
  std::uint16_t locate;
  std::uint16_t tracking;
  std::uint64_t timestamp;  // ns since midnight
};
inline Header read_header(const std::uint8_t* p) {
  return Header{static_cast<char>(p[0]), be16(p + 1), be16(p + 3), be48(p + 5)};
}

struct SystemEvent {
  static constexpr char kType = 'S';
  static constexpr std::size_t kSize = 12;
  Header h;
  char event_code;  // 'O' start of messages, 'S' start of system hours, 'Q' market open, 'M' close, 'E', 'C'
  static SystemEvent decode(const std::uint8_t* p) { return {read_header(p), static_cast<char>(p[11])}; }
};

struct StockDirectory {
  static constexpr char kType = 'R';
  static constexpr std::size_t kSize = 39;
  Header h;
  Symbol stock;
  char market_category;
  char financial_status;
  std::uint32_t round_lot_size;
  char etp_flag;
  static StockDirectory decode(const std::uint8_t* p) {
    return {read_header(p), read_symbol(p + 11), static_cast<char>(p[19]), static_cast<char>(p[20]), be32(p + 21),
            static_cast<char>(p[33])};
  }
};

struct StockTradingAction {
  static constexpr char kType = 'H';
  static constexpr std::size_t kSize = 25;
  Header h;
  Symbol stock;
  char trading_state;  // 'H' halted, 'P' paused, 'Q' quotation only, 'T' trading
  static StockTradingAction decode(const std::uint8_t* p) {
    return {read_header(p), read_symbol(p + 11), static_cast<char>(p[19])};
  }
};

struct AddOrder {  // 'A' (no attribution) and 'F' (with MPID)
  static constexpr char kType = 'A';
  static constexpr char kTypeMpid = 'F';
  static constexpr std::size_t kSize = 36;
  static constexpr std::size_t kSizeMpid = 40;
  Header h;
  std::uint64_t order_ref;
  char side;  // 'B' or 'S'
  std::uint32_t shares;
  Symbol stock;
  std::uint32_t price;
  static AddOrder decode(const std::uint8_t* p) {
    return {read_header(p), be64(p + 11), static_cast<char>(p[19]), be32(p + 20), read_symbol(p + 24), be32(p + 32)};
  }
};

struct OrderExecuted {
  static constexpr char kType = 'E';
  static constexpr std::size_t kSize = 31;
  Header h;
  std::uint64_t order_ref;
  std::uint32_t shares;
  std::uint64_t match_number;
  static OrderExecuted decode(const std::uint8_t* p) {
    return {read_header(p), be64(p + 11), be32(p + 19), be64(p + 23)};
  }
};

struct OrderExecutedWithPrice {
  static constexpr char kType = 'C';
  static constexpr std::size_t kSize = 36;
  Header h;
  std::uint64_t order_ref;
  std::uint32_t shares;
  std::uint64_t match_number;
  char printable;  // 'Y' counts toward volume / last sale
  std::uint32_t price;
  static OrderExecutedWithPrice decode(const std::uint8_t* p) {
    return {read_header(p), be64(p + 11), be32(p + 19), be64(p + 23), static_cast<char>(p[31]), be32(p + 32)};
  }
};

struct OrderCancel {
  static constexpr char kType = 'X';
  static constexpr std::size_t kSize = 23;
  Header h;
  std::uint64_t order_ref;
  std::uint32_t shares;
  static OrderCancel decode(const std::uint8_t* p) { return {read_header(p), be64(p + 11), be32(p + 19)}; }
};

struct OrderDelete {
  static constexpr char kType = 'D';
  static constexpr std::size_t kSize = 19;
  Header h;
  std::uint64_t order_ref;
  static OrderDelete decode(const std::uint8_t* p) { return {read_header(p), be64(p + 11)}; }
};

struct OrderReplace {
  static constexpr char kType = 'U';
  static constexpr std::size_t kSize = 35;
  Header h;
  std::uint64_t orig_ref;
  std::uint64_t new_ref;
  std::uint32_t shares;
  std::uint32_t price;
  static OrderReplace decode(const std::uint8_t* p) {
    return {read_header(p), be64(p + 11), be64(p + 19), be32(p + 27), be32(p + 31)};
  }
};

struct Trade {  // execution against a non-displayed order; does not change the visible book
  static constexpr char kType = 'P';
  static constexpr std::size_t kSize = 44;
  Header h;
  std::uint64_t order_ref;
  char side;
  std::uint32_t shares;
  Symbol stock;
  std::uint32_t price;
  std::uint64_t match_number;
  static Trade decode(const std::uint8_t* p) {
    return {read_header(p), be64(p + 11), static_cast<char>(p[19]), be32(p + 20), read_symbol(p + 24), be32(p + 32),
            be64(p + 36)};
  }
};

struct CrossTrade {  // opening / closing / IPO cross
  static constexpr char kType = 'Q';
  static constexpr std::size_t kSize = 40;
  Header h;
  std::uint64_t shares;
  Symbol stock;
  std::uint32_t cross_price;
  std::uint64_t match_number;
  char cross_type;
  static CrossTrade decode(const std::uint8_t* p) {
    return {read_header(p), be64(p + 11), read_symbol(p + 19), be32(p + 27), be64(p + 31), static_cast<char>(p[39])};
  }
};

struct BrokenTrade {
  static constexpr char kType = 'B';
  static constexpr std::size_t kSize = 19;
  Header h;
  std::uint64_t match_number;
  static BrokenTrade decode(const std::uint8_t* p) { return {read_header(p), be64(p + 11)}; }
};

}  // namespace itch
