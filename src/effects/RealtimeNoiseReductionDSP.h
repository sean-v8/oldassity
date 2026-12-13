// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "RealFFTf.h"

#include <algorithm>
#include <array>
#include <cmath>

namespace RealtimeNoiseReduction {

constexpr size_t fftSize = 2048;
constexpr size_t hop = fftSize / 4;
constexpr size_t bands = fftSize / 2 + 1;
using Spectrum = std::array<float, bands>;

struct Profile
{
   Spectrum power{};
   double rate{};
};

class Transform
{
public:
   Transform() : plan{GetFFT(fftSize)}
   {
      for (size_t i = 0; i < fftSize; ++i)
         window[i] = static_cast<float>(0.5 - 0.5 * std::cos(6.283185307179586 * i / fftSize));
   }

   void Analyze(const std::array<float, fftSize> &ring, size_t start)
   {
      for (size_t i = 0; i < fftSize; ++i)
         spectrum[i] = ring[(start + i) % fftSize] * window[i];
      RealFFTf(spectrum.data(), plan.get());
   }

   float Power(size_t bin) const
   {
      if (bin == 0 || bin == bands - 1) {
         const auto value = spectrum[bin != 0];
         return value * value;
      }
      const auto offset = plan->BitReversed[bin];
      return spectrum[offset] * spectrum[offset] + spectrum[offset + 1] * spectrum[offset + 1];
   }

   void Synthesize(const Spectrum &gain, std::array<float, fftSize> &output, size_t start)
   {
      inverse[0] = spectrum[0] * gain.front();
      inverse[1] = spectrum[1] * gain.back();
      for (size_t bin = 1; bin < bands - 1; ++bin) {
         const auto offset = plan->BitReversed[bin];
         inverse[2 * bin] = spectrum[offset] * gain[bin];
         inverse[2 * bin + 1] = spectrum[offset + 1] * gain[bin];
      }
      InverseRealFFTf(inverse.data(), plan.get());
      ReorderToTime(plan.get(), inverse.data(), spectrum.data());
      // Four overlapping squared Hann windows sum to 1.5.
      for (size_t i = 0; i < fftSize; ++i)
         output[(start + i) % fftSize] += spectrum[i] * window[i] * (2.0f / 3.0f);
   }

private:
   HFFT plan;
   std::array<float, fftSize> window{}, spectrum{}, inverse{};
};

class Learner
{
public:
   void Feed(const float *samples, size_t count)
   {
      for (size_t i = 0; i < count; ++i) {
         ring[position++ % fftSize] = samples[i];
         if (position >= fftSize && position % hop == 0) {
            transform.Analyze(ring, position % fftSize);
            for (size_t bin = 0; bin < bands; ++bin)
               sums[bin] += transform.Power(bin);
            ++windows;
         }
      }
   }

   bool Finish(Profile &profile, double rate) const
   {
      if (!windows)
         return false;
      bool hasNoise{};
      for (size_t bin = 0; bin < bands; ++bin) {
         profile.power[bin] = static_cast<float>(sums[bin] / windows);
         hasNoise |= profile.power[bin] > 0 && std::isfinite(profile.power[bin]);
      }
      profile.rate = rate;
      return hasNoise;
   }

private:
   Transform transform;
   std::array<float, fftSize> ring{};
   std::array<double, bands> sums{};
   size_t position{}, windows{};
};

class Channel
{
public:
   explicit Channel(double rate) : rate{rate} { Reset(); }

   void Reset()
   {
      input.fill(0);
      output.fill(0);
      previous.fill(1);
      position = sinceFFT = 0;
   }

   void Process(const Profile &profile, double reduction, bool noiseOnly,
      const float *in, float *out, size_t count)
   {
      const float minimum = static_cast<float>(std::pow(10.0, -reduction / 20.0));
      for (size_t i = 0; i < count; ++i) {
         const auto sample = in[i];
         out[i] = output[position];
         output[position] = 0;
         input[position] = sample;
         position = (position + 1) % fftSize;
         if (++sinceFFT != hop)
            continue;
         sinceFFT = 0;
         transform.Analyze(input, position);
         const auto rateRatio = profile.rate > 0 ? rate / profile.rate : 0.0;
         for (size_t bin = 0; bin < bands; ++bin) {
            float target = 1;
            const auto mapped = bin * rateRatio;
            if (rateRatio > 0 && mapped < bands - 1) {
               const auto lower = static_cast<size_t>(mapped);
               const auto weight = mapped - lower;
               const auto noise = profile.power[lower] * (1.0 - weight) + profile.power[lower + 1] * weight;
               if (noise > 0 && std::isfinite(noise)) {
                  // A soft transition around the profiled noise floor avoids
                  // abrupt bin switching when a sustained note decays.
                  const auto snr = transform.Power(bin) / noise;
                  target = minimum + (1 - minimum) *
                     static_cast<float>(std::clamp((snr - 2.0) / 10.0, 0.0, 1.0));
               }
            }
            previous[bin] = target < previous[bin]
               ? 0.72f * previous[bin] + 0.28f * target : target;
         }
         for (size_t bin = 0; bin < bands; ++bin) {
            const auto lower = bin == 0 ? bin : bin - 1;
            const auto upper = std::min(bin + 1, bands - 1);
            const auto gain = (previous[lower] + 2 * previous[bin] + previous[upper]) * 0.25f;
            gains[bin] = noiseOnly ? 1 - gain : gain;
         }
         transform.Synthesize(gains, output, position);
      }
   }

private:
   double rate;
   Transform transform;
   std::array<float, fftSize> input{}, output{};
   Spectrum previous{}, gains{};
   size_t position{}, sinceFFT{};
};

} // namespace RealtimeNoiseReduction
