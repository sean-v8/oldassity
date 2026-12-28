// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <vector>

namespace CompressorDSP {
struct CompressorSettings
{
   double threshold{-12.0}, noiseFloor{-40.0}, ratio{2.0};
   double attack{0.2}, release{1.0}, makeup{};
   bool peak{};
};

// Fixed internal blocks make the original two-buffer follower independent
// of the host's callback size. Both processing paths use the same latency.
class Channel
{
public:
   static std::size_t Block(double rate)
   { return std::max<std::size_t>(1, std::llround(0.2 * rate)); }
   static std::size_t Lookahead(double rate) { return 2 * Block(rate); }
   explicit Channel(double rate)
      : mRate(rate), mBlock(Block(rate)), mAudio(mBlock), mPrevious(mBlock),
        mEnv(mBlock), mPreviousEnv(mBlock), mOutput(mBlock) {}

   void Reset(bool bypass = false) noexcept
   {
      mSquares.fill(0); mPosition = mFill = 0; mSum = mLast = 0;
      mQuiet = 100; mHavePrevious = false;
      std::fill(mOutput.begin(), mOutput.end(), 0);
      std::fill(mDry.begin(), mDry.end(), 0);
      mWet = bypass ? 0 : 1;
   }
   void Process(const CompressorSettings &s, const float *input, float *output,
      std::size_t length, bool bypass = false) noexcept
   {
      const auto fade = 1.0 / std::max(1.0, 0.005 * mRate);
      for (std::size_t i = 0; i < length; ++i) {
         const auto sample = input[i];
         mWet = bypass ? std::max(0.0, mWet-fade) : std::min(1.0, mWet+fade);
         // Avoid a float subtraction and cancellation at the fade endpoints.
         output[i] = mWet == 1.0 ? mOutput[mFill] : mWet == 0.0 ? mDry[mFill]
            : mDry[mFill] + mWet * (mOutput[mFill] - mDry[mFill]);
         mAudio[mFill++] = sample;
         if (mFill == mBlock) { Finish(s); mFill = 0; }
      }
   }
private:
   void Finish(const CompressorSettings &s) noexcept
   {
      const double threshold = std::pow(10., s.threshold/20.);
      const double floor = std::pow(10., s.noiseFloor/20.);
      const double inverse = std::exp(std::log(threshold)/(mRate*s.attack+0.5));
      const double decay = std::exp(std::log(threshold)/(mRate*s.release+0.5));
      const double makeup = std::pow(10., s.makeup/20.);
      const double compression = 1.-1./s.ratio;
      if (!mHavePrevious) {
         mLast = threshold;
         for (auto x : mAudio) mLast = std::max(mLast, double(std::abs(x)));
      }
      mSum = 0;
      for (auto x : mSquares) mSum += x;
      double last = mLast;
      for (std::size_t i=0; i<mBlock; ++i) {
         const float x = mAudio[i];
         double level = std::abs(x);
         if (!s.peak) {
            mSum -= mSquares[mPosition];
            mSquares[mPosition] = x*x;
            mSum += mSquares[mPosition];
            mPosition = (mPosition+1)%mSquares.size();
            level = float(std::sqrt(std::max(0.,mSum)/mSquares.size()));
         }
         mQuiet = level < floor ? std::min(100u,mQuiet+1) : 0;
         if (mQuiet < 100) last = std::max({last*decay,threshold,level});
         mEnv[i] = last;
      }
      mLast = last;
      for (std::size_t i=mBlock; i--;) {
         last = std::max(threshold,last*inverse);
         if (mEnv[i] < last) mEnv[i] = last;
         else last = mEnv[i];
      }
      if (mHavePrevious) {
         // Original Follow(): propagate into the previous buffer until intersection.
         bool intersect = false;
         for (std::size_t i=mBlock; i--;) {
            last = std::max(threshold,last*inverse);
            if (mPreviousEnv[i] < last) mPreviousEnv[i] = last;
            else { intersect = true; break; }
         }
         if (!intersect) {
            last = mPreviousEnv[0];
            for (std::size_t i=1; i<mBlock; ++i) {
               last /= inverse;
               if (mPreviousEnv[i] > last) mPreviousEnv[i] = last;
               else { intersect = true; break; }
            }
            if (!intersect) {
               // Limit the envelope, not the signed input samples (the old
               // destructive implementation wrote into the audio here).
               for (std::size_t i=0; i<mBlock; ++i) {
                  last /= inverse;
                  if (mEnv[i] > last) mEnv[i] = last;
                  else { intersect = true; break; }
               }
               if (!intersect) mLast = last;
            }
         }
         for (std::size_t i=0; i<mBlock; ++i) {
            mDry[i] = mPrevious[i];
            mOutput[i] = mPrevious[i]*makeup*std::pow(
               (s.peak ? 1. : threshold)/std::max(threshold,double(mPreviousEnv[i])),compression);
         }
      }
      mAudio.swap(mPrevious); mEnv.swap(mPreviousEnv); mHavePrevious = true;
   }
   double mRate;
   std::size_t mBlock;
   std::vector<float> mAudio, mPrevious, mEnv, mPreviousEnv, mOutput;
   std::vector<float> mDry = std::vector<float>(mBlock);
   std::array<double,100> mSquares{};
   std::size_t mPosition{}, mFill{};
   double mSum{}, mLast{}, mWet{1};
   unsigned mQuiet{100};
   bool mHavePrevious{};
};
} // namespace CompressorDSP
