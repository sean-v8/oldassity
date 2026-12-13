// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <vector>

namespace LegacyCompressor {

struct CompressorSettings
{
   double threshold{-12.0}, noiseFloor{-40.0}, ratio{2.0};
   double attack{0.2}, release{1.0}, makeup{};
   bool peak{};
};

// Independent detectors, as in the legacy compressor. The fixed lookahead
// keeps the host latency stable when attack or threshold changes.
class Channel
{
public:
   static std::size_t Lookahead(double rate)
   {
      return static_cast<std::size_t>(std::llround(0.2 * rate));
   }

   explicit Channel(double rate)
      : mRate{rate}, mLatency{Lookahead(rate)}, mHistory(mLatency + 1),
        mCandidates(mLatency + 1) {}

   void Reset(bool bypass = false) noexcept
   {
      mSquares.fill(0.0);
      mPosition = mIndex = mHead = mCount = 0;
      mSum = mEnvelope = 0.0;
      mQuietSamples = 100;
      mWet = bypass ? 0.0 : 1.0;
   }

   void Process(const CompressorSettings &settings, const float *input,
      float *output, std::size_t length, bool bypass = false) noexcept
   {
      const auto thresholdLog = settings.threshold * std::log(10.0) / 20.0;
      const auto threshold = std::exp(thresholdLog);
      const auto floor = std::pow(10.0, settings.noiseFloor / 20.0);
      const auto makeup = std::pow(10.0, settings.makeup / 20.0);
      const auto attack = -thresholdLog / (mRate * settings.attack + 0.5);
      const auto release = std::exp(thresholdLog / (mRate * settings.release + 0.5));
      const auto compression = 1.0 - 1.0 / settings.ratio;
      const auto referenceLog = settings.peak ? 0.0 : thresholdLog;
      mEnvelope = std::max(mEnvelope, threshold);
      const auto fadeStep = 1.0 / std::max(1.0, 0.005 * mRate);
      if (mAttack != attack) {
         mAttack = attack;
         mHead = mCount = 0;
         const auto first = mIndex - std::min(mIndex, mLatency);
         for (auto index = first; index < mIndex; ++index)
            PushCandidate(index);
      }

      for (std::size_t i = 0; i < length; ++i) {
         const double sample = input[i];
         const double square = sample * sample;
         mSum -= mSquares[mPosition];
         mSum += square;
         mSquares[mPosition] = square;
         if (++mPosition == mSquares.size()) {
            mPosition = 0;
            // Avoid accumulated rounding error after long silent sections.
            mSum = 0.0;
            for (const auto value : mSquares)
               mSum += value;
         }

         const auto level = settings.peak ? std::abs(sample)
            : std::sqrt(std::max(0.0, mSum) / mSquares.size());
         mQuietSamples = level < floor ? std::min(mQuietSamples + 1, 100u) : 0;
         if (mQuietSamples < 100)
            mEnvelope = std::max({level, threshold, mEnvelope * release});

         const auto delayed = mIndex - std::min(mIndex, mLatency);
         if (mCount && mCandidates[mHead] < delayed) {
            mHead = (mHead + 1) % mCandidates.size();
            --mCount;
         }
         mHistory[mIndex % mHistory.size()] = {sample, std::log(mEnvelope)};
         PushCandidate(mIndex);

         // Reproduce the legacy backward attack ramp within the lookahead
         // window: max over future envelopes discounted by their distance.
         const auto candidate = mCandidates[mHead];
         const auto envelopeLog = std::max(thresholdLog,
            LogEnvelope(candidate) - mAttack * (candidate - delayed));
         const auto dry = mIndex < mLatency ? 0.0 : mHistory[delayed % mHistory.size()].sample;
         const auto gain = makeup * std::exp((referenceLog - envelopeLog) * compression);
         mWet = bypass ? std::max(0.0, mWet - fadeStep) : std::min(1.0, mWet + fadeStep);
         output[i] = dry * (1.0 + mWet * (gain - 1.0));
         ++mIndex;
      }
   }

private:
   struct Frame { double sample{}, envelopeLog{}; };

   double LogEnvelope(std::size_t index) const
   {
      return mHistory[index % mHistory.size()].envelopeLog;
   }

   void PushCandidate(std::size_t index)
   {
      // Later retained peaks only replace older peaks when the later peak
      // dominates at every output position they share.
      while (mCount) {
         const auto back = mCandidates[(mHead + mCount - 1) % mCandidates.size()];
         if (LogEnvelope(back) > LogEnvelope(index) - mAttack * (index - back))
            break;
         --mCount;
      }
      mCandidates[(mHead + mCount) % mCandidates.size()] = index;
      ++mCount;
   }

   double mRate;
   std::size_t mLatency;
   std::vector<Frame> mHistory;
   std::vector<std::size_t> mCandidates;
   std::size_t mIndex{}, mHead{}, mCount{};
   double mAttack{}, mWet{1.0};
   std::array<double, 100> mSquares{};
   std::size_t mPosition{};
   double mSum{}, mEnvelope{};
   unsigned mQuietSamples{100};
};

} // namespace LegacyCompressor
