/**********************************************************************

  Audacity: A Digital Audio Editor

  Mix.cpp

  Dominic Mazzoni
  Markus Meyer
  Vaughan Johnson

*******************************************************************//**

\class Mixer
\brief Functions for doing the mixdown of the tracks.

*//*******************************************************************/
#include "Mix.h"
#include "MixerSource.h"
#include "OfflineMixerWorkers.h"

#include <cmath>
#include "EffectStage.h"
#include "Dither.h"
#include "Resample.h"
#include "WideSampleSequence.h"
#include "float_cast.h"
#include <numeric>

namespace {
template<typename T, typename F> std::vector<T>
initVector(size_t dim1, const F &f)
{
   std::vector<T> result( dim1 );
   for (auto &row : result)
      f(row);
   return result;
}

template<typename T> std::vector<std::vector<T>>
initVector(size_t dim1, size_t dim2)
{
   return initVector<std::vector<T>>(dim1,
      [dim2](auto &row){ row.resize(dim2); });
}
}

namespace {
// Find a block size acceptable to all stages; side-effects on instances
size_t FindBufferSize(const Mixer::Inputs &inputs, const Mixer::Stages &master,
   size_t bufferSize)
{
   size_t blockSize = bufferSize;
   const auto consider = [&](const Mixer::Stages &stages) {
      for (const auto &stage : stages) {
         auto instance = stage.factory();
         if (instance)
            blockSize = std::min(blockSize, instance->SetBlockSize(blockSize));
         stage.mpFirstInstance = std::move(instance);
      }
   };
   for (const auto &input : inputs)
      consider(input.stages);
   consider(master);
   return blockSize;
}

}

bool Mixer::AllSourceEffectsInitialized() const
{
   return std::all_of(mStages.begin(), mStages.end(),
      [](const auto &stage) { return static_cast<bool>(stage); });
}

