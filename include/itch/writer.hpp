#pragma once
// ITCH 5.0 encoder: writes length-prefixed messages in exactly the layout of
// NASDAQ's sample files. Used to generate synthetic captures for tests and
// benchmarks (real captures are several GB and can't live in the repo).

#include <cstdint>
#include <string_view>
#include <vector>

namespace itch {

class Writer {
 public:
  explicit Writer(std::vector<std::uint8_t>& out) : out_(out) {}

  void system_event(std::uint64_t ts, char code) {
    begin(12, 'S', 0, ts);
    u8(static_cast<std::uint8_t>(code));
  }

  void stock_directory(std::uint64_t ts, std::uint16_t locate, std::string_view sym, bool etp = false) {
    begin(39, 'R', locate, ts);
    symbol(sym);
    u8('Q');            // market category: NASDAQ Global Select
    u8('N');            // financial status: normal
    u32(100);           // round lot size
    u8('N');            // round lots only
    u8('C');            // issue classification: common stock
    u8('Z'); u8(' ');   // issue sub-type
    u8('P');            // authenticity: production
    u8('N');            // short sale threshold
    u8('N');            // IPO flag
    u8('1');            // LULD tier
    u8(etp ? 'Y' : 'N');
    u32(0);             // ETP leverage factor
    u8('N');            // inverse indicator
  }

  void add(std::uint64_t ts, std::uint16_t locate, std::uint64_t ref, char side, std::uint32_t shares,
           std::string_view sym, std::uint32_t price, bool with_mpid = false) {
    begin(with_mpid ? 40 : 36, with_mpid ? 'F' : 'A', locate, ts);
    u64(ref);
    u8(static_cast<std::uint8_t>(side));
    u32(shares);
    symbol(sym);
    u32(price);
    if (with_mpid) symbol("GSCO", 4);
  }

  void executed(std::uint64_t ts, std::uint16_t locate, std::uint64_t ref, std::uint32_t shares, std::uint64_t match) {
    begin(31, 'E', locate, ts);
    u64(ref);
    u32(shares);
    u64(match);
  }

  void executed_with_price(std::uint64_t ts, std::uint16_t locate, std::uint64_t ref, std::uint32_t shares,
                           std::uint64_t match, std::uint32_t price) {
    begin(36, 'C', locate, ts);
    u64(ref);
    u32(shares);
    u64(match);
    u8('Y');
    u32(price);
  }

  void cancel(std::uint64_t ts, std::uint16_t locate, std::uint64_t ref, std::uint32_t shares) {
    begin(23, 'X', locate, ts);
    u64(ref);
    u32(shares);
  }

  void del(std::uint64_t ts, std::uint16_t locate, std::uint64_t ref) {
    begin(19, 'D', locate, ts);
    u64(ref);
  }

  void replace(std::uint64_t ts, std::uint16_t locate, std::uint64_t orig, std::uint64_t neu, std::uint32_t shares,
               std::uint32_t price) {
    begin(35, 'U', locate, ts);
    u64(orig);
    u64(neu);
    u32(shares);
    u32(price);
  }

  void trade(std::uint64_t ts, std::uint16_t locate, char side, std::uint32_t shares, std::string_view sym,
             std::uint32_t price, std::uint64_t match) {
    begin(44, 'P', locate, ts);
    u64(0);
    u8(static_cast<std::uint8_t>(side));
    u32(shares);
    symbol(sym);
    u32(price);
    u64(match);
  }

  // Raw record (for malformed-input tests).
  void raw(const std::vector<std::uint8_t>& body) {
    u16(static_cast<std::uint16_t>(body.size()));
    out_.insert(out_.end(), body.begin(), body.end());
  }

 private:
  void begin(std::uint16_t len, char type, std::uint16_t locate, std::uint64_t ts) {
    u16(len);
    u8(static_cast<std::uint8_t>(type));
    u16(locate);
    u16(0);  // tracking number
    for (int s = 40; s >= 0; s -= 8) u8(static_cast<std::uint8_t>(ts >> s));  // 48-bit timestamp
  }
  void u8(std::uint8_t v) { out_.push_back(v); }
  void u16(std::uint16_t v) {
    u8(static_cast<std::uint8_t>(v >> 8));
    u8(static_cast<std::uint8_t>(v));
  }
  void u32(std::uint32_t v) {
    for (int s = 24; s >= 0; s -= 8) u8(static_cast<std::uint8_t>(v >> s));
  }
  void u64(std::uint64_t v) {
    for (int s = 56; s >= 0; s -= 8) u8(static_cast<std::uint8_t>(v >> s));
  }
  void symbol(std::string_view s, std::size_t width = 8) {
    for (std::size_t i = 0; i < width; ++i) u8(i < s.size() ? static_cast<std::uint8_t>(s[i]) : ' ');
  }

  std::vector<std::uint8_t>& out_;
};

}  // namespace itch
