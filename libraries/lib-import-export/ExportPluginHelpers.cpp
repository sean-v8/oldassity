/**********************************************************************

  Audacity: A Digital Audio Editor

  ExportPluginHelpers.cpp
 
  Dominic Mazzoni

  Vitaly Sverchinsky split from ExportPlugin.h

**********************************************************************/

#include "ExportPluginHelpers.h"
#include "Track.h"
#include "Mix.h"
#include "WaveTrack.h"
#include "MixAndRender.h"
#include "ExportUtils.h"
#include "ExportPlugin.h"
#include "StretchingSequence.h"

const ExportPluginHelpers::PreparedInputScope *&ExportPluginHelpers::PreparedInputScope::Current() noexcept
{
   static thread_local const PreparedInputScope *slot{};
   return slot;
}

ExportPluginHelpers::PreparedInputScope::PreparedInputScope(
   const TrackList &tracks, const PreparedInput &input, double start, double end, double rate)
   : mTracks{tracks}, mInput{input}, mStart{start}, mEnd{end}, mRate{rate}, mPrevious{Current()}
{
   Current() = this;
}

ExportPluginHelpers::PreparedInputScope::~PreparedInputScope()
{
   Current() = mPrevious;
}

//Create a mixer by computing the time warp factor
std::unique_ptr<Mixer> ExportPluginHelpers::CreateMixer(const TrackList &tracks,
         bool selectionOnly,
         double startTime, double stopTime,
         unsigned numOutChannels, size_t outBufferSize, bool outInterleaved,
         double outRate, sampleFormat outFormat,
         MixerOptions::Downmix *mixerSpec, const PreparedInput &preparedInput,
         const std::function<EffectObserver(const WaveTrack &)> &observe)
{
   Mixer::Inputs inputs;
   const auto *scope = PreparedInputScope::Current();
   const bool matchesScope = scope && &scope->mTracks == &tracks &&
      scope->mStart == startTime && scope->mEnd == stopTime && scope->mRate == outRate;
   const auto &prepare = !preparedInput && matchesScope ? scope->mInput : preparedInput;

   for (auto pTrack: ExportUtils::FindExportWaveTracks(tracks, selectionOnly)) {
      auto stages = GetEffectStages(*pTrack);
      size_t processed{};
      const auto *prepared = prepare && !stages.empty()
         ? prepare(*pTrack, processed) : nullptr;
      const auto &audio = prepared && processed <= stages.size() ? *prepared : *pTrack;
      if (&audio != pTrack)
         stages = Mixer::Stages(stages.begin() + processed, stages.end());
      inputs.emplace_back(
         StretchingSequence::Create(audio, audio.GetClipInterfaces()), std::move(stages));
      if (observe && !inputs.back().stages.empty())
         inputs.back().observeCompletedChain = observe(*pTrack);
   }
   auto master = !mixerSpec && numOutChannels <= 2 && tracks.GetOwner()
      ? GetMasterEffectStages(*tracks.GetOwner()) : Mixer::Stages{};
   // MB: the stop time should not be warped, this was a bug.
   return std::make_unique<Mixer>(move(inputs),
                  // Throw, to stop exporting, if read fails:
                  true,
                  Mixer::WarpOptions{ tracks.GetOwner() },
                  startTime, stopTime,
                  numOutChannels, outBufferSize, outInterleaved,
                  outRate, outFormat,
                  true, mixerSpec, true, std::move(master));
}

namespace
{
   double EvalExportProgress(Mixer &mixer, double t0, double t1)
   {
      const auto duration = t1 - t0;
      if(duration > 0)
         return std::clamp(mixer.MixGetCurrentTime() - t0, .0, duration) / duration;
      return .0;
   }
}

ExportResult ExportPluginHelpers::UpdateProgress(ExportProcessorDelegate& delegate, Mixer &mixer, double t0, double t1)
{
   delegate.OnProgress(EvalExportProgress(mixer, t0, t1));
   if(delegate.IsStopped())
      return ExportResult::Stopped;
   if(delegate.IsCancelled())
      return ExportResult::Cancelled;
   return ExportResult::Success;
}

