/*  SPDX-License-Identifier: GPL-2.0-or-later */
/*!********************************************************************

  Audacity: A Digital Audio Editor

  WaveClipSegmentTest.cpp

  Matthieu Hodgkinson

**********************************************************************/
#include "ClipSegment.h"
#include "AudioContainer.h"
#include "FloatVectorClip.h"


#include <catch2/catch.hpp>

namespace
{
constexpr auto sampleRate = 3;
using FloatVectorVector = std::vector<std::vector<float>>;
} // namespace

TEST_CASE("ClipSegment")
{
   const auto direction =
      GENERATE(PlaybackDirection::forward, PlaybackDirection::backward);

   SECTION("simple test case")
   {
      const auto numChannels = GENERATE(1u, 2u);
      const auto clip =
         numChannels == 1u ?
            std::make_shared<FloatVectorClip>(
               sampleRate, FloatVectorVector { { 1.f, 2.f, 3.f } }) :
            std::make_shared<FloatVectorClip>(
               sampleRate,
               FloatVectorVector { { 1.f, 2.f, 3.f }, { -1.f, -2.f, -3.f } });
      ClipSegment sut { *clip, 0., direction };
      AudioContainer output(sampleRate, numChannels);
      REQUIRE(sut.GetFloats(output.channelPointers.data(), sampleRate) == sampleRate);
      if (numChannels == 1u)
      {
         const auto expected = direction == PlaybackDirection::forward ?
                                  std::vector<float> { 1.f, 2.f, 3.f } :
                                  std::vector<float> { 3.f, 2.f, 1.f };
         const auto asExpected = output.channelVectors[0] == expected;
         REQUIRE(asExpected);
      }
      else
      {
         const auto expected =
            direction == PlaybackDirection::forward ?
               std::vector<std::vector<float>> { { 1.f, 2.f, 3.f },
                                                 { -1.f, -2.f, -3.f } } :
               std::vector<std::vector<float>> { { 3.f, 2.f, 1.f },
                                                 { -3.f, -2.f, -1.f } };
         const auto asExpected = output.channelVectors == expected;
         REQUIRE(asExpected);
      }
   }

   SECTION("accounts for playback offset")
   {
      const auto clip = std::make_shared<FloatVectorClip>(
         sampleRate, FloatVectorVector { { 1.f, 2.f, 3.f, 4.f, 5.f } });
      const auto numSamples = clip->GetVisibleSampleCount().as_size_t(); // 5
      // Offset of two samples, in seconds.
      constexpr auto playbackOffset = 2 / static_cast<double>(sampleRate);
      ClipSegment sut { *clip, playbackOffset, direction };
      AudioContainer output(numSamples, 1u);
      REQUIRE(sut.GetFloats(output.channelPointers.data(), numSamples) == 3);
      const auto expected = direction == PlaybackDirection::forward ?
                               std::vector<float> { 3.f, 4.f, 5.f, 0.f, 0.f } :
                               std::vector<float> { 3.f, 2.f, 1.f, 0.f, 0.f };
      REQUIRE(output.channelVectors[0] == expected);
   }
}

TEST_CASE("Recorder correction keeps stereo, seeks and reverse playback on one grid")
{
   struct ClockClip final : FloatVectorClip {
      using FloatVectorClip::FloatVectorClip;
      bool UsesRecorderClock() const override { return true; }
      double RecorderGridOffset() const override { return -.23; }
   };
   constexpr int rate = 48000;
   std::vector<float> impulse(rate);
   impulse[38000] = 1;
   auto inverted = impulse;
   inverted[38000] = -1;
   ClockClip clip(rate, FloatVectorVector{impulse, inverted});
   clip.stretchRatio = .9999;
   const auto n = 47995;
   ClipSegment all(clip, 0., PlaybackDirection::forward);
   AudioContainer full(rate, 2);
   REQUIRE(all.GetFloats(full.Get(), rate) == n);
   REQUIRE(all.Empty());
   REQUIRE(full.Get()[0][37996] > .6f);
   REQUIRE(full.Get()[1][37996] == -full.Get()[0][37996]);
   for (const auto direction : {PlaybackDirection::forward, PlaybackDirection::backward}) {
      const bool forward = direction == PlaybackDirection::forward;
      const int begin = 37850;
      const int len = 400;
      const int skip = forward ? begin : n - (begin + len);
      ClipSegment part(clip, double(skip) / rate, direction);
      AudioContainer buf(len, 2);
      REQUIRE(part.GetFloats(buf.Get(), len) == len);
      for (int ch = 0; ch < 2; ++ch)
         for (int j = 0; j < len; ++j)
            REQUIRE(buf.Get()[ch][j] == full.Get()[ch][begin + (forward ? j : len-1-j)]);
   }
}

TEST_CASE("Recorder correction uses adjacent filter taps across a WAV rollover only")
{
   struct Part final : FloatVectorClip {
      using FloatVectorClip::FloatVectorClip;
      bool UsesRecorderClock() const override { return true; }
   };
   constexpr int rate = 48000;
   std::vector<float> constant(rate, 1.f);
   Part left(rate,constant,1), right(rate,constant,1);
   left.stretchRatio = right.stretchRatio = 47999./48000.;
   right.playStartTime = left.GetPlayEndTime();
   AudioContainer out(16,1);
   ClipSegment rollover(right,0.,PlaybackDirection::forward,&left);
   REQUIRE(rollover.GetFloats(out.Get(),16)==16);
   for (auto value : out.channelVectors[0])
      REQUIRE(value == Approx(1.).margin(.00001));
   right.playStartTime += .1;
   ClipSegment gap(right,0.,PlaybackDirection::forward,&left);
   REQUIRE(gap.GetFloats(out.Get(),16)==16);
   REQUIRE(out.Get()[0][0] < .99f);
}
