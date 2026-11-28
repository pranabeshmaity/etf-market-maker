#pragma once
// Ridge regression y ~ X b solved through the normal equations
// (X'X + lambda I) b = X'y with Cholesky decomposition. Small and
// dependency-free: the backtest regresses ETF returns on ~30 constituent
// returns, so a k x k solve is all that is needed.

#include <cmath>
#include <cstddef>
#include <stdexcept>
#include <vector>

namespace bt {

struct RidgeFit {
  std::vector<double> beta;
  double r2 = 0;
};

// rows: n samples of k regressors (row-major), y: n targets. lambda_scale
// is relative to the mean diagonal of X'X so it is unit-free.
inline RidgeFit ridge(const std::vector<std::vector<double>>& X, const std::vector<double>& y, double lambda_scale) {
  const std::size_t n = X.size();
  if (n == 0 || y.size() != n) throw std::invalid_argument("ridge: empty or mismatched data");
  const std::size_t k = X[0].size();
  std::vector<double> A(k * k, 0.0), b(k, 0.0);
  for (std::size_t r = 0; r < n; ++r) {
    const auto& x = X[r];
    for (std::size_t i = 0; i < k; ++i) {
      b[i] += x[i] * y[r];
      for (std::size_t j = 0; j <= i; ++j) A[i * k + j] += x[i] * x[j];
    }
  }
  double diag = 0;
  for (std::size_t i = 0; i < k; ++i) diag += A[i * k + i];
  const double lambda = lambda_scale * (diag / static_cast<double>(k));
  for (std::size_t i = 0; i < k; ++i) A[i * k + i] += lambda;

  // Cholesky: A = L L' (lower triangle stored in A).
  for (std::size_t j = 0; j < k; ++j) {
    double d = A[j * k + j];
    for (std::size_t m = 0; m < j; ++m) d -= A[j * k + m] * A[j * k + m];
    if (d <= 0) throw std::runtime_error("ridge: matrix not positive definite");
    const double ljj = std::sqrt(d);
    A[j * k + j] = ljj;
    for (std::size_t i = j + 1; i < k; ++i) {
      double s = A[i * k + j];
      for (std::size_t m = 0; m < j; ++m) s -= A[i * k + m] * A[j * k + m];
      A[i * k + j] = s / ljj;
    }
  }
  // Forward then back substitution.
  std::vector<double> z(k);
  for (std::size_t i = 0; i < k; ++i) {
    double s = b[i];
    for (std::size_t m = 0; m < i; ++m) s -= A[i * k + m] * z[m];
    z[i] = s / A[i * k + i];
  }
  RidgeFit fit;
  fit.beta.assign(k, 0.0);
  for (std::size_t ii = k; ii-- > 0;) {
    double s = z[ii];
    for (std::size_t m = ii + 1; m < k; ++m) s -= A[m * k + ii] * fit.beta[m];
    fit.beta[ii] = s / A[ii * k + ii];
  }
  // In-sample R^2.
  double ym = 0;
  for (double v : y) ym += v;
  ym /= static_cast<double>(n);
  double ss_res = 0, ss_tot = 0;
  for (std::size_t r = 0; r < n; ++r) {
    double pred = 0;
    for (std::size_t i = 0; i < k; ++i) pred += fit.beta[i] * X[r][i];
    ss_res += (y[r] - pred) * (y[r] - pred);
    ss_tot += (y[r] - ym) * (y[r] - ym);
  }
  fit.r2 = ss_tot > 0 ? 1.0 - ss_res / ss_tot : 0.0;
  return fit;
}

}  // namespace bt