Mixer::Mixer(Inputs inputs,
   const bool mayThrow,
   const WarpOptions &warpOptions,
   const double startTime, const double stopTime,
   const unsigned numOutChannels,
   const size_t outBufferSize, const bool outInterleaved,
   double outRate, sampleFormat outFormat,
   const bool highQuality, MixerSpec *const mixerSpec,
   const bool applyTrackGains, Stages masterEffects, unsigned offlineWorkers
)  : mNumChannels{ numOutChannels }
   , mInputs{ move(inputs) }
   , mBufferSize{ FindBufferSize(mInputs, masterEffects, outBufferSize) }
   , mApplyTrackGains{ applyTrackGains }
   , mHighQuality{ highQuality }
   , mFormat{ outFormat }
   , mInterleaved{ outInterleaved }

   , mTimesAndSpeed{ std::make_shared<TimesAndSpeed>( TimesAndSpeed{
      startTime, stopTime, warpOptions.initialSpeed, startTime
   } ) }

   // PRL:  Bug2536: see other comments below for the last, padding argument
   // TODO: more-than-two-channels
   // Issue 3565 workaround:  allocate one extra buffer when applying a
   // GVerb effect stage.  It is simply discarded
   // See also issue 3854, when the number of out channels expected by the
   // plug-in is yet larger
   , mFloatBuffers{ 3, mBufferSize, 1, 1 }

   // non-interleaved
   , mTemp{ initVector<float>(mNumChannels, mBufferSize) }
   , mBuffer{ initVector<SampleBuffer>(mInterleaved ? 1 : mNumChannels,
      [format = mFormat,
         size = mBufferSize * (mInterleaved ? mNumChannels : 1)
      ](auto &buffer){ buffer.Allocate(size, format); }
   )}
   , mEffectiveFormat{ floatSample }
{
   assert(BufferSize() <= outBufferSize);
   const auto nChannelsIn =
   std::accumulate(mInputs.begin(), mInputs.end(), size_t{},
      [](auto sum, const auto &input){
         return sum + input.pSequence->NChannels(); });

   // Examine the temporary instances that were made in FindBufferSize
   // This finds a sufficient, but not necessary, condition to do dithering
   bool needsDither = std::any_of(mInputs.begin(), mInputs.end(),
      [](const Input &input){
         return std::any_of(input.stages.begin(), input.stages.end(),
            [](const MixerOptions::StageSpecification &spec){
               return spec.mpFirstInstance &&
                  spec.mpFirstInstance->NeedsDither(); } ); } );

   auto pMixerSpec = ( mixerSpec &&
      mixerSpec->GetNumChannels() == mNumChannels &&
      mixerSpec->GetNumTracks() == nChannelsIn
   ) ? mixerSpec : nullptr;

   // Reserve vectors first so we can take safe references to pushed elements
   mSources.reserve(nChannelsIn);
   const auto nStages = std::accumulate(mInputs.begin(), mInputs.end(), 0,
      [](auto sum, const auto &input){
         return sum + input.stages.size() * input.pSequence->NChannels(); });
   mSettings.reserve(nStages + masterEffects.size());
   mStageBuffers.reserve(nStages + masterEffects.size());

   const auto workerEligible = [](const auto &input) {
      return !input.stages.empty() && !input.observeStage &&
         std::all_of(input.stages.begin(), input.stages.end(),
            [](const auto &stage) { return stage.allowOfflineWorker; });
   };
   if (offlineWorkers > 1) {
      const auto count = std::min<size_t>(offlineWorkers,
         std::count_if(mInputs.begin(), mInputs.end(), workerEligible));
      if (count > 1)
         mOfflineWorkers = std::make_unique<OfflineMixerWorkers>(count);
   }

   size_t i = 0;
   for (auto &input : mInputs) {
      auto *worker = mOfflineWorkers && workerEligible(input) ? mOfflineWorkers.get() : nullptr;
      const auto &sequence = input.pSequence;
      if (!sequence) {
         assert(false);
         break;
      }
      auto increment = finally([&]{ i += sequence->NChannels(); });

      auto &source = mSources.emplace_back(sequence, BufferSize(), outRate,
         warpOptions, highQuality, mayThrow, mTimesAndSpeed,
         (pMixerSpec ? &pMixerSpec->mMap[i] : nullptr));
      AudioGraph::Source *pDownstream = &source;
      EffectStage *lastStage = nullptr;
      bool completeChain = true;
      for (size_t index = 0; index < input.stages.size(); ++index) {
         const auto &stage = input.stages[index];
         // Make a mutable copy of stage.settings
         auto &settings = mSettings.emplace_back(stage.settings);
         // TODO: more-than-two-channels
         // Like mFloatBuffers but padding not needed for soxr
         // Allocate one extra buffer to hold dummy zero inputs
         // (Issue 3854)
         auto &stageInput = mStageBuffers.emplace_back(3, mBufferSize, 1);
         const auto &factory = [&stage]{
            // Avoid unnecessary repeated calls to the factory
            return stage.mpFirstInstance
               ? move(stage.mpFirstInstance)
               : stage.factory();
         };
         auto &pNewDownstream =
         mStages.emplace_back(EffectStage::Create(-1, sequence->NChannels(),
            *pDownstream, stageInput,
            factory, settings, outRate, std::nullopt
         ));
         if (pNewDownstream) {
            if (input.observeTime)
               pNewDownstream->SetTimeObserver(
                  [observe = input.observeTime, index](double seconds) { observe(index, seconds); });
            if (input.observeStage)
               pNewDownstream->SetOutputObserver(
                  [observer = input.observeStage, index](const auto &buffers, size_t count) {
                     observer(index, buffers, count);
                  });
            lastStage = pNewDownstream.get();
            pDownstream = lastStage;
         }
         else {
            completeChain = false;
            // Just omit the failed stage from rendering
            // TODO propagate the error?
            mStageBuffers.pop_back();
            mSettings.pop_back();
         }
      }
      if (completeChain && lastStage && input.observeCompletedChain) {
         auto observer = input.observeCompletedChain;
         if (worker)
            lastStage->SetOutputObserver([worker, observer](const auto &data, size_t count) {
               worker->OnOwner([&] { observer(data, count); });
            });
         else
            lastStage->SetOutputObserver(observer);
      }
      if (worker) {
         source.SetOfflineWorkers(worker);
         mWorkerSources.push_back(mDecoratedSources.size());
      }
      mDecoratedSources.push_back({source, *pDownstream,
         worker ? std::make_unique<Buffers>(3, mBufferSize, 1, 1) : nullptr, {}});
   }

   AudioGraph::Source *master = this;
   for (const auto &stage : masterEffects) {
      auto &settings = mSettings.emplace_back(stage.settings);
      auto &input = mStageBuffers.emplace_back(std::max(3u, mNumChannels + 1),
         mBufferSize, 1);
      auto factory = [&stage] {
         return stage.mpFirstInstance ? std::move(stage.mpFirstInstance) : stage.factory();
      };
      if (stage.mpFirstInstance)
         needsDither |= stage.mpFirstInstance->NeedsDither();
      auto effect = EffectStage::Create(-1, mNumChannels, *master, input, factory,
         settings, outRate, std::nullopt);
      if (effect) {
         master = effect.get();
         mStages.push_back(std::move(effect));
      }
      else {
         mStageBuffers.pop_back();
         mSettings.pop_back();
      }
   }
   if (master != this) {
      mMasterOutput = master;
      mMasterBuffer.emplace(std::max(3u, mNumChannels + 1), mBufferSize, 1);
   }

   // Decide once at construction time
   std::tie(mNeedsDither, mEffectiveFormat) = NeedsDither(needsDither, outRate);
}

