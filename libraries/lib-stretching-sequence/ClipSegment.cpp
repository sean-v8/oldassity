/*  SPDX-License-Identifier: GPL-2.0-or-later */
/*!********************************************************************

  Audacity: A Digital Audio Editor

  ClipSegment.cpp

  Matthieu Hodgkinson

**********************************************************************/
#include "ClipSegment.h"
#include "ClockResampler.h"
#include <cmath>
#include "ClipInterface.h"
#include "SampleFormat.h"
#include "StaffPadTimeAndPitch.h"

#include <cassert>

namespace
{
sampleCount GridDuration(const ClipInterface& clip)
{
   return sampleCount{ std::llround((clip.GetPlayEndTime() -
      clip.GetPlayStartTime()) * clip.GetRate()) };
}

// A continuous recording can span several WAVs. Borrow filter taps across
// a rollover only when the two clips occupy the same fractional sample grid.
// Do not read through a gap or across a change of playback rate.
bool Contiguous(const ClipInterface &left, const ClipInterface &right)
{
   if (!left.UsesRecorderClock() || !right.UsesRecorderClock() ||
       left.GetWidth() != right.GetWidth() || left.GetRate() != right.GetRate() ||
       left.GetPlayEndTime() != right.GetPlayStartTime() ||
       left.GetStretchRatio() != right.GetStretchRatio())
      return false;
   const auto duration = left.GetVisibleSampleCount().as_double()*left.GetStretchRatio();
   return std::abs(duration - left.RecorderGridOffset() + right.RecorderGridOffset()
      - GridDuration(left).as_double()) < .001;
}

class RecorderReader final : public TimeAndPitchInterface
{
public:
   RecorderReader(const ClipInterface &clip, double skip, PlaybackDirection direction,
      const ClipInterface *previous, const ClipInterface *next)
      : mClip(clip), mPrevious(previous && Contiguous(*previous,clip) ? previous : nullptr),
        mNext(next && Contiguous(clip,*next) ? next : nullptr), mReverse(direction == PlaybackDirection::backward),
        mCursor(std::llround(skip * clip.GetRate())), mViews(clip.GetWidth())
   {
      if (mReverse)
         mCursor = GridDuration(clip).as_long_long() - 1 - mCursor;
   }

   void GetSamples(float *const *buffers, size_t n) override
   {
      const auto frames = mClip.GetVisibleSampleCount().as_long_long();
      const auto before = mPrevious ? mPrevious->GetVisibleSampleCount().as_long_long() : 0;
      const auto after = mNext ? mNext->GetVisibleSampleCount().as_long_long() : 0;
      for (size_t i = 0; i < mClip.GetWidth(); ++i)
         mFilter.Process(buffers[i], n, mCursor, mReverse, mClip.GetStretchRatio(),
            mClip.RecorderGridOffset(), frames,
            [&](long long start, size_t length, float *data) {
               const auto end = start + static_cast<long long>(length);
               const auto copy = [&](const ClipInterface &clip, long long origin, long long count) {
                  const auto a = std::max(start, origin), b = std::min(end, origin+count);
                  if (a >= b)
                     return;
                  auto view = clip.GetSampleView(i, sampleCount{a-origin}, size_t(b-a));
                  view.Copy(data+(a-start), size_t(b-a));
                  if (&clip == &mClip)
                     mViews[i].emplace(std::move(view));
               };
               if (start < 0 && mPrevious)
                  copy(*mPrevious, -before, before);
               copy(mClip, 0, frames);
               if (end > frames && mNext)
                  copy(*mNext, frames, after);
            }, before, after);
      mCursor += (mReverse ? -1LL : 1LL) * static_cast<long long>(n);
   }
private:
   const ClipInterface &mClip;
   const ClipInterface *mPrevious, *mNext;
   const bool mReverse;
   long long mCursor;
   std::vector<std::optional<AudioSegmentSampleView>> mViews;
   RecorderSync::ClockResampler mFilter;
};

TimeAndPitchInterface::Parameters
GetStretchingParameters(const ClipInterface& clip)
{
   TimeAndPitchInterface::Parameters params;
   params.timeRatio = clip.GetStretchRatio();
   return params;
}

sampleCount
GetTotalNumSamplesToProduce(const ClipInterface& clip, double durationToDiscard)
{
   if (clip.UsesRecorderClock())
      return GridDuration(clip) - sampleCount{std::llround(durationToDiscard * clip.GetRate())};
   return sampleCount { clip.GetVisibleSampleCount().as_double() *
                           clip.GetStretchRatio() -
                        durationToDiscard * clip.GetRate() + .5 };
}
} // namespace

ClipSegment::ClipSegment(
   const ClipInterface& clip, double durationToDiscard,
   PlaybackDirection direction, const ClipInterface *previous, const ClipInterface *next)
    : mTotalNumSamplesToProduce { GetTotalNumSamplesToProduce(
         clip, durationToDiscard) }
    , mSource { clip, durationToDiscard, direction }
{
   if (clip.UsesRecorderClock())
      mStretcher = std::make_unique<RecorderReader>(clip, durationToDiscard, direction, previous, next);
   else
      mStretcher = std::make_unique<StaffPadTimeAndPitch>(
         clip.GetRate(), clip.GetWidth(), mSource, GetStretchingParameters(clip));
}

size_t ClipSegment::GetFloats(float *const *buffers, size_t numSamples)
{
   const auto numSamplesToProduce = limitSampleBufferSize(
      numSamples, mTotalNumSamplesToProduce - mTotalNumSamplesProduced);
   mStretcher->GetSamples(buffers, numSamplesToProduce);
   mTotalNumSamplesProduced += numSamplesToProduce;
   return numSamplesToProduce;
}

bool ClipSegment::Empty() const
{
   return mTotalNumSamplesProduced == mTotalNumSamplesToProduce;
}

size_t ClipSegment::GetWidth() const
{
   return mSource.GetWidth();
}
