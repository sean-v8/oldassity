// SPDX-License-Identifier: GPL-2.0-or-later
#include "RecorderSync.h"
#include "ClockResampler.h"
#include <cassert>
#include <cmath>
#include <iostream>
#include <algorithm>
#include <cstdint>
using namespace RecorderSync;

namespace
{
constexpr int rate = 48000;
constexpr Frame hour = 3600LL * rate;
constexpr Frame base = 3000000000LL;
constexpr Frame delay = 7LL * rate + 4321;
constexpr double drift = 1.000018;

double Noise(Frame i)
{
   auto x = uint32_t(i) * 267998317u;
   x = (x ^ (x >> 16)) * 0x45d9f3bu;
   x = (x ^ (x >> 16)) * 0x45d9f3bu;
   return (x ^ (x >> 16)) / 2147483648. - 1;
}

// Broadband attacks at irregular intervals on top of a quieter bed.
// Generated on demand. No fixture files or multi-hour sample allocations.
double Sound(Frame t)
{
   if (t < 0 || t >= 3 * hour)
      return 0.;
   const auto pulse = t / 13513;
   const auto age = (t % 13513) - 4500 - int(Noise(pulse) * 3900);
   const double env =
      age < 0 || age > 3800 ? 0. : (.55 + .44 * Noise(pulse + 55)) * std::exp(-age / 830.);
   return (.008 + env) * Noise(t);
}

Source Simulate(bool room, int gap = 0)
{
   return {base, base + 3 * hour, [=](Frame pos, size_t n, float *out) {
              for (size_t i = 0; i < n; ++i) {
                 const Frame t = pos + Frame(i) - base;
                 if (!room) {
                    out[i] = float(Sound(t));
                    continue;
                 }
                 const double x = (t - delay - (t > 3 * hour / 2 ? gap : 0)) / drift;
                 const Frame k = Frame(std::floor(x));
                 const double f = x - k;
                 out[i] = float(-.45 * ((1 - f) * Sound(k) + f * Sound(k + 1)) +
                                .12 * Sound(k - 173) + .016 * Noise(t + 400));
              }
           }};
}

void TestScan()
{
   Scan scan{rate, Simulate(false), Simulate(true), {}};
   auto points = scan.run(15, 19, {});
   std::cout << "Three hours, offset + drift, inverted guide with echo: " << points.size()
             << " hits\n";
   auto fit = Fit(points, rate, true);
   assert(points.size() >= 16 && fit.reliable && fit.jumps.empty());
   for (int i = 0; i <= 24; ++i) {
      const Frame t = 3 * hour * i / 24;
      assert(std::abs(fit.map(base + delay + t * drift) - (base + t)) < 2.);
   }
   for (auto gap : {48047, -48048}) {
      scan.moving = Simulate(true, gap);
      points = scan.run(15, 19, {});
      fit = Fit(points, rate, true);
      std::cout << "Step " << gap << " samples: " << fit.jumps.size() << " alerts\n";
      assert(fit.jumps.size() == 1);
      assert(std::abs(fit.jumps.front().delta - gap) <= 2);
      const auto split = base + Frame((3 * hour / 2 - delay) / drift);
      assert(fit.jumps.front().left < split + rate * 2);
      assert(fit.jumps.front().right > split - rate * 2);
      assert(fit.jumps.front().right - fit.jumps.front().left < 18 * rate);
   }
   // Same-clock test, with a large negative offset and no rate change.
   scan.moving = {base, base + 3 * hour, [](Frame t, size_t n, float *p) {
                     for (size_t i = 0; i < n; ++i)
                        p[i] = float(Sound(t + Frame(i) - base + 48048));
                  }};
   const auto same = Fit(scan.run(3, 7, {}), rate, false);
   assert(same.reliable && same.slope == 1 && same.intercept == 48048);
   scan.progress = [](int) { return false; };
   try {
      scan.run(15, 5, {});
      assert(false);
   } catch (Cancelled &) {
   }
   scan.progress = {};
   scan.moving.read = [](Frame, size_t n, float *data) { std::fill_n(data, n, 0.f); };
   assert(scan.run(1, 5, {}).empty());
}
void TestFit()
{
   std::vector<Point> p;
   for (int i = 0; i <= 20; ++i)
      p.push_back({base + i * hour / 10, base + i * hour / 10 + delay + i * 300});
   p[5].moving += 123456;
   const auto m = Fit(p, rate, true);
   assert(m.reliable && m.support == 20 && m.jumps.empty());
   assert(std::abs(m.residual(p[0])) < .001 && std::abs(m.residual(p[20])) < .001);
   p[5].excluded = true;
   auto reflection = p;
   reflection[0].manual = true;
   reflection[0].moving -= 202;
   const auto pinned = Fit(reflection, rate, true);
   assert(pinned.reliable && pinned.jumps.empty());
   assert(std::abs(pinned.slope - m.slope) < 1.e-10);
   assert(std::abs(pinned.residual(reflection[0])) < .001);
   p[0].manual = p[20].manual = true;
   p[20].moving += 7234;
   const auto pins = Fit(p, rate, true);
   assert(pins.reliable && std::abs(pins.residual(p[20])) < .001);
   assert(std::abs(pins.residual(p[0])) < .001);
   const auto shift = Fit({{base, base - 48047, true}}, rate, false);
   assert(shift.reliable && shift.slope == 1 && shift.intercept == 48047);
   assert(!Fit({}, rate, true).reliable);
   assert(!Fit({{0, 100, true}, {rate, rate * 2, true}}, rate, true).reliable);
}
void TestFilter()
{
   ClockResampler r;
   constexpr int size = 20349;
   for (double ratio : {1. / drift, 1.00000003, 1.001}) {
      const double angular = 6.283185307179586 * 20000 / rate;
      auto sine = [&](Frame t, size_t n, float *p) {
         assert(t >= 0 && t + Frame(n) <= base + hour);
         for (size_t i = 0; i < n; ++i)
            p[i] = float(std::cos((t + Frame(i) - base) * angular));
      };
      Samples a(size), b(size), c(size);
      r.Process(a.data(), size, base, false, ratio, .31, base + hour, sine);
      r.Process(b.data(), size, base + size - 1, true, ratio, .31, base + hour, sine);
      for (int j = 0; j < size; j += 97)
         r.Process(c.data() + j, std::min(97, size - j), base + j, false, ratio, .31,
                   base + hour, sine);
      double worst{};
      for (int j = 0; j < size; ++j) {
         assert(a[j] == b[size - 1 - j] && a[j] == c[j]);
         worst = std::max(
            worst, std::abs(a[j] - std::cos(((base + j + .31) / ratio - base) * angular)));
      }
      assert(worst < .00002);
   }
   float impulse[20];
   r.Process(impulse, 20, 0, false, .99998, -.3, 20, [](Frame t, size_t n, float *data) {
      assert(t == 0 && n == 20);
      data[0] = 1;
   });
   assert(impulse[0] > .7);
}
} // namespace
int main()
{
   TestFit();
   TestFilter();
   TestScan();
   std::cout << "Recorder sync tests passed\n";
   return 0;
}