Mixer::~Mixer() = default;

size_t Mixer::OfflineWorkerCount() const
{
   return mOfflineWorkers ? mOfflineWorkers->Size() : 1;
}

std::pair<bool, sampleFormat>
Mixer::NeedsDither(bool needsDither, double rate) const
{
   // This will accumulate the widest effective format of any input
   // clip
   auto widestEffectiveFormat = narrowestSampleFormat;

   // needsDither may already be given as true.
   // There are many other possible disqualifiers for the avoidance of dither.
   if (std::any_of(mSources.begin(), mSources.end(),
      std::mem_fn(&MixerSource::VariableRates))
   )
      // We will call MixVariableRates(), so we need nontrivial resampling
      needsDither = true;

   for (const auto &input : mInputs) {
      auto &pSequence = input.pSequence;
      if (!pSequence)
         continue;
      auto &sequence = *pSequence;
      if (sequence.GetRate() != rate)
         // Also leads to MixVariableRates(), needs nontrivial resampling
         needsDither = true;
      if (mApplyTrackGains) {
         std::array<float, 4> stereo{};
         if (sequence.GetStereoMixGains(stereo))
            needsDither = true;
         /// TODO: more-than-two-channels
         for (auto c : {0, 1}) {
            const auto gain = sequence.GetChannelGain(c);
            if (!(gain == 0.0 || gain == 1.0))
               // Fractional gain may be applied even in MixSameRate
               needsDither = true;
         }
      }

      // Examine all tracks.  (This ignores the time bounds for the mixer.
      // If it did not, we might avoid dither in more cases.  But if we fix
      // that, remember that some mixers change their time bounds after
      // construction, as when scrubbing.)
      if (!sequence.HasTrivialEnvelope())
         // Varying or non-unit gain may be applied even in MixSameRate
         needsDither = true;
      auto effectiveFormat = sequence.WidestEffectiveFormat();
      if (effectiveFormat > mFormat)
         // Real, not just nominal, precision loss would happen in at
         // least one clip
         needsDither = true;
      widestEffectiveFormat =
         std::max(widestEffectiveFormat, effectiveFormat);
   }

   if (needsDither)
      // Results will be dithered to width mFormat
      return { true, mFormat };
   else {
      // Results will not be dithered
      assert(widestEffectiveFormat <= mFormat);
      return { false, widestEffectiveFormat };
   }
}

void Mixer::Clear()
{
   for (auto &buffer: mTemp)
      std::fill(buffer.begin(), buffer.end(), 0);
}

static void MixBuffers(unsigned numChannels,
   const unsigned char *channelFlags, const float *gains,
   const float &src, std::vector<std::vector<float>> &dests, int len)
{
   const auto pSrc = &src;
   for (unsigned int c = 0; c < numChannels; c++) {
      if (!channelFlags[c])
         continue;
      float *dest = dests[c].data();
      float gain = gains[c];
      for (int j = 0; j < len; ++j)
         *dest++ += pSrc[j] * gain;   // the actual mixing process
   }
}

