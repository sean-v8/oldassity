/**********************************************************************

Audacity: A Digital Audio Editor

MixAndRender.cpp

Paul Licameli split from Mix.cpp

**********************************************************************/

#include "MixAndRender.h"

#include "BasicUI.h"
#include "Mix.h"
#include "RealtimeEffectList.h"
#include "StretchingSequence.h"
#include "WaveTrack.h"
#include "WaveClip.h"
#include "SampleBlock.h"
#include "Sequence.h"

#include <cmath>

#include <algorithm>
#include <limits>

using WaveTrackConstArray = std::vector < std::shared_ptr < const WaveTrack > >;

namespace {
MixRenderJob::Meter (*meterFactory)(double, size_t){};
}

void MixRenderJob::SetMeterFactory(Meter (*factory)(double, size_t))
{
   meterFactory = factory;
}

//TODO-MB: wouldn't it make more sense to DELETE the time track after 'mix and render'?
std::unique_ptr<MixRenderJob> MixRenderJob::Begin(
   const TrackIterRange<const WaveTrack> &trackRange,
   const Mixer::WarpOptions &warpOptions, const wxString &newTrackName,
   WaveTrackFactory &trackFactory, double rate, sampleFormat format,
   double startTime, double endTime, bool effectsEnabled,
   const std::function<Checkpoint(const WaveTrack &)> &checkpointFor,
   const std::function<Observer(const WaveTrack &)> &observerFor, unsigned offlineWorkers,
   const std::function<bool(const WaveTrack &, size_t)> &allowWorkerForRow)
{
   if (trackRange.empty())
      return {};

   // This function was formerly known as "Quick Mix".
   bool mono = false;   /* flag if output can be mono without losing anything*/
   bool oneinput = false;  /* flag set to true if there is only one input track
                              (mono or stereo) */

   auto first = *trackRange.begin();
   assert(first); // because the range is known to be nonempty
   assert(first->IsLeader()); // precondition on trackRange

   // this only iterates tracks which are relevant to this function, i.e.
   // selected WaveTracks. The tracklist is (confusingly) the list of all
   // tracks in the project

   int numWaves = 0; /* number of wave tracks in the selection */
   int numMono = 0;  /* number of mono, centre-panned wave tracks in selection*/
   for (auto wt : trackRange) {
      numWaves += wt->NChannels();
      if (IsMono(*wt) && wt->GetPan() == 0)
         numMono++;
   }

   if (numMono == numWaves)
      mono = true;

   /* the next loop will do two things at once:
    * 1. build an array of all the wave tracks were are trying to process
    * 2. determine when the set of WaveTracks starts and ends, in case we
    *    need to work out for ourselves when to start and stop rendering.
    */

   double mixStartTime = 0.0;    /* start time of first track to start */
   bool gotstart = false;  // flag indicates we have found a start time
   double mixEndTime = 0.0;   /* end time of last track to end */
   double tstart, tend;    // start and end times for one track.

   Mixer::Inputs waveArray;

   for (auto wt : trackRange) {
      std::vector<size_t> rows;
      const bool extendEligibility = offlineWorkers > 1 && static_cast<bool>(allowWorkerForRow);
      auto stages = effectsEnabled
         ? GetEffectStages(*wt, extendEligibility ? &rows : nullptr) : Mixer::Stages{};
      if (extendEligibility)
         for (size_t index = 0; index < stages.size(); ++index)
            if (!stages[index].allowOfflineWorker)
               stages[index].allowOfflineWorker = allowWorkerForRow(*wt, rows[index]);
      const auto checkpoint = effectsEnabled && checkpointFor ? checkpointFor(*wt) : Checkpoint{};
      const auto useCheckpoint = checkpoint.audio && checkpoint.processedStages <= stages.size();
      const auto &audio = useCheckpoint ? *checkpoint.audio : *wt;
      const auto stretchingSequence =
         StretchingSequence::Create(audio, audio.GetClipInterfaces());
      waveArray.emplace_back(stretchingSequence, useCheckpoint
         ? Mixer::Stages(stages.begin() + checkpoint.processedStages, stages.end())
         : std::move(stages));
      if (observerFor && !waveArray.back().stages.empty())
         waveArray.back().observeCompletedChain = observerFor(*wt);
      tstart = wt->GetStartTime();
      tend = wt->GetEndTime();
      if (tend > mixEndTime)
         mixEndTime = tend;
      // try and get the start time. If the track is empty we will get 0,
      // which is ambiguous because it could just mean the track starts at
      // the beginning of the project, as well as empty track. The give-away
      // is that an empty track also ends at zero.

      if (tstart != tend) {
         // we don't get empty tracks here
         if (!gotstart) {
            // no previous start, use this one unconditionally
            mixStartTime = tstart;
            gotstart = true;
         } else if (tstart < mixStartTime)
            mixStartTime = tstart;  // have a start, only make it smaller
      }  // end if start and end are different
   }

   /* create the destination track (NEW track) */
   if (numWaves == (int)TrackList::NChannels(*first))
      oneinput = true;
   // only one input track (either 1 mono or one linked stereo pair)

   auto result = trackFactory.Create(mono ? 1 : 2, *first);
   auto mix = static_cast<WaveTrack*>(*result->begin());
   mix->SetPan(0);
   mix->SetStereoPan(std::nullopt);
   mix->SetGain(1.0f);
   mix->SetRate(rate);
   mix->ConvertToSampleFormat(format);
   if(!oneinput)
      mix->SetName(newTrackName);
   mix->MoveTo(mixStartTime);

   auto maxBlockLen = mix->GetIdealBlockSize();

   // If the caller didn't specify a time range, use the whole range in which
   // any input track had clips in it.
   if (startTime == endTime) {
      startTime = mixStartTime;
      endTime = mixEndTime;
   }

   auto mixer = std::make_unique<Mixer>(move(waveArray),
      // Throw to abort mix-and-render if read fails:
      true, warpOptions,
      startTime, endTime, mono ? 1 : 2, maxBlockLen, false,
      rate, format, true, nullptr, true, Mixer::Stages{}, offlineWorkers);
   auto job = std::unique_ptr<MixRenderJob>(new MixRenderJob(
      std::move(result), std::move(mixer), format, startTime, endTime));
   if (meterFactory && rate >= 8000)
      job->mMeter = meterFactory(rate, mono ? 1 : 2);
   return job;
}

