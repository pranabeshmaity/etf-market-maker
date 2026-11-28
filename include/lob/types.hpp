#pragma once
// Core value types shared by the order book, matching engine, ITCH handler
// and ETF simulator. Prices are integer ticks so that comparisons and
// arithmetic are exact (no floating point anywhere on the hot path).

#include <cstdint>

namespace lob {

using OrderId = std::uint64_t;
using Price = std::int64_t;  // integer ticks, e.g. 1 tick = $0.0001 for ITCH
using Qty = std::int64_t;    // shares / contracts

enum class Side : std::uint8_t { Buy = 0, Sell = 1 };

constexpr Side opposite(Side s) noexcept { return s == Side::Buy ? Side::Sell : Side::Buy; }

// True if an incoming order on `taker` side at `limit` can trade against a
// resting order at `resting`.
constexpr bool crosses(Side taker, Price limit, Price resting) noexcept {
  return taker == Side::Buy ? resting <= limit : resting >= limit;
}

inline constexpr std::uint32_t kNil = 0xFFFFFFFFu;

}  // namespace lob