#define stackAllocate(T, count) static_cast<T*>(alloca(count * sizeof(T)))

std::optional<size_t> Mixer::MixInputs(const size_t maxToProcess)
{
   assert(maxToProcess <= BufferSize());

   // MB: this is wrong! mT represented warped time, and mTime is too inaccurate to use
   // it here. It's also unnecessary I think.
   //if (mT >= mT1)
   //   return 0;

   size_t maxOut = 0;
   const auto channelFlags = stackAllocate(unsigned char, mNumChannels);
   const auto gains = stackAllocate(float, mNumChannels);
   if (!mApplyTrackGains)
      std::fill(gains, gains + mNumChannels, 1.0f);

   // Decides which output buffers an input channel accumulates into
   auto findChannelFlags = [&channelFlags, numChannels = mNumChannels]
   (const bool *map, const WideSampleSequence &sequence, size_t iChannel){
      const auto end = channelFlags + numChannels;
      std::fill(channelFlags, end, 0);
      if (map)
         // ignore left and right when downmixing is customized
         std::copy(map, map + numChannels, channelFlags);
      else if (IsMono(sequence))
         std::fill(channelFlags, end, 1);
      else if (iChannel == 0)
         channelFlags[0] = 1;
      else if (iChannel == 1) {
         if (numChannels >= 2)
            channelFlags[1] = 1;
         else
            channelFlags[0] = 1;
      }
      return channelFlags;
   };

   auto &[mT0, mT1, _, mTime] = *mTimesAndSpeed;
   auto oldTime = mTime;
   // backwards (as possibly in scrubbing)
   const auto backwards = (mT0 > mT1);

   Clear();
   // TODO: more-than-two-channels
   auto maxChannels = std::max(2u, mFloatBuffers.Channels());

   if (mOfflineWorkers)
      mOfflineWorkers->Run(mWorkerSources.size(), [&](size_t index) {
         auto &source = mDecoratedSources[mWorkerSources[index]];
         source.workerResult = source.downstream.Acquire(*source.workerBuffer, maxToProcess);
      });

   for (auto &[upstream, downstream, workerBuffer, workerResult] : mDecoratedSources) {
      auto &buffers = workerBuffer ? *workerBuffer : mFloatBuffers;
      auto oResult = workerBuffer ? workerResult : downstream.Acquire(buffers, maxToProcess);
      // One of MixVariableRates or MixSameRate assigns into mTemp[*][*] which
      // are the sources for the CopySamples calls, and they copy into
      // mBuffer[*][*]
      if (!oResult)
         return {};
      auto result = *oResult;
      maxOut = std::max(maxOut, result);

      // Insert effect stages here!  Passing them all channels of the track

      const auto limit = std::min<size_t>(upstream.Channels(), maxChannels);
      for (size_t j = 0; j < limit; ++j) {
         const auto pFloat = (const float *)buffers.GetReadPosition(j);
         auto &sequence = upstream.GetSequence();
         std::array<float, 4> stereo{};
         if (mApplyTrackGains && mNumChannels == 2 && j < 2 &&
             !upstream.MixerSpec(j) && sequence.GetStereoMixGains(stereo)) {
            for (size_t c = 0; c < 2; ++c) {
               gains[c] = stereo[c * 2 + j];
               channelFlags[c] = gains[c] != 0.0f;
            }
            MixBuffers(2, channelFlags, gains, *pFloat, mTemp, result);
            continue;
         }
         if (mApplyTrackGains) {
            for (size_t c = 0; c < mNumChannels; ++c) {
               if (mNumChannels > 1)
                  gains[c] = sequence.GetChannelGain(c);
               else
                  gains[c] = sequence.GetChannelGain(j);
            }
         }
         const auto flags =
            findChannelFlags(upstream.MixerSpec(j), sequence, j);
         MixBuffers(mNumChannels, flags, gains, *pFloat, mTemp, result);
      }

      downstream.Release();
      buffers.Advance(result);
      buffers.Rotate();
   }

   if (backwards)
      mTime = std::clamp(mTime, mT1, oldTime);
   else
      mTime = std::clamp(mTime, oldTime, mT1);

   return maxOut;
}