MixRenderJob::MixRenderJob(TrackListHolder result, std::unique_ptr<Mixer> mixer,
   sampleFormat format, double startTime, double endTime)
   : mResult{ std::move(result) }, mMixer{ std::move(mixer) },
     mFormat{ format }, mStartTime{ startTime }, mEndTime{ endTime }
{
}

bool MixRenderJob::ProcessNext(size_t maxSamples)
{
   assert(mResult && mMixer && maxSamples > 0);
   const auto blockLen = mMixer->Process(std::min(maxSamples, mMixer->BufferSize()));
   if (blockLen == 0)
      return false;

   auto &mix = static_cast<WaveTrack &>(**mResult->begin());
   const auto channels = mix.NChannels();
   if (mMeter)
      mSamples.resize(blockLen * channels);
   for (auto channel : mix.Channels()) {
      const auto index = channel->ReallyGetChannelIndex();
      auto buffer = mMixer->GetBuffer(index);
      if (mMeter)
         SamplesToFloats(buffer, mFormat, mSamples.data() + index, blockLen, 1, channels);
      channel->AppendBuffer(buffer, mFormat, blockLen, 1,
         mMixer->EffectiveFormat());
   }
   if (mMeter) {
      for (float sample : mSamples)
         mPeak = std::max(mPeak, std::abs(double(sample)));
      mMeter(mSamples.data(), blockLen);
      mFrames += blockLen;
   }
   return true;
}

void MixRenderJob::SaveLevels(WaveTrack &mix)
{
   if (!mMeter || !mFrames || !(mPeak > 0) || !std::isfinite(mPeak))
      return;
   const auto power = mMeter(nullptr, 0);
   if (!std::isfinite(power) || power < 0)
      return;

   // Flush assigns the final sample block IDs. Check both channels before
   // publishing a shared measurement for the complete rendered clip.
   WaveClip::ImportMeasurement levels{
      0, 0, mFrames, static_cast<int>(mix.GetRate()), mPeak, power};
   for (auto channel : mix.Channels()) {
      const auto &clips = channel->GetTrack().GetClips();
      if (clips.size() != 1 || clips.front()->GetVisibleSampleCount().as_long_long() != mFrames)
         return;
      const auto &blocks = clips.front()->GetSequence(0)->GetBlockArray();
      if (blocks.empty() || blocks.front().sb->GetBlockID() <= 0)
         return;
      (channel->ReallyGetChannelIndex() ? levels.right : levels.left) =
         blocks.front().sb->GetBlockID();
   }
   for (auto channel : mix.Channels())
      channel->GetTrack().GetClips().front()->SetImportMeasurement(levels);
}

size_t MixRenderJob::OfflineWorkerCount() const
{
   return mMixer->OfflineWorkerCount();
}

double MixRenderJob::Elapsed()
{
   return mMixer->MixGetCurrentTime() - mStartTime;
}

TrackListHolder MixRenderJob::Finish()
{
   assert(mResult && mMixer);
   auto &mix = static_cast<WaveTrack &>(**mResult->begin());
   mix.Flush();
   SaveLevels(mix);
   RealtimeEffectList::Get(mix).Clear();
   mMixer.reset();
   return std::move(mResult);
}

