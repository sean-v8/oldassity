// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <functional>
#include <optional>
#include <vector>

namespace RecorderSync
{
using Frame = long long;
using Samples = std::vector<float>;
// All coordinates are on the original, uncut project grid. Reads outside
// the clip(s) return silence. Never infer a rate from filename boundaries.
struct Source {
   Frame begin, end;
   std::function<void(Frame, size_t, float *)> read;
};
struct Point {
   Frame fixed{}, moving{};
   bool manual{}, excluded{};
   Frame lag() const { return moving - fixed; }
};
struct Jump {
   Frame left, right, delta; // delta > 0 means more time on the moving side
};
struct Mapping {
   double slope{1.}, intercept{};
   int support{};
   bool reliable{};
   std::vector<Jump> jumps;
   double map(double moving) const { return moving * slope + intercept; }
   double residual(const Point &p) const { return map(p.moving) - p.fixed; }
};
struct Scan {
   int rate;
   Source fixed, moving;
   // Returning false aborts the scan, leaving any previous review intact.
   std::function<bool(int)> progress;
   std::vector<Point> run(int radiusSeconds, int count, std::optional<Point> seed) const;
   std::optional<Point> match(Frame center, Frame expectedLag, int radiusSeconds) const;
};
struct Cancelled {
};
Mapping Fit(std::vector<Point> points, int rate, bool correctRate);
} // namespace RecorderSync
