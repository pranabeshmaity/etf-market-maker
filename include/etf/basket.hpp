#pragma once
// Underlying basket: N stocks driven by one market factor plus idiosyncratic
// noise (log-normal, zero drift). The ETF's fair value is its NAV per share,
// sum_i shares_i * price_i, recomputed from the constituents every step.
//
// The model is deterministic given a seed, so two Basket instances created
// with the same config produce identical price paths. The simulator uses
// that to pre-compute the NAV path (needed by informed traders, who see the
// future) while the market maker recomputes NAV from live constituent
// prices, as a real desk would.

#include <cmath>
#include <random>
#include <string>
#include <vector>

#include "etf/config.hpp"

namespace etf {

struct Constituent {
  std::string ticker;
  double price;
  double beta;
  double shares_per_etf;  // basket shares per ETF share (creation basket / creation unit)
};

class Basket {
 public:
  explicit Basket(const SimConfig& c) : rng_(c.seed * 0x9E3779B97F4A7C15ULL + 17) {
    std::uniform_real_distribution<double> px(20.0, 400.0), beta(0.7, 1.3), w(0.5, 1.5);
    std::vector<double> weights(static_cast<std::size_t>(c.num_stocks));
    double wsum = 0;
    for (double& x : weights) wsum += (x = w(rng_));
    for (int i = 0; i < c.num_stocks; ++i) {
      Constituent k;
      k.ticker = "STK" + std::to_string(i + 1);
      k.price = px(rng_);
      k.beta = beta(rng_);
      k.shares_per_etf = c.nav0 * (weights[static_cast<std::size_t>(i)] / wsum) / k.price;
      stocks_.push_back(k);
    }
    const double steps_per_year = 252.0 * c.session_seconds / c.dt;
    factor_sd_ = c.factor_vol / std::sqrt(steps_per_year);
    idio_sd_ = c.idio_vol / std::sqrt(steps_per_year);
  }

  void step() {
    const double f = norm_(rng_) * factor_sd_;
    for (Constituent& k : stocks_) {
      const double z = norm_(rng_) * idio_sd_;
      const double var = k.beta * k.beta * factor_sd_ * factor_sd_ + idio_sd_ * idio_sd_;
      k.price *= std::exp(k.beta * f + z - 0.5 * var);
    }
  }

  double nav() const {
    double v = 0;
    for (const Constituent& k : stocks_) v += k.shares_per_etf * k.price;
    return v;
  }

  const std::vector<Constituent>& constituents() const { return stocks_; }

 private:
  std::mt19937_64 rng_;
  std::normal_distribution<double> norm_{0.0, 1.0};
  std::vector<Constituent> stocks_;
  double factor_sd_ = 0;
  double idio_sd_ = 0;
};

}  // namespace etf
