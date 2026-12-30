// SPDX-License-Identifier: GPL-2.0-or-later
#include "RecorderSync.h"
#include <algorithm>
#include <cmath>
#include <complex>
#include <numeric>
#include <utility>

namespace RecorderSync
{
namespace
{
using Complex = std::complex<double>;
constexpr double pi = 3.14159265358979323846;

double Median(std::vector<double> v)
{
   if (v.empty())
      return 0;
   auto mid = v.begin() + v.size() / 2;
   std::nth_element(v.begin(), mid, v.end());
   return v.size() % 2 ? *mid : (*mid + *std::max_element(v.begin(), mid)) * .5;
}

// In-place radix 2, double precision. The coarse pass may need substantially
// more than 8192 bins. No global FFT state or host objects in the estimator.
void Transform(std::vector<Complex> &a, bool inverse)
{
   const size_t n = a.size();
   for (size_t i = 1, j = 0; i < n; ++i) {
      auto bit = n >> 1;
      for (; j & bit; bit >>= 1)
         j ^= bit;
      j ^= bit;
      if (i < j)
         std::swap(a[i], a[j]);
   }
   for (size_t half = 1; half < n; half *= 2) {
      const Complex step = std::polar(1., (inverse ? pi : -pi) / half);
      for (size_t i = 0; i < n; i += 2 * half) {
         Complex phase{1, 0};
         for (size_t j = i; j < i + half; ++j, phase *= step) {
            const auto odd = a[j + half] * phase;
            a[j + half] = a[j] - odd;
            a[j] += odd;
         }
      }
   }
   if (inverse)
      for (auto &v : a)
         v /= n;
}

// A is wholly inside B for every lag inspected, so a circular correlation
// padded to B's length contains all the required linear lags.
std::vector<Complex> Correlate(const Samples &a, const Samples &b, int rate = 0)
{
   size_t n = 1;
   while (n < b.size())
      n *= 2;
   std::vector<Complex> x(n), y(n);
   std::copy(a.begin(), a.end(), x.begin());
   std::copy(b.begin(), b.end(), y.begin());
   Transform(x, false);
   Transform(y, false);
   double power{};
   for (size_t i = 0; i < n; ++i) {
      x[i] = std::conj(x[i]) * y[i];
      power += std::abs(x[i]);
   }
   if (rate && power > 0) {
      // Regularized phase weighting suppresses periodic bass and reduces
      // sensitivity to mic EQ without amplifying empty spectral bins.
      for (size_t i = 0; i < n; ++i) {
         const double hz = double(std::min(i, n - i)) * rate / n;
         if (hz < 45 || hz > 14500)
            x[i] = 0;
         else
            x[i] /= std::abs(x[i]) + .18 * power / n;
      }
   }
   Transform(x, true);
   return x;
}

// Four-millisecond bins. Whiten the energy envelope locally, keeping
// attacks. Memory use is independent of show duration.
Samples Onsets(const Source &s, Frame start, int bins, int hop,
               const std::function<void()> &poll = {})
{
   Samples result(bins);
   const int batch = std::max(1, 131072 / hop);
   Samples data(batch * hop);
   double last{}, level{};
   for (int i = 0; i < bins; i += batch) {
      if (poll)
         poll();
      const int take = std::min(batch, bins - i);
      s.read(start + Frame(i) * hop, take * hop, data.data());
      for (int j = 0; j < take; ++j) {
         double energy{};
         for (int k = 0; k < hop; ++k) {
            const double v = data[j * hop + k];
            const auto diff = v - last;
            energy += v * v + 8 * diff * diff;
            last = v;
         }
         const double e = std::sqrt(energy);
         if (i + j)
            result[i + j] = float(std::max(0., e - level) / std::sqrt(e + level + 1e-20));
         level += .22 * (e - level);
      }
   }
   return result;
}

struct Match {
   int index{};
   double score{};
};

Match Coarse(Samples a, const Samples &b)
{
   const auto mean = std::accumulate(a.begin(), a.end(), 0.) / a.size();
   for (auto &v : a)
      v -= float(mean);
   const auto x = Correlate(a, b);
   const auto energy = std::inner_product(a.begin(), a.end(), a.begin(), 0.);
   double sum{}, power{};
   Match best;
   for (size_t i = 0; i < b.size(); ++i) {
      sum += b[i];
      power += double(b[i]) * b[i];
      if (i + 1 < a.size())
         continue;
      const auto j = i + 1 - a.size();
      const auto denom = energy * (power - sum * sum / a.size());
      if (denom > 1e-20) {
         const auto score = x[j].real() / std::sqrt(denom);
         if (score > best.score)
            best = {int(j), score};
      }
      sum -= b[j];
      power -= double(b[j]) * b[j];
   }
   return best;
}

std::optional<int> Fine(const Source &fixed, const Source &moving, Frame hit, Frame lag,
                        int rate)
{
   const int radius = rate / 25, length = rate / 2;
   Samples a(length), b(length + 2 * radius);
   fixed.read(hit - length / 2, a.size(), a.data());
   moving.read(hit - length / 2 + lag - radius, b.size(), b.data());
   for (int i = 0; i < length; ++i)
      a[i] *= float(.5 - .5 * std::cos(2 * pi * i / length));
   const auto x = Correlate(a, b, rate);
   double peak{}, power{}, second{};
   int winner{};
   for (int i = 0; i <= 2 * radius; ++i) {
      const auto v = std::abs(x[i].real());
      power += v * v;
      if (v > peak) {
         peak = v;
         winner = i;
      }
   }
   for (int i = 0; i <= 2 * radius; ++i)
      if (std::abs(i - winner) > rate / 1000)
         second = std::max(second, std::abs(x[i].real()));
   if (peak < 1e-8 || peak < 6 * std::sqrt(power / (2 * radius + 1)) || peak < 1.12 * second)
      return {};
   return winner - radius;
}
} // namespace

std::optional<Point> Scan::match(Frame center, Frame expectedLag, int radiusSeconds) const
{
   const int hop = rate / 250;
   const int n = 6 * rate / hop;
   const int radius = radiusSeconds * rate / hop;
   const Frame start = center - n * hop / 2;
   auto a = Onsets(fixed, start, n, hop);
   const auto b = Onsets(moving, start + expectedLag - radius * hop, n + 2 * radius, hop);
   const auto coarse = Coarse(a, b);
   if (coarse.score < .075)
      return {};
   const auto lag = expectedLag + (coarse.index - radius) * hop;
   // Prefer an exposed attack over an arbitrary center-of-window sample.
   const auto bin = std::max_element(a.begin() + n / 10, a.end() - n / 10) - a.begin();
   const Frame hit = start + bin * hop;
   Samples attack(rate / 40);
   fixed.read(hit, attack.size(), attack.data());
   const auto p = std::max_element(attack.begin(), attack.end(),
                                   [](float x, float y) { return std::abs(x) < std::abs(y); });
   if (std::abs(*p) < 1e-9)
      return {};
   const Frame peak = hit + (p - attack.begin());
   const auto delta = Fine(fixed, moving, peak, lag, rate);
   if (!delta)
      return {};
   return Point{peak, peak + lag + *delta};
}

std::vector<Point> Scan::run(int radiusSeconds, int count, std::optional<Point> seed) const
{
   const auto poll = [&](int p) {
      if (progress && !progress(p))
         throw Cancelled{};
   };
   Frame guess = seed ? seed->lag() : moving.begin - fixed.begin;
   const auto overlap = std::min(fixed.end - fixed.begin, moving.end - moving.begin);
   if (overlap < 3 * rate)
      return {};
   if (!seed) {
      const int hop = rate / 250;
      const int bins = int(std::min<Frame>(20 * rate, overlap / 2) / hop);
      const int radius = radiusSeconds * rate / hop;
      double best = 0.;
      for (int i = 0; i < 3; ++i) {
         const auto t = fixed.begin + (overlap - bins * hop) * (i + 1) / 4;
         const auto a = Onsets(fixed, t, bins, hop);
         const auto b = Onsets(moving, t + moving.begin - fixed.begin - radius * hop,
                               bins + 2 * radius, hop, [&] { poll(i * 8); });
         const auto coarse = Coarse(a, b);
         if (coarse.score > best) {
            best = coarse.score;
            guess = moving.begin - fixed.begin + (coarse.index - radius) * hop;
         }
      }
      if (best < .055)
         return {};
   }
   const auto begin = std::max(fixed.begin, moving.begin - guess);
   const auto end = std::min(fixed.end, moving.end - guess);
   if (end <= begin)
      return {};
   const auto margin = std::min<Frame>(4 * rate, (end - begin) / 3);
   count =
      std::min(count, int(std::min<Frame>(200, 1 + (end - begin - 2 * margin) / (6 * rate))));
   std::vector<Point> points;
   if (seed)
      points.push_back(*seed);
   for (int i = 0; i < count; ++i) {
      poll(25 + 65 * i / count);
      const Frame t = begin + margin + (end - begin - 2 * margin) * i / std::max(1, count - 1);
      // Drift and a possible recorder restart may both be present.
      const int radius = 2 + int(std::min<Frame>(6, (end - begin) / (rate * 10000LL)));
      if (const auto p = match(t, guess, radius))
         points.push_back(*p);
   }
   // Bisect sustained steps while recognizable hits remain. Report the
   // bracketing hits, never manufacture a dropout position or pick a culprit.
   for (int pass = 0; pass < 12; ++pass) {
      const auto suspected = Fit(points, rate, true).jumps;
      bool narrowed = false;
      for (const auto &jump : suspected) {
         if (jump.right - jump.left <= 12 * rate || points.size() >= 160)
            continue;
         poll(90 + pass * 9 / 12);
         const auto mid = (jump.left + jump.right) / 2;
         const auto p = match(mid, guess, 3);
         if (!p || p->fixed <= jump.left || p->fixed >= jump.right)
            continue;
         points.push_back(*p);
         narrowed = true;
      }
      if (!narrowed)
         break;
   }
   poll(100);
   return points;
}

Mapping Fit(std::vector<Point> points, int rate, bool correctRate)
{
   Mapping result;
   points.erase(
      std::remove_if(points.begin(), points.end(), [](const auto &p) { return p.excluded; }),
      points.end());
   if (points.empty())
      return result;
   std::sort(points.begin(), points.end(),
             [](const auto &a, const auto &b) { return a.fixed < b.fixed; });
   std::vector<Point> pins;
   for (auto p : points)
      if (p.manual)
         pins.push_back(p);
   // The room may consistently correlate to a reflection. Keep a well
   // supported clock slope when the user pins the direct arrival instead.
   // Do not treat that deliberate offset as a dropout or a new rate.
   if (pins.size() == 1 && points.size() > 1) {
      points.erase(
         std::remove_if(points.begin(), points.end(), [](auto p) { return p.manual; }),
         points.end());
      auto measured = Fit(points, rate, correctRate);
      if (measured.reliable || !correctRate) {
         measured.intercept = pins[0].fixed - measured.slope * pins[0].moving;
         measured.reliable = true;
         return measured;
      }
      points.push_back(pins.front());
      std::sort(points.begin(), points.end(),
                [](const auto &a, const auto &b) { return a.fixed < b.fixed; });
   }
   const auto span = points.back().fixed - points.front().fixed;
   const auto tolerance = std::max(4., rate * .0015);
   const auto n = points.size();

   // Compare robust local levels on either side of each interval after
   // removing ordinary drift. A lone bad match is not a missing segment.
   std::vector<double> local;
   for (size_t i = 1; i < n; ++i) {
      const auto dt = points[i].fixed - points[i - 1].fixed;
      if (dt > rate)
         local.push_back(double(points[i].lag() - points[i - 1].lag()) / dt);
   }
   const auto baseline = Median(local);
   const auto level = [&](size_t i) {
      return points[i].lag() - baseline * (points[i].fixed - points[0].fixed);
   };
   for (size_t i = 2; i + 1 < n; ++i) {
      const double jump = level(i) - level(i - 1);
      const double noise =
         std::max(std::abs(level(i + 1) - level(i)), std::abs(level(i - 1) - level(i - 2)));
      if (std::abs(jump) > std::max(rate * .004, 5 * noise))
         result.jumps.push_back({points[i - 1].fixed, points[i].fixed, std::llround(jump)});
   }

   // Deterministic consensus over distant pairs. One manual hit fixes the
   // intercept, two replace the automatic fit. All other points still check it.
   double bestError = 1e100;
   auto evaluate = [&](const Point &a, const Point &b) {
      const auto dx = b.moving - a.moving;
      const double slope = dx && correctRate ? double(b.fixed - a.fixed) / dx : 1.;
      if (slope < .998 || slope > 1.002)
         return;
      const double intercept = a.fixed - slope * a.moving;
      double error{};
      int votes{};
      for (const auto &p : points) {
         const auto r = std::abs(p.moving * slope + intercept - p.fixed);
         if (r <= tolerance) {
            ++votes;
            error += r;
         }
      }
      if (votes > result.support || (votes == result.support && error < bestError)) {
         result.slope = slope;
         result.intercept = intercept;
         result.support = votes;
         bestError = error;
      }
   };
   if (pins.size() >= 2 && correctRate) {
      if (pins.front().fixed != pins.back().fixed && pins.front().moving != pins.back().moving)
         evaluate(pins.front(), pins.back());
      result.reliable = result.support != 0;
      return result;
   }
   for (const auto &a : pins.empty() ? points : pins) {
      evaluate(a, a);
      if (correctRate)
         for (const auto &b : points)
            if (std::abs(b.fixed - a.fixed) >= std::max<Frame>(rate, span / 3))
               evaluate(a, b);
   }

   // Least-squares refinement using only agreeing measurements, centered
   // near the data (sample positions can exceed 2^31).
   if (correctRate && result.support >= 3) {
      double x{}, y{}, xx{}, xy{};
      int k{};
      const auto origin = pins.empty() ? points.front() : pins.front();
      for (const auto &p : points) {
         if (std::abs(result.residual(p)) > tolerance)
            continue;
         const double u = p.moving - origin.moving, v = p.fixed - origin.fixed;
         ++k;
         x += u;
         y += v;
         xx += u * u;
         xy += u * v;
      }
      if (pins.empty()) {
         xx -= x * x / k;
         xy -= x * y / k;
      }
      if (xx > 0 && xy / xx >= .998 && xy / xx <= 1.002) {
         result.slope = xy / xx;
         result.intercept = origin.fixed - result.slope * origin.moving;
         if (pins.empty())
            result.intercept += (y - result.slope * x) / k;
      }
   }
   if (std::abs(result.slope - 1.) < 1.e-12)
      result.slope = 1.;
   result.support = 0;
   Frame first{}, last{};
   for (auto p : points) {
      if (std::abs(result.residual(p)) > tolerance)
         continue;
      if (!result.support++)
         first = p.fixed;
      last = p.fixed;
   }
   result.reliable =
      result.support >= 3 && result.support * 2 > int(n) && last - first >= span / 2;
   if (!pins.empty() && (!correctRate || n == 1))
      result.reliable = true;
   return result;
}
} // namespace RecorderSync