TrackListHolder MixAndRender(const TrackIterRange<const WaveTrack> &trackRange,
   const Mixer::WarpOptions &warpOptions,
   const wxString &newTrackName,
   WaveTrackFactory *trackFactory,
   double rate, sampleFormat format,
   double startTime, double endTime,
   const std::function<BasicUI::ProgressResult(double, double)> &reportProgress)
{
   auto job = MixRenderJob::Begin(trackRange, warpOptions, newTrackName,
      *trackFactory, rate, format, startTime, endTime);
   if (!job)
      return {};

   using namespace BasicUI;
   auto updateResult = ProgressResult::Success;
   {
      auto progress = reportProgress ? nullptr :
         MakeProgress(XO("Mix and Render"), XO("Mixing and rendering tracks"));
      while (updateResult == ProgressResult::Success &&
             job->ProcessNext(std::numeric_limits<size_t>::max())) {
         const auto elapsed = job->Elapsed();
         const auto total = job->Duration();
         updateResult = reportProgress ? reportProgress(elapsed, total) :
            progress->Poll(elapsed, total);
      }
   }

   if (updateResult == ProgressResult::Cancelled ||
       updateResult == ProgressResult::Failed)
      return {};
   return job->Finish();
}

#include "RealtimeEffectList.h"
#include "RealtimeEffectState.h"

template<typename Host>
std::vector<MixerOptions::StageSpecification> GetEffectStagesFor(const Host &host, std::vector<size_t> *rows = nullptr)
{
   auto &effects = RealtimeEffectList::Get(host);
   if (!effects.IsActive())
      return {};
   std::vector<MixerOptions::StageSpecification> result;
   for (size_t i = 0, count = effects.GetStatesCount(); i < count; ++i) {
      const auto pState = effects.GetStateAt(i);
      if (!effects.IsStageEnabled(i))
         continue;
      const auto pEffect = pState->GetEffect();
      if (!pEffect)
         continue;
      const auto &settings = pState->GetSettings();
      if (!settings.has_value())
         continue;
      if (rows)
         rows->push_back(i);
      const auto *definition = dynamic_cast<const EffectDefinitionInterface *>(pEffect);
      const auto path = definition ? definition->GetPath() : wxString{};
      const bool allowWorker = path == wxT("Built-in Effect: Four Band") ||
         path == wxT("Built-in Effect: Bass and Treble") ||
         path == wxT("Built-in Effect: Noise Gate") ||
         path == wxT("Built-in Effect: Limiter") ||
         path == wxT("Built-in Effect: Preview Peak Gain") ||
         path == wxT("Built-in Effect: Invert") ||
         path == wxT("Built-in Effect: Reverb") ||
         path == wxT("Built-in Effect: Noise Reduction") ||
         path == wxT("Built-in Effect: Compressor") ||
         path == wxT("Built-in Effect: Distortion") ||
         path == wxT("Built-in Effect: Phaser") ||
         path == wxT("Built-in Effect: Wahwah");
      result.emplace_back(MixerOptions::StageSpecification{
         [pEffect]{ return pEffect->MakeInstance(); },
         settings, {}, allowWorker });
   }
   return result;
}

std::vector<MixerOptions::StageSpecification> GetEffectStages(
   const WaveTrack &track, std::vector<size_t> *rows)
{
   if (rows)
      rows->clear();
   const auto list = track.GetOwner();
   const auto *project = list ? list->GetOwner() : nullptr;
   if (project && !RealtimeEffectList::Get(*project).AreProjectEffectsEnabled())
      return {};
   return GetEffectStagesFor(track, rows);
}

std::vector<MixerOptions::StageSpecification> GetMasterEffectStages(const AudacityProject &project)
{
   if (!RealtimeEffectList::Get(project).AreProjectEffectsEnabled())
      return {};
   return GetEffectStagesFor(project);
}

/* The following registration objects need a home at a higher level to avoid
 dependency either way between WaveTrack or RealtimeEffectList, which need to
 be in different libraries that do not depend either on the other.

 WaveTrack, like AudacityProject, has a registry for attachment of serializable
 data.  RealtimeEffectList exposes an interface for serialization.  This is
 where we connect them.
 
 There is also registration for serialization of the project-wide master effect
 stack (whether or not UI makes it available).
 */
#include "Project.h"
static ProjectFileIORegistry::ObjectReaderEntry projectAccessor {
   RealtimeEffectList::XMLTag(),
   [](AudacityProject &project) { return &RealtimeEffectList::Get(project); }
};

static ProjectFileIORegistry::ObjectWriterEntry projectWriter {
[](const AudacityProject &project, XMLWriter &xmlFile){
   RealtimeEffectList::Get(project).WriteXML(xmlFile);
} };

static WaveTrackIORegistry::ObjectReaderEntry waveTrackAccessor {
   RealtimeEffectList::XMLTag(),
   [](WaveTrack &track) { return &RealtimeEffectList::Get(track); }
};

static WaveTrackIORegistry::ObjectWriterEntry waveTrackWriter {
[](const WaveTrack &track, auto &xmlFile) {
   if (track.IsLeader())
      RealtimeEffectList::Get(track).WriteXML(xmlFile);
} };
