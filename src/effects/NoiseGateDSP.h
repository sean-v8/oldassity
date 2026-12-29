// SPDX-License-Identifier: GPL-2.0-or-later
// Streaming port of Steve Daulton's noisegate.ny and Nyquist tran/gate.c.
#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <vector>

namespace NoiseGate {
struct Settings {
   int mode{}, unlink{};
   double threshold{-40}, frequency{}, reduction{-24}, attack{10}, hold{50}, decay{100};
};

inline int64_t Samples(double rate, double ms)
{
   return std::max<int64_t>(1, std::llround(rate * (ms / 1000)));
}

struct Timing {
   int64_t rise, fall, hold;
   double floor, threshold, up, down;
   Timing(double rate, const Settings &s)
      : rise{Samples(rate, s.attack)}, fall{Samples(rate, s.decay)},
        hold{std::llround(rate * (s.hold / 1000))},
        floor{std::pow(10., s.reduction / 20)}, threshold{std::pow(10., s.threshold / 20)},
        up{std::exp(-std::log(floor) / rise)}, down{std::exp(std::log(floor) / fall)} {}
};

struct Envelope {
   enum { Off, Waiting, Rise, Hold, Fall, Retrigger } state{Off};
   int64_t now{}, startFall{}, startRise{}, on{}, off{}, stop{}, remaining{};
   double value{};

   void Trigger(const Timing &t)
   {
      on = off = now + t.rise;
      const auto total = t.rise + t.fall;
      startRise = on - t.rise * std::min(total, on - startFall) / total;
   }

   double Next(double peak, const Timing &t)
   {
      if (!now) {
         startFall = -t.fall;
         value = t.floor;
      }
      bool hit = peak >= t.threshold;
      if (t.hold) {
         if (peak > t.threshold)
            remaining = t.hold;
         hit = remaining > 0;
         if (hit)
            --remaining;
      }
      if (hit)
         off = now + t.rise;
      switch (state) {
      case Off:
         if (hit) {
            Trigger(t);
            state = now >= startRise ? Rise : Waiting;
         }
         break;
      case Waiting:
         if (now >= startRise)
            state = Rise;
         break;
      case Rise:
         value *= t.up;
         if (now >= on) {
            value = 1;
            state = Hold;
         }
         break;
      case Hold:
         if (!hit && now >= off) {
            state = Fall;
            stop = now + t.fall;
            startFall = now;
         }
         break;
      case Fall:
         value *= t.down;
         if (hit) {
            Trigger(t);
            state = Retrigger;
         }
         else if (now >= stop) {
            value = t.floor;
            state = Off;
         }
         break;
      case Retrigger:
         value *= t.down;
         if (now >= startRise)
            state = Rise;
         else if (now >= stop) {
            state = Waiting;
            value = t.floor;
         }
         break;
      }
      ++now;
      return std::min(1., value);
   }
};

struct Filter {
   struct Section {
      double b{}, c{}, a{}, d{}, z1{}, z2{};
      double Run(double x)
      {
         const double y = b*x + z1;
         z1 = c*x - a*y + z2;
         z2 = b*x - d*y;
         return y;
      }
   };
   std::array<Section, 4> sections;
   void Configure(double w, bool high)
   {
      const double cosine = std::cos(w), sign = high ? -1 : 1;
      size_t i{};
      for (double q : {0.57622191, 0.66045510, 0.94276399, 2.57900101}) {
         const double alpha = std::sin(w) * std::sinh(0.5 / q);
         const double scale = 1 / (1 + alpha);
         const double b = (1 - sign * cosine) * scale / 2;
         sections[i++] = {b, 2*sign*b, -2*cosine*scale, (1-alpha)*scale};
      }
   }
   double Run(double x)
   {
      for (auto &section : sections)
         x = section.Run(x);
      return x;
   }
};

class Processor {
   using Frame = std::array<float, 2>;
   double rate;
   std::vector<Frame> delay;
   size_t pos{};
   std::array<Envelope, 2> envelopes{};
   std::array<Filter, 2> low{}, high{};
   Settings last;
public:
   Processor(double rate, double attackMs)
      : rate{rate}, delay(Samples(rate, attackMs)) { Reset(); }

   void Reset()
   {
      std::fill(delay.begin(), delay.end(), Frame{});
      pos = 0;
      envelopes = {};
      last.frequency = -1;
   }

   void Process(Settings s, const float *const *in, float *const *out,
      size_t length, bool bypass = false)
   {
      // Cap both the detector tap and its rise time, without changing
      // the user's saved attack. Larger edits take effect on restart.
      s.attack = std::min(s.attack, 1000.0 * delay.size() / rate);
      const Timing t{rate, s};
      const double hz = 1000*s.frequency;
      bypass |= s.mode != 0 || hz >= rate * .45;
      const bool split = hz > 20 && !bypass;
      if (s.frequency != last.frequency && hz > 20 && hz < rate * .45) {
         const double w = 6.283185307179586 * hz / rate;
         for (int c = 0; c < 2; ++c) {
            high[c].Configure(w, true);
            low[c].Configure(.91*w, false);
         }
      }
      if (s.attack != last.attack || s.decay != last.decay ||
          s.reduction != last.reduction || s.unlink != last.unlink)
         envelopes = {};
      last = s;
      // Fixed live latency lets the detector tap move without shifting the audio.
      const size_t ahead = std::min(delay.size(), size_t(t.rise));
      for (size_t i = 0; i < length; ++i) {
         const Frame dry = delay[pos];
         delay[pos] = {in[0][i], in[1][i]};
         const auto &future = delay[(pos + ahead) % delay.size()];
         pos = (pos + 1) % delay.size();
         const auto linked = std::max(std::abs(future[0]), std::abs(future[1]));
         // A mono render may supply the same destination for both outputs.
         const int outputs = out[0] == out[1] ? 1 : 2;
         for (int c = 0; c < outputs; ++c) {
            double gain = envelopes[c].Next(s.unlink ? std::abs(future[c]) : linked, t);
            if (s.reduction <= -96)
               gain = (gain - t.floor) / (1 - t.floor);
            out[c][i] = bypass ? dry[c] : split ?
               low[c].Run(dry[c]) + high[c].Run(dry[c])*gain : dry[c]*gain;
         }
      }
   }
};
} // namespace NoiseGate
