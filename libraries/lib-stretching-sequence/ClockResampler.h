// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <vector>

// A random-access fractional delay filter for recorder drift (within 2000
// ppm). All phases are DC normalized. 0.95 Nyquist leaves the transition
// band of the 192-tap Blackman-Harris window below the lower Nyquist limit.
// No startup latency, accumulated phase or dependency on the previous seek.
namespace RecorderSync
{
class ClockResampler
{
   static constexpr int Radius = 96, Phases = 1024;
   using Row = std::array<float, 2 * Radius>;
   struct Filter {
      std::array<Row, Phases + 1> weights;
      Filter()
      {
         constexpr double pi = 3.14159265358979323846;
         for (int p = 0; p <= Phases; ++p) {
            auto &row = weights[p];
            double sum{};
            for (int j = 0; j < 2 * Radius; ++j) {
               const double x = pi * (j - Radius + 1 - double(p) / Phases);
               const double a = x / Radius;
               const double window = .35875 + .48829 * std::cos(a) + .14128 * std::cos(2 * a) +
                                     .01168 * std::cos(3 * a);
               row[j] = float(window * (x == 0 ? .95 : std::sin(.95 * x) / x));
               sum += row[j];
            }
            for (auto &value : row)
               value = float(value / sum);
         }
      }
   };

   static float Sample(const float *data, double fraction)
   {
      static const Filter filter;
      const double phase = fraction * Phases;
      const int index = std::min(int(phase), Phases - 1);
      const auto &a = filter.weights[index], &b = filter.weights[index + 1];
      const float f = float(phase - index);
      // Independent lanes allow vectorization without fast-math.
      float lanes[8]{};
      for (int i = 0; i < 2 * Radius; i += 8)
         for (int j = i; j < i + 8; ++j)
            lanes[j - i] += data[j] * (a[j] + f * (b[j] - a[j]));
      return ((lanes[0] + lanes[1]) + (lanes[2] + lanes[3])) +
             ((lanes[4] + lanes[5]) + (lanes[6] + lanes[7]));
   }

   std::vector<float> scratch;

 public:
   using Index = long long;
   // 'offset' is the distance from the exact clip origin to the first
   // grid sample, in output frames. Keep it across cuts and random seeks.
   template <typename Read>
   void Process(float *out, size_t size, Index first, bool reverse, double ratio, double offset,
                Index length, Read read, Index before = 0, Index after = 0)
   {
      while (size) {
         const auto count = std::min<size_t>(size, 8192);
         const auto step = reverse ? -1LL : 1LL;
         const auto position = [&](Index i) { return (i + offset) / ratio; };
         const auto last = first + step * (Index(count) - 1);
         const auto lo = Index(std::floor(position(std::min(first, last)))) - Radius + 1;
         const auto hi = Index(std::floor(position(std::max(first, last)))) + Radius + 1;
         const auto start = std::max(-before, lo), end = std::min(length + after, hi);
         scratch.assign(size_t(hi - lo), 0.f);
         if (end > start)
            read(start, size_t(end - start), scratch.data() + (start - lo));
         for (size_t i = 0; i < count; ++i, first += step) {
            const double x = position(first);
            const auto base = Index(std::floor(x));
            *out++ = Sample(scratch.data() + (base - Radius + 1 - lo), x - base);
         }
         size -= count;
      }
   }
};
} // namespace RecorderSync