bool Mixer::AcceptsBuffers(const Buffers &buffers) const
{
   return buffers.Channels() >= mNumChannels && AcceptsBlockSize(buffers.BlockSize());
}

bool Mixer::AcceptsBlockSize(size_t size) const
{
   return size <= BufferSize();
}

std::optional<size_t> Mixer::Acquire(Buffers &data, size_t bound)
{
   const auto count = MixInputs(bound);
   if (!count)
      return {};
   for (size_t channel = 0; channel < mNumChannels; ++channel)
      std::copy_n(mTemp[channel].data(), *count, data.Positions()[channel]);
   return count;
}

sampleCount Mixer::Remaining() const
{
   sampleCount remaining{};
   for (const auto &source : mDecoratedSources)
      remaining = std::max(remaining, source.downstream.Remaining());
   return remaining;
}

bool Mixer::Release()
{
   return true;
}

size_t Mixer::Process(const size_t maxToProcess)
{
   const auto count = mMasterOutput ? mMasterOutput->Acquire(*mMasterBuffer, maxToProcess)
                                   : MixInputs(maxToProcess);
   if (!count)
      return 0;
   const auto maxOut = *count;
   const auto dstStride = (mInterleaved ? mNumChannels : 1);
   auto ditherType = mNeedsDither
      ? (mHighQuality ? gHighQualityDither : gLowQualityDither)
      : DitherType::none;
   for (size_t c = 0; c < mNumChannels; ++c)
      CopySamples(mMasterOutput ? mMasterBuffer->GetReadPosition(c) :
                     reinterpret_cast<constSamplePtr>(mTemp[c].data()), floatSample,
         (mInterleaved
            ? mBuffer[0].ptr() + (c * SAMPLE_SIZE(mFormat))
            : mBuffer[c].ptr()
         ),
         mFormat, maxOut, ditherType,
         1, dstStride);

   if (mMasterOutput) {
      mMasterOutput->Release();
      mMasterBuffer->Rewind();
   }

   // MB: this doesn't take warping into account, replaced with code based on mSamplePos
   //mT += (maxOut / mRate);

   assert(maxOut <= maxToProcess);
   return maxOut;
}

constSamplePtr Mixer::GetBuffer()
{
   return mBuffer[0].ptr();
}

constSamplePtr Mixer::GetBuffer(int channel)
{
   return mBuffer[channel].ptr();
}

sampleFormat Mixer::EffectiveFormat() const
{
   return mEffectiveFormat;
}

double Mixer::MixGetCurrentTime()
{
   return mTimesAndSpeed->mTime;
}

void Mixer::Reposition(double t, bool bSkipping)
{
   const auto &[mT0, mT1, _, __] = *mTimesAndSpeed;
   auto &mTime = mTimesAndSpeed->mTime;
   mTime = t;
   const bool backwards = (mT1 < mT0);
   if (backwards)
      mTime = std::clamp(mTime, mT1, mT0);
   else
      mTime = std::clamp(mTime, mT0, mT1);

   for (auto &source : mSources)
      source.Reposition(mTime, bSkipping);
}

void Mixer::SetTimesAndSpeed(double t0, double t1, double speed, bool bSkipping)
{
   wxASSERT(std::isfinite(speed));
   auto &[mT0, mT1, mSpeed, _] = *mTimesAndSpeed;
   mT0 = t0;
   mT1 = t1;
   mSpeed = fabs(speed);
   Reposition(t0, bSkipping);
}

void Mixer::SetSpeedForKeyboardScrubbing(double speed, double startTime)
{
   wxASSERT(std::isfinite(speed));
   auto &[mT0, mT1, mSpeed, _] = *mTimesAndSpeed;

   // Check if the direction has changed
   if ((speed > 0.0 && mT1 < mT0) || (speed < 0.0 && mT1 > mT0)) {
      // It's safe to use 0 and std::numeric_limits<double>::max(),
      // because Mixer::MixVariableRates() doesn't sample past the start
      // or end of the audio in a track.
      if (speed > 0.0 && mT1 < mT0) {
         mT0 = 0;
         mT1 = std::numeric_limits<double>::max();
      }
      else {
         mT0 = std::numeric_limits<double>::max();
         mT1 = 0;
      }

      Reposition(startTime, true);
   }

   mSpeed = fabs(speed);
}
