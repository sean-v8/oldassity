/**********************************************************************

Audacity: A Digital Audio Editor

ProjectAudioManager.cpp

Paul Licameli split from ProjectManager.cpp

**********************************************************************/


#include "ProjectAudioManager.h"
#include "RecordingEnvelope.h"
#include "TrackWaveformPreview.h"
#include "StretchingSequence.h"
#include <wx/log.h>

#include <wx/app.h>
#include <wx/frame.h>
#include <wx/choicdlg.h>
#include <wx/datetime.h>
#include <wx/numdlg.h>
#include <wx/regex.h>
#include <cstdlib>
#include <wx/statusbr.h>
#include <algorithm>
#include <numeric>

#include "AudioIO.h"
#include "BasicUI.h"
#include "CommonCommandFlags.h"
#include "DefaultPlaybackPolicy.h"
#include "DeviceManager.h"
#include "Menus.h"
#include "Meter.h"
#include "Mix.h"
#include "Project.h"
#include "ProjectAudioIO.h"
#include "ProjectFileIO.h"
#include "LinkedWav.h"
#include "Internat.h"
#include "commands/CommandContext.h"
#include "commands/CommandManager.h"
#include <wx/filefn.h>
#include <wx/file.h>
#include <wx/filename.h>
#include <chrono>
#include "AudacityException.h"
#include "FileFormats.h"
#include "ProjectFileManager.h"
#include "ProjectHistory.h"
#include "ProjectRate.h"
#include "ProjectSettings.h"
#include "ProjectStatus.h"
#include "ProjectWindows.h"
#include "ScrubState.h"
#include "TrackPanelAx.h"
#include "TransportUtilities.h"
#include "UndoManager.h"
#include "ViewInfo.h"
#include "WaveClip.h"
#include "WaveTrack.h"
#include "toolbars/ToolManager.h"
#include "toolbars/OperationsToolBar.h"
#include "tracks/ui/Scrubbing.h"
#include "tracks/ui/ChannelView.h"
#include "tracks/playabletrack/wavetrack/ui/WaveTrackControls.h"
#include "widgets/MeterPanelBase.h"
#include "OldassityMessageBox.h"


static AudacityProject::AttachedObjects::RegisteredFactory
sProjectAudioManagerKey {
   []( AudacityProject &project ) {
      return std::make_shared< ProjectAudioManager >( project );
   }
};

ProjectAudioManager &ProjectAudioManager::Get( AudacityProject &project )
{
   return project.AttachedObjects::Get< ProjectAudioManager >(
      sProjectAudioManagerKey );
}

const ProjectAudioManager &ProjectAudioManager::Get(
   const AudacityProject &project )
{
   return Get( const_cast< AudacityProject & >( project ) );
}

ProjectAudioManager::ProjectAudioManager( AudacityProject &project )
   : mProject{ project }
{
   static ProjectStatus::RegisteredStatusWidthFunction
      registerStatusWidthFunction{ StatusWidthFunction };
   mCheckpointFailureSubcription = ProjectFileIO::Get(project)
      .Subscribe(*this, &ProjectAudioManager::OnCheckpointFailure);
}

ProjectAudioManager::~ProjectAudioManager() = default;

static TranslatableString FormatRate( int rate )
{
   if (rate > 0) {
      return XO("Actual Rate: %d").Format( rate );
   }
   else
      // clear the status field
      return {};
}

auto ProjectAudioManager::StatusWidthFunction(
   const AudacityProject &project, StatusBarField field )
   -> ProjectStatus::StatusWidthResult
{
   if ( field == rateStatusBarField ) {
      auto &audioManager = ProjectAudioManager::Get( project );
      int rate = audioManager.mDisplayedRate;
      return {
         { { FormatRate( rate ) } },
         50
      };
   }
   return {};
}

namespace {
// The implementation is general enough to allow backwards play too
class CutPreviewPlaybackPolicy final : public PlaybackPolicy {
public:
   CutPreviewPlaybackPolicy(
      double gapLeft, //!< Lower bound track time of of elision
      double gapLength //!< Non-negative track duration
   );
   ~CutPreviewPlaybackPolicy() override;

   void Initialize(PlaybackSchedule &schedule, double rate) override;

   bool Done(PlaybackSchedule &schedule, unsigned long) override;

   double OffsetSequenceTime( PlaybackSchedule &schedule, double offset ) override;

   PlaybackSlice GetPlaybackSlice(
      PlaybackSchedule &schedule, size_t available) override;

   std::pair<double, double> AdvancedTrackTime( PlaybackSchedule &schedule,
      double trackTime, size_t nSamples) override;

   bool RepositionPlayback(
      PlaybackSchedule &schedule, const Mixers &playbackMixers,
      size_t frames, size_t available) override;

private:
   double GapStart() const
   { return mReversed ? mGapLeft + mGapLength : mGapLeft; }
   double GapEnd() const
   { return mReversed ? mGapLeft : mGapLeft + mGapLength; }
   bool AtOrBefore(double trackTime1, double trackTime2) const
   { return mReversed ? trackTime1 >= trackTime2 : trackTime1 <= trackTime2; }

   //! Fixed at construction time; these are a track time and duration
   const double mGapLeft, mGapLength;

   //! Starting and ending track times set in Initialize()
   double mStart = 0, mEnd = 0;

   // Non-negative real time durations
   double mDuration1 = 0, mDuration2 = 0;
   double mInitDuration1 = 0, mInitDuration2 = 0;

   bool mDiscontinuity{ false };
   bool mReversed{ false };
};

CutPreviewPlaybackPolicy::CutPreviewPlaybackPolicy(
   double gapLeft, double gapLength)
: mGapLeft{ gapLeft }, mGapLength{ gapLength }
{
   wxASSERT(gapLength >= 0.0);
}

CutPreviewPlaybackPolicy::~CutPreviewPlaybackPolicy() = default;

void CutPreviewPlaybackPolicy::Initialize(
   PlaybackSchedule &schedule, double rate)
{
   PlaybackPolicy::Initialize(schedule, rate);

   // Examine mT0 and mT1 in the schedule only now; ignore changes during play
   double left = mStart = schedule.mT0;
   double right = mEnd = schedule.mT1;
   mReversed = left > right;
   if (mReversed)
      std::swap(left, right);

   if (left < mGapLeft)
      mDuration1 = schedule.ComputeWarpedLength(left, mGapLeft);
   const auto gapEnd = mGapLeft + mGapLength;
   if (gapEnd < right)
      mDuration2 = schedule.ComputeWarpedLength(gapEnd, right);
   if (mReversed)
      std::swap(mDuration1, mDuration2);
   if (sampleCount(mDuration2 * rate) == 0)
      mDuration2 = mDuration1, mDuration1 = 0;
   mInitDuration1 = mDuration1;
   mInitDuration2 = mDuration2;
}

bool CutPreviewPlaybackPolicy::Done(PlaybackSchedule &schedule, unsigned long)
{
   //! Called in the PortAudio thread
   auto diff = schedule.GetSequenceTime() - mEnd;
   if (mReversed)
      diff *= -1;
   return sampleCount(diff * mRate) >= 0;
}

double CutPreviewPlaybackPolicy::OffsetSequenceTime(
   PlaybackSchedule &schedule, double offset )
{
   // Compute new time by applying the offset, jumping over the gap
   auto time = schedule.GetSequenceTime();
   if (offset >= 0) {
      auto space = std::clamp(mGapLeft - time, 0.0, offset);
      time += space;
      offset -= space;
      if (offset > 0)
         time = std::max(time, mGapLeft + mGapLength) + offset;
   }
   else {
      auto space = std::clamp(mGapLeft + mGapLength - time, offset, 0.0);
      time += space;
      offset -= space;
      if (offset < 0)
         time = std::min(time, mGapLeft) + offset;
   }
   time = std::clamp(time, std::min(mStart, mEnd), std::max(mStart, mEnd));

   // Reset the durations
   mDiscontinuity = false;
   mDuration1 = mInitDuration1;
   mDuration2 = mInitDuration2;
   if (AtOrBefore(time, GapStart()))
      mDuration1 = std::max(0.0,
         mDuration1 - fabs(schedule.ComputeWarpedLength(mStart, time)));
   else {
      mDuration1 = 0;
      mDuration2 = std::max(0.0,
         mDuration2 - fabs(schedule.ComputeWarpedLength(GapEnd(), time)));
   }

   return time;
}

PlaybackSlice CutPreviewPlaybackPolicy::GetPlaybackSlice(
   PlaybackSchedule &, size_t available)
{
   size_t frames = available;
   size_t toProduce = frames;
   sampleCount samples1(mDuration1 * mRate + 0.5);
   if (samples1 > 0 && samples1 < frames)
      // Shorter slice than requested, up to the discontinuity
      toProduce = frames = samples1.as_size_t();
   else if (samples1 == 0) {
      sampleCount samples2(mDuration2 * mRate + 0.5);
      if (samples2 < frames) {
         toProduce = samples2.as_size_t();
         // Produce some extra silence so that the time queue consumer can
         // satisfy its end condition
         frames = std::min(available, toProduce + TimeQueueGrainSize + 1);
      }
   }
   return { available, frames, toProduce };
}

std::pair<double, double> CutPreviewPlaybackPolicy::AdvancedTrackTime(
   PlaybackSchedule &schedule, double trackTime, size_t nSamples)
{
   auto realDuration = nSamples / mRate;
   if (mDuration1 > 0) {
      mDuration1 = std::max(0.0, mDuration1 - realDuration);
      if (sampleCount(mDuration1 * mRate) == 0) {
         mDuration1 = 0;
         mDiscontinuity = true;
         return { GapStart(), GapEnd() };
      }
   }
   else
      mDuration2 = std::max(0.0, mDuration2 - realDuration);
   if (mReversed)
      realDuration *= -1;
   const double time = schedule.SolveWarpedLength(trackTime, realDuration);

   if ( mReversed ? time <= mEnd : time >= mEnd )
      return {mEnd, std::numeric_limits<double>::infinity()};
   else
      return {time, time};
}

bool CutPreviewPlaybackPolicy::RepositionPlayback( PlaybackSchedule &,
   const Mixers &playbackMixers, size_t, size_t )
{
   if (mDiscontinuity) {
      mDiscontinuity = false;
      auto newTime = GapEnd();
      for (auto &pMixer : playbackMixers)
         pMixer->Reposition(newTime, true);
      // Tell SequenceBufferExchange that we aren't done yet
      return false;
   }
   return true;
}
}

int ProjectAudioManager::PlayPlayRegion(const SelectedRegion &selectedRegion,
                                   const AudioIOStartStreamOptions &options,
                                   PlayMode mode,
                                   bool backwards /* = false */)
{
   auto &projectAudioManager = *this;
   bool canStop = projectAudioManager.CanStopAudioStream();

   if ( !canStop )
      return -1;

   auto &pStartTime = options.pStartTime;

   bool nonWaveToo = options.playNonWaveTracks;

   // Uncomment this for laughs!
   // backwards = true;

   double t0 = selectedRegion.t0();
   double t1 = selectedRegion.t1();
   // SelectedRegion guarantees t0 <= t1, so we need another boolean argument
   // to indicate backwards play.
   const bool newDefault = (mode == PlayMode::loopedPlay);

   if (backwards)
      std::swap(t0, t1);

   projectAudioManager.SetLooping( mode == PlayMode::loopedPlay );
   projectAudioManager.SetCutting( mode == PlayMode::cutPreviewPlay );

   bool success = false;

   auto gAudioIO = AudioIO::Get();
   if (gAudioIO->IsBusy())
      return -1;

   const bool cutpreview = mode == PlayMode::cutPreviewPlay;
   if (cutpreview && t0==t1)
      return -1; /* msmeyer: makes no sense */

   AudacityProject *p = &mProject;

   auto &tracks = TrackList::Get(*p);

   mLastPlayMode = mode;

   bool hasaudio;
   if (nonWaveToo)
      hasaudio = ! tracks.Any<PlayableTrack>().empty();
   else
      hasaudio = ! tracks.Any<WaveTrack>().empty();

   double latestEnd = tracks.GetEndTime();

   if (!hasaudio)
      return -1;  // No need to continue without audio tracks

#if defined(EXPERIMENTAL_SEEK_BEHIND_CURSOR)
   double initSeek = 0.0;
#endif
   double loopOffset = 0.0;

   if (t1 == t0) {
      if (newDefault) {
         const auto &selectedRegion = ViewInfo::Get( *p ).selectedRegion;
         // play selection if there is one, otherwise
         // set start of play region to project start,
         // and loop the project from current play position.

         if ((t0 > selectedRegion.t0()) && (t0 < selectedRegion.t1())) {
            t0 = selectedRegion.t0();
            t1 = selectedRegion.t1();
         }
         else {
            // loop the entire project
            // Bug2347, loop playback from cursor position instead of project start
            loopOffset = t0 - tracks.GetStartTime();
            if (!pStartTime)
               // TODO move this reassignment elsewhere so we don't need an
               // ugly mutable member
               pStartTime.emplace(loopOffset);
            t0 = tracks.GetStartTime();
            t1 = tracks.GetEndTime();
         }
      } else {
         // move t0 to valid range
         if (t0 < 0) {
            t0 = tracks.GetStartTime();
         }
         else if (t0 > tracks.GetEndTime()) {
            t0 = tracks.GetEndTime();
         }
#if defined(EXPERIMENTAL_SEEK_BEHIND_CURSOR)
         else {
            initSeek = t0;         //AC: initSeek is where playback will 'start'
            if (!pStartTime)
               pStartTime.emplace(initSeek);
            t0 = tracks.GetStartTime();
         }
#endif
      }
      t1 = tracks.GetEndTime();
   }
   else {
      // maybe t1 < t0, with backwards scrubbing for instance
      if (backwards)
         std::swap(t0, t1);

      t0 = std::max(0.0, std::min(t0, latestEnd));
      t1 = std::max(0.0, std::min(t1, latestEnd));

      if (backwards)
         std::swap(t0, t1);
   }

   int token = -1;

   if (t1 != t0) {
      // The playback mixer can read muted tracks so their audio is
      // immediately available when mute or solo changes mid-playback.
      const auto sources = GetLinkedAudioPaths(*p);
      for (const auto &source : sources) {
         if (wxFileExists(source))
            continue;
         if (AudacityMessageBox(
                XO("Playback could not start because linked audio is missing. Locate replacement files now?"),
                XO("Missing Linked Audio"), wxYES_NO | wxYES_DEFAULT | wxICON_WARNING,
                &GetProjectFrame(*p)) == wxYES) {
            const CommandContext context{*p};
            CommandManager::Get(*p).HandleTextualCommand(
               wxT("LocateLinkedAudio"), context, AlwaysEnabledFlag, true);
         }
         return -1;
      }

      if (cutpreview) {
         const double tless = std::min(t0, t1);
         const double tgreater = std::max(t0, t1);
         double beforeLen, afterLen;
         gPrefs->Read(wxT("/AudioIO/CutPreviewBeforeLen"), &beforeLen, 2.0);
         gPrefs->Read(wxT("/AudioIO/CutPreviewAfterLen"), &afterLen, 1.0);
         double tcp0 = tless-beforeLen;
         const double diff = tgreater - tless;
         double tcp1 = tgreater+afterLen;
         if (backwards)
            std::swap(tcp0, tcp1);
         AudioIOStartStreamOptions myOptions = options;
         myOptions.policyFactory =
            [tless, diff](auto&) -> std::unique_ptr<PlaybackPolicy> {
               return std::make_unique<CutPreviewPlaybackPolicy>(tless, diff);
            };
         token = gAudioIO->StartStream(
            MakeTransportTracks(TrackList::Get(*p), false, nonWaveToo),
            tcp0, tcp1, tcp1, myOptions);
      }
      else {
         double mixerLimit = t1;
         if (newDefault) {
            mixerLimit = latestEnd;
            if (pStartTime && *pStartTime >= t1)
               t1 = latestEnd;
         }
         auto transport = MakeTransportTracks(tracks, false, nonWaveToo);
         if (mode == PlayMode::checkpointPlay && !options.envelope && !backwards) {
            // Hold the detached track list through the lifetime of the mixer.
            struct Pinned {
               TrackListHolder audio;
               std::shared_ptr<StretchingSequence> reader;
            };
            for (const auto &sequence : transport.playbackSequences) {
               auto &checkpoint = transport.checkpoints.emplace_back();
               auto *track = dynamic_cast<const WaveTrack *>(sequence->FindChannelGroup());
               if (!track)
                  continue;
               auto audio = TrackWaveformPreview::PlaybackSource(*track, t1, checkpoint.frozen);
               if (!audio)
                  continue;
               auto pin = std::make_shared<Pinned>();
               pin->audio = std::move(audio);
               const auto *rendered = *pin->audio->Any<const WaveTrack>().begin();
               pin->reader = StretchingSequence::Create(*rendered, rendered->GetClipInterfaces());
               checkpoint.source = std::shared_ptr<const PlayableSequence>(pin, pin->reader.get());
               wxLogMessage("Preview audition: %s through row %zu if device rate matches %.0f Hz",
                  track->GetName(), checkpoint.frozen.size(), track->GetRate());
            }
         }
         token = gAudioIO->StartStream(transport, t0, t1, mixerLimit, options);
      }
      if (token != 0) {
         success = true;
         ProjectAudioIO::Get(*p).SetAudioIOToken(token);
      }
      else {
         // Bug1627 (part of it):
         // infinite error spew when trying to start scrub:
         // Problem was that the error dialog yields to events,
         // causing recursion to this function in the scrub timer
         // handler!  Easy fix, just delay the user alert instead.
         auto &window = GetProjectFrame( mProject );
         window.CallAfter( [&]{
            using namespace BasicUI;
            // Show error message if stream could not be opened
            ShowErrorDialog( *ProjectFramePlacement(&mProject),
               XO("Error"),
               XO("Error opening sound device.\nTry changing the audio host, playback device and the project sample rate."),
               wxT("Error_opening_sound_device"),
               ErrorDialogOptions{ ErrorDialogType::ModalErrorReport } );
         });
      }
   }

   if (!success)
      return -1;

   return token;
}

void ProjectAudioManager::PlayCurrentRegion(bool newDefault /* = false */,
                                       bool cutpreview /* = false */)
{
   auto &projectAudioManager = *this;
   bool canStop = projectAudioManager.CanStopAudioStream();

   if ( !canStop )
      return;

   AudacityProject *p = &mProject;

   {

      const auto &playRegion = ViewInfo::Get( *p ).playRegion;

      if (newDefault)
         cutpreview = false;
      auto options = ProjectAudioIO::GetDefaultOptions(*p, newDefault);
      if (cutpreview)
         options.envelope = nullptr;
      auto mode =
         cutpreview ? PlayMode::cutPreviewPlay
         : newDefault ? PlayMode::loopedPlay
         : PlayMode::normalPlay;
      PlayPlayRegion(SelectedRegion(playRegion.GetStart(), playRegion.GetEnd()),
                     options,
                     mode);
   }
}

void ProjectAudioManager::Stop(bool stopStream /* = true*/)
{
   AudacityProject *project = &mProject;
   auto &projectAudioManager = *this;
   bool canStop = projectAudioManager.CanStopAudioStream();

   if ( !canStop )
      return;

   if(project) {
      // Let scrubbing code do some appearance change
      auto &scrubber = Scrubber::Get( *project );
      scrubber.StopScrubbing();
   }

   auto gAudioIO = AudioIO::Get();

   auto cleanup = finally( [&]{
      projectAudioManager.SetStopping( false );
   } );

   if (stopStream && gAudioIO->IsBusy()) {
      // flag that we are stopping
      projectAudioManager.SetStopping( true );
      // Allow UI to update for that
      while( wxTheApp->ProcessIdle() )
         ;
   }

   if(stopStream)
      gAudioIO->StopStream();

   projectAudioManager.SetLooping( false );
   projectAudioManager.SetCutting( false );

   #ifdef EXPERIMENTAL_AUTOMATED_INPUT_LEVEL_ADJUSTMENT
      gAudioIO->AILADisable();
   #endif

   projectAudioManager.SetPausedOff();
   //Make sure you tell gAudioIO to unpause
   gAudioIO->SetPaused( false );

   // So that we continue monitoring after playing or recording.
   // also clean the MeterQueues
   if( project ) {
      auto &projectAudioIO = ProjectAudioIO::Get( *project );
      auto meter = projectAudioIO.GetPlaybackMeter();
      if( meter ) {
         meter->Clear();
      }

      meter = projectAudioIO.GetCaptureMeter();
      if( meter ) {
         meter->Clear();
      }
   }

   // To do: eliminate this, use an event instead
   const auto toolbar = ToolManager::Get( *project ).GetToolBar(wxT("Scrub"));
   if (toolbar)
      toolbar->EnableDisableButtons();
}


WritableSampleTrackArray ProjectAudioManager::ChooseExistingRecordingTracks(
   AudacityProject &proj, bool selectedOnly, double targetRate)
{
   auto p = &proj;
   size_t recordingChannels = std::max(0, AudioIORecordChannels.Read());
   bool strictRules = (recordingChannels <= 2);

   // Iterate over all wave tracks, or over selected wave tracks only.
   // If target rate was specified, ignore all tracks with other rates.
   //
   // In the usual cases of one or two recording channels, seek a first-fit
   // unbroken sub-sequence for which the total number of channels matches the
   // required number exactly.  Never drop inputs or fill only some channels
   // of a track.
   //
   // In case of more than two recording channels, choose tracks only among the
   // selected.  Simply take the earliest wave tracks, until the number of
   // channels is enough.  If there are fewer channels than inputs, but at least
   // one channel, then some of the input channels will be dropped.
   //
   // Resulting tracks may be non-consecutive within the list of all tracks
   // (there may be non-wave tracks between, or non-selected tracks when
   // considering selected tracks only.)

   if (!strictRules && !selectedOnly)
      return {};

   auto &trackList = TrackList::Get(*p);
   WritableSampleTrackArray candidates;
   std::vector<unsigned> channelCounts;
   size_t totalChannels = 0;
   const auto range = trackList.Any<WaveTrack>();
   for (auto candidate : selectedOnly ? range + &Track::IsSelected : range) {
      if (targetRate != RATE_NOT_SELECTED && candidate->GetRate() != targetRate)
         continue;

      // count channels in this track
      const auto nChannels = candidate->NChannels();
      if (strictRules && nChannels > recordingChannels) {
         // The recording would under-fill this track's channels
         // Can't use any partial accumulated results
         // either.  Keep looking.
         candidates.clear();
         channelCounts.clear();
         totalChannels = 0;
         continue;
      }
      else {
         // Might use this but may have to discard some of the accumulated
         while(strictRules &&
               nChannels + totalChannels > recordingChannels) {
            candidates.erase(candidates.begin());
            auto nOldChannels = channelCounts[0];
            assert(nOldChannels > 0);
            channelCounts.erase(channelCounts.begin());
            totalChannels -= nOldChannels;
         }
         candidates.push_back(candidate->SharedPointer<WaveTrack>());
         channelCounts.push_back(nChannels);
         totalChannels += nChannels;
         if (totalChannels >= recordingChannels)
            // Done!
            return candidates;
      }
   }

   if (!strictRules && !candidates.empty())
      // good enough
      return candidates;

   // If the loop didn't exit early, we could not find enough channels
   return {};
}

namespace {
int AvailableRecordingInputs()
{
   const auto host = AudioIOHost.Read();
   const auto name = AudioIORecordingDevice.Read();
   const auto source = AudioIORecordingSource.Read();
   for (const auto &device : DeviceManager::Instance()->GetInputDeviceMaps())
      if (device.hostString == host && device.deviceString == name &&
          device.sourceString == source && device.numChannels > 0)
         return std::min(256, static_cast<int>(device.numChannels));
   return std::clamp(AudioIORecordChannels.Read(), 1, 256);
}

std::vector<WaveTrack *> RecordingInputTracks(AudacityProject &project, int count)
{
   std::vector<WaveTrack *> tracks(count);
   for (auto *track : TrackList::Get(project).Any<WaveTrack>()) {
      const auto input = std::abs(track->GetRecordingInput());
      if (!input)
         continue;
      if (input > count || track->NChannels() != 1 || tracks[input - 1]) {
         AudacityMessageBox(XO("Recording inputs must have unique mono tracks within the configured channel count."),
            XO("Recording Inputs"));
         return {};
      }
      tracks[input - 1] = track;
   }
   return tracks;
}
}

bool ProjectAudioManager::HasRecordingInputs() const
{
   const auto tracks = TrackList::Get(mProject).Any<WaveTrack>();
   return std::any_of(tracks.begin(), tracks.end(),
      [](const WaveTrack *track) { return track->GetRecordingInput() != 0; });
}

bool ProjectAudioManager::IsTransportRecordArmed() const
{
   return mTransportRecordArmed && HasRecordingInputs();
}

void ProjectAudioManager::ToggleTransportRecordArm()
{
   if (HasRecordingInputs() && !AudioIO::Get()->IsBusy())
      mTransportRecordArmed = !mTransportRecordArmed;
}

bool ProjectAudioManager::SetupRecordingProject()
{
   auto *audio = AudioIO::Get();
   auto &tracks = TrackList::Get(mProject);
   if (!audio || audio->IsBusy() || !tracks.empty())
      return false;

   DeviceManager::Instance()->Rescan();
   const auto devices = DeviceManager::Instance()->GetInputDeviceMaps();
   std::vector<DeviceSourceMap> inputs;
   wxArrayString choices;
   const auto currentHost = AudioIOHost.Read();
   const auto currentDevice = AudioIORecordingDevice.Read();
   const auto currentSource = AudioIORecordingSource.Read();
   wxString lastPhysical;
   gPrefs->Read(wxT("/AudioIO/RecordingProjectLastPhysical"), &lastPhysical, wxString{});

   // PortAudio's ALSA hardware names end in (hw:card,device).
   // Strip the volatile card number from the remembered identity.
   const wxRegEx hardwarePattern(wxT(" \\(hw:([0-9]+),([0-9]+)\\)$"));
   const auto physicalIdentity = [&](const DeviceSourceMap &device) {
      if (device.hostString != wxT("ALSA") ||
          !hardwarePattern.Matches(device.deviceString))
         return wxString{};
      return device.deviceString.Left(device.deviceString.length() -
         hardwarePattern.GetMatch(device.deviceString, 0).length())
         + wxT("|") + hardwarePattern.GetMatch(device.deviceString, 2)
         + wxT("|") + device.sourceString;
   };
   const auto priority = [&](const DeviceSourceMap &device) {
      const auto identity = physicalIdentity(device);
      if (identity.empty())
         return 0;
      const bool remembered = identity == lastPhysical;
      const auto card = hardwarePattern.GetMatch(device.deviceString, 1);
      const bool usb = wxFileExists(wxT("/proc/asound/card") + card + wxT("/usbid"));
      return usb ? (remembered ? 4 : 3) : (remembered ? 2 : 1);
   };
   const auto current = [&](const DeviceSourceMap &device) {
      return device.hostString == currentHost &&
         device.deviceString == currentDevice && device.sourceString == currentSource;
   };
   for (const auto &device : devices)
      if (device.numChannels > 0)
         inputs.push_back(device);

   std::stable_sort(inputs.begin(), inputs.end(), [&](const auto &a, const auto &b) {
      const auto pa = priority(a), pb = priority(b);
      if (pa != pb)
         return pa > pb;
      if (pa == 0 && current(a) != current(b))
         return current(a);
      if (a.numChannels != b.numChannels)
         return a.numChannels > b.numChannels;
      return current(a) && !current(b);
   });
   for (const auto &device : inputs)
      choices.Add(XO("%s · %s · %d inputs")
         .Format(device.hostString, MakeDeviceSourceString(&device), device.numChannels)
         .Translation());
   if (choices.empty()) {
      AudacityMessageBox(XO("No recording input device was found."));
      return false;
   }

   auto &io = ProjectFileIO::Get(mProject);
   const auto space = io.GetFreeDiskSpace();
   auto details = XO("Confirm the recording interface. All its inputs will be armed.\n\nProject: %s\nProject sample rate: %d Hz")
      .Format(io.GetFileName(), static_cast<int>(ProjectRate::Get(mProject).GetRate())).Translation();
   if (space.GetValue() >= 0)
      details += wxT("\n") + XO("Available space: %s").Format(Internat::FormatSize(space)).Translation();
   wxSingleChoiceDialog dialog(&GetProjectFrame(mProject), details,
      XO("Recording Project Setup").Translation(), choices);
   dialog.SetSelection(0);
   if (dialog.ShowModal() != wxID_OK || dialog.GetSelection() < 0 ||
       audio->IsBusy() || !tracks.empty())
      return false;

   const auto &device = inputs[dialog.GetSelection()];
   const auto count = std::min(256, device.numChannels);
   AudioIOHost.Write(device.hostString);
   AudioIORecordingDevice.Write(device.deviceString);
   AudioIORecordingSourceIndex.Write(device.sourceIndex);
   if (device.totalSources >= 1)
      AudioIORecordingSource.Write(device.sourceString);
   else
      AudioIORecordingSource.Reset();
   AudioIORecordChannels.Write(count);
   const auto identity = physicalIdentity(device);
   if (!identity.empty())
      gPrefs->Write(wxT("/AudioIO/RecordingProjectLastPhysical"), identity);
   gPrefs->Flush();
   audio->HandleDeviceChange();

   for (int input = 1; input <= count; ++input) {
      auto track = WaveTrackFactory::Get(mProject).Create();
      track->SetName(wxString::Format(wxT("%02d"), input));
      track->SetRecordingInput(input);
      tracks.Add(track);
      WaveTrackControls::SetRecordingHeight(*track);
   }
   ProjectHistory::Get(mProject).PushState(XO("Configured recording inputs"), XO("Recording Inputs"));
   return true;
}

void ProjectAudioManager::ConfigureRecordingInputs()
{
   const auto available = AvailableRecordingInputs();
   auto tracks = RecordingInputTracks(mProject, available);
   if (tracks.empty())
      return;
   while (!tracks.empty() && !tracks.back())
      tracks.pop_back();
   auto &parent = GetProjectFrame(mProject);
   if (tracks.empty()) {
      const auto count = wxGetNumberFromUser(
         XO("Create one mono track per input.").Translation(),
         XO("Number of inputs").Translation(), XO("Recording Inputs").Translation(),
         available, 1, available, &parent);
      if (count < 1)
         return;
      tracks.resize(count);
   }
   const auto count = static_cast<int>(tracks.size());
   wxArrayString labels;
   wxArrayInt checked;
   for (int index = 0; index < count; ++index) {
      const auto *track = tracks[index];
      const auto label = XO("Input %02d").Format(index + 1).Translation();
      labels.Add(track ? label + wxT("   ") + track->GetName() : label);
      if (!track || track->GetRecordingInput() > 0)
         checked.Add(index);
   }
   wxMultiChoiceDialog dialog(&parent,
      XO("Check the inputs to arm for recording.").Translation(),
      XO("Recording Inputs").Translation(), labels);
   dialog.SetSelections(checked);
   if (dialog.ShowModal() != wxID_OK)
      return;

   const auto armed = dialog.GetSelections();
   auto &trackList = TrackList::Get(mProject);
   bool changed = false;
   for (int index = 0; index < count; ++index) {
      auto *track = tracks[index];
      if (!track) {
         auto created = WaveTrackFactory::Get(mProject).Create();
         created->SetName(wxString::Format(wxT("%02d"), index + 1));
         track = trackList.Add(created);
         WaveTrackControls::SetRecordingHeight(*track);
      }
      const auto input = armed.Index(index) == wxNOT_FOUND ? -index - 1 : index + 1;
      if (track->GetRecordingInput() != input) {
         track->SetRecordingInput(input);
         changed = true;
      }
   }
   if (changed)
      ProjectHistory::Get(mProject).PushState(XO("Configured recording inputs"), XO("Recording Inputs"));
}

/*! @excsafety{Strong} -- For state of current project's tracks */
void ProjectAudioManager::OnRecord(bool altAppearance)
{
   bool bPreferNewTrack;
   gPrefs->Read("/GUI/PreferNewTrackRecord", &bPreferNewTrack, false);
   const bool appendRecord = (altAppearance == bPreferNewTrack);

   // Code from CommandHandler start...
   AudacityProject *p = &mProject;

   if (p) {
      const auto &selectedRegion = ViewInfo::Get( *p ).selectedRegion;
      double t0 = selectedRegion.t0();
      double t1 = selectedRegion.t1();
      // When no time selection, recording duration is 'unlimited'.
      if (t1 == t0)
         t1 = DBL_MAX;

      auto options = ProjectAudioIO::GetDefaultOptions(*p);
      WritableSampleTrackArray existingTracks;

      const auto waveTracks = TrackList::Get(*p).Any<WaveTrack>();
      const bool useArmedInputs = !altAppearance && HasRecordingInputs();
      if (useArmedInputs) {
         auto inputs = RecordingInputTracks(*p, AvailableRecordingInputs());
         if (inputs.empty())
            return;
         while (!inputs.empty() && !inputs.back())
            inputs.pop_back();
         const auto count = static_cast<int>(inputs.size());
         TransportSequences transport;
         transport.captureInputMask.resize(count);
         double start = 0.0;
         for (int index = 0; index < count; ++index) {
            auto *track = inputs[index];
            if (!track || track->GetRecordingInput() < 0)
               continue;
            if (!transport.captureSequences.empty()) {
               const auto &first = *transport.captureSequences.front();
               if (track->GetRate() != first.GetRate() ||
                   track->GetSampleFormat() != first.GetSampleFormat()) {
                  AudacityMessageBox(XO("Armed tracks must use the same sample rate and format."),
                     XO("Recording Inputs"));
                  return;
               }
            }
            transport.captureInputMask[index] = true;
            transport.captureSequences.push_back(track->SharedPointer<WaveTrack>());
         }
         if (transport.captureSequences.empty()) {
            AudacityMessageBox(XO("Arm at least one input in Recording Inputs before recording."),
               XO("Recording Inputs"));
            return;
         }
         for (const auto *track : waveTracks)
            if (track->GetRecordingInput())
               start = std::max(start, track->GetEndTime());
         options.rate = transport.captureSequences.front()->GetRate();
         DoRecord(*p, transport, start, DBL_MAX, false, options);
         return;
      }

      // Checking the selected tracks: counting them and
      // making sure they all have the same rate
      const auto selectedTracks{ GetPropertiesOfSelected(*p) };
      const int rateOfSelected{ selectedTracks.rateOfSelected };
      const bool anySelected{ selectedTracks.anySelected };
      const bool allSameRate{ selectedTracks.allSameRate };

      if (!allSameRate) {
         AudacityMessageBox(XO("The tracks selected "
            "for recording must all have the same sampling rate"),
            XO("Mismatched Sampling Rates"),
            wxICON_ERROR | wxCENTRE);

         return;
      }

      if (appendRecord) {
         // Try to find wave tracks to record into.  (If any are selected,
         // try to choose only from them; else if wave tracks exist, may record into any.)
         existingTracks = ChooseExistingRecordingTracks(*p, true, rateOfSelected);
         if (!existingTracks.empty())
            t0 = std::max(t0,
               TrackList::Get(*p).Selected<const WaveTrack>()
                  .max(&Track::GetEndTime));
         else {
            if (anySelected && rateOfSelected != options.rate) {
               AudacityMessageBox(XO(
                  "Too few tracks are selected for recording at this sample rate.\n"
                  "(Oldassity requires two channels at the same sample rate for\n"
                  "each stereo track)"),
                  XO("Too Few Compatible Tracks Selected"),
                  wxICON_ERROR | wxCENTRE);

               return;
            }

            existingTracks = ChooseExistingRecordingTracks(*p, false, options.rate);
            if (!existingTracks.empty())
            {
               const auto endTime = accumulate(
                  existingTracks.begin(), existingTracks.end(),
                  std::numeric_limits<double>::lowest(),
                  [](double acc, auto &pTrack) {
                     return std::max(acc, pTrack->GetEndTime());
                  }
               );

               //If there is a suitable track, then adjust t0 so
               //that recording not starts before the end of that track
               t0 = std::max(t0, endTime);
            }
            // If suitable tracks still not found, will record into NEW ones,
            // starting with t0
         }

         // Whether we decided on NEW tracks or not:
         if (t1 <= selectedRegion.t0() && selectedRegion.t1() > selectedRegion.t0()) {
            t1 = selectedRegion.t1();   // record within the selection
         }
         else {
            t1 = DBL_MAX;        // record for a long, long time
         }
      }

      TransportSequences transportTracks;
      if (UseDuplex()) {
         // Remove recording tracks from the list of tracks for duplex ("overdub")
         // playback.
         /* TODO: set up stereo tracks if that is how the user has set up
          * their preferences, and choose sample format based on prefs */
         transportTracks =
            MakeTransportTracks(TrackList::Get( *p ), false, true);
         for (const auto &wt : existingTracks) {
            auto end = transportTracks.playbackSequences.end();
            auto it = std::find_if(
               transportTracks.playbackSequences.begin(), end,
               [&wt](const auto& playbackSequence) {
                  return playbackSequence->FindChannelGroup() ==
                         wt->FindChannelGroup();
               });
            if (it != end)
               transportTracks.playbackSequences.erase(it);
         }
      }

      std::copy(existingTracks.begin(), existingTracks.end(),
         back_inserter(transportTracks.captureSequences));

      if (rateOfSelected != RATE_NOT_SELECTED)
         options.rate = rateOfSelected;

      DoRecord(*p, transportTracks, t0, t1, altAppearance, options);
   }
}

bool ProjectAudioManager::UseDuplex()
{
   bool duplex;
   gPrefs->Read(wxT("/AudioIO/Duplex"), &duplex,
#ifdef EXPERIMENTAL_DA
      false
#else
      true
#endif
      );
   return duplex;
}

// A separate encoder per armed input. Append runs on the disk-buffer
// worker; Flush and linking run after that worker is quiescent.
struct ProjectAudioManager::FileCapture final : RecordableSequence
{
   using Clock = std::chrono::steady_clock;

   FileCapture(std::shared_ptr<WaveTrack> track, wxString path, wxString name, double start)
      : destination(std::move(track)), filePath(std::move(path)), clipName(std::move(name)),
        startTime(start), rate(destination->GetRate())
   {
      if (!file.Create(filePath, false))
         Fail(XO("Could not create recording file %s.").Format(filePath));
      SF_INFO info{};
      info.samplerate = static_cast<int>(rate);
      info.channels = 1;
      info.format = SF_FORMAT_RF64 | SF_FORMAT_FLOAT;
      encoder.reset(sf_open_fd(file.fd(), SFM_WRITE, &info, SF_FALSE));
      if (!encoder)
         Fail(XO("Could not open the RF64 encoder for %s.").Format(filePath));
      Checkpoint();
   }

   sampleFormat GetSampleFormat() const override { return floatSample; }
   double GetRate() const override { return rate; }
   size_t NChannels() const override { return 1; }
   bool IsLeader() const override { return true; }

   void AccumulateCapturePeak(size_t channel, float peak) const override
   {
      destination->AccumulateCapturePeak(channel, peak);
   }

   bool Append(constSamplePtr buffer, sampleFormat format, size_t len,
      unsigned stride, sampleFormat, size_t) override
   {
      if (!len)
         return false;
      if (format != floatSample || stride != 1)
         Fail(XO("Unexpected recording sample format for %s.").Format(filePath));

      const auto wanted = static_cast<sf_count_t>(len);
      const auto written = sf_writef_float(encoder.get(),
         reinterpret_cast<const float *>(buffer), wanted);
      if (written > 0)
         frames += written;
      if (written != wanted)
         Fail(XO("Could not write all recording samples to %s. The file was kept.").Format(filePath));
      envelope.Append(reinterpret_cast<const float *>(buffer), len);
      if (Clock::now() - lastCheckpoint >= std::chrono::seconds{2})
         Checkpoint();
      // The audio is in the external file. No project sample block was added.
      return false;
   }

   void Flush() override
   {
      if (!encoder)
         return;
      const auto closed = encoder.close() == 0;
      const auto synced = file.Flush();
      const auto descriptorClosed = file.Close();
      finalized = closed && synced && descriptorClosed;
      if (!finalized)
         Fail(XO("Could not finish recording file %s. The file was kept.").Format(filePath));
   }

   void InsertSilence(double time, double duration) override
   {
      dropouts.emplace_back(time, duration);
   }

   std::shared_ptr<WaveTrack> destination;
   const wxString filePath, clipName;
   const double startTime, rate;
   RecordingEnvelope envelope{startTime, rate};
   sf_count_t frames{};
   bool finalized{};
   std::vector<std::pair<double, double>> dropouts;

private:
   [[noreturn]] static void Fail(const TranslatableString &message)
   {
      throw SimpleMessageBoxException{ExceptionType::BadUserAction,
         message, XO("Record to Files")};
   }

   void Checkpoint()
   {
      sf_command(encoder.get(), SFC_UPDATE_HEADER_NOW, nullptr, 0);
      sf_write_sync(encoder.get());
      if (sf_error(encoder.get()) != SF_ERR_NO_ERROR || !file.Flush())
         Fail(XO("Could not sync recording file %s. The file was kept.").Format(filePath));
      lastCheckpoint = Clock::now();
   }

   wxFile file;
   SFFile encoder; // closes before its descriptor
   Clock::time_point lastCheckpoint{};
};

bool ProjectAudioManager::DoRecord(AudacityProject &project,
   const TransportSequences &sequences,
   double t0, double t1,
   bool altAppearance,
   const AudioIOStartStreamOptions &options)
{
   auto &projectAudioManager = *this;

   CommandFlag flags = AlwaysEnabledFlag; // 0 means recalc flags.

   // NB: The call may have the side effect of changing flags.
   bool allowed = MenuManager::Get(project).TryToMakeActionAllowed(
      flags,
      AudioIONotBusyFlag() | CanStopAudioStreamFlag());

   if (!allowed)
      return false;
   // ...end of code from CommandHandler.

   auto gAudioIO = AudioIO::Get();
   if (gAudioIO->IsBusy())
      return false;

   projectAudioManager.SetAppending(!altAppearance);

   bool success = false;

   auto transportSequences = sequences;

   // Will replace any given capture tracks with temporaries
   transportSequences.captureSequences.clear();

   const auto p = &project;
   auto &trackList = TrackList::Get(project);

   bool appendRecord = !sequences.captureSequences.empty();
   const auto recordToFiles = gPrefs->ReadBool(RecordToFilesPreference, false);

   const auto takeStamp = wxDateTime::Now().Format(wxT("%y%m%d_%H%M%S"));
   auto makeNewClipName = [&](WaveTrack* track) {
      if (!sequences.captureInputMask.empty()) {
         const auto base = wxString::Format(wxT("%s_%02d"), takeStamp, track->GetRecordingInput());
         auto name = base;
         for (int collision = 2; track->FindClipByName(name); ++collision)
            name = wxString::Format(wxT("%s_%02d"), base, collision);
         return name;
      }
      for (auto i = 1; ; ++i) {
         //i18n-hint a numerical suffix added to distinguish otherwise like-named clips when new record started
         auto name = XC("%s #%d", "clip name template")
            .Format(track->GetName(), i).Translation();
         if (track->FindClipByName(name) == nullptr)
            return name;
      }
   };

   {
      if (recordToFiles) {
         if (sequences.captureInputMask.empty() || sequences.captureSequences.empty()) {
            AudacityMessageBox(XO("Use armed mono inputs to record directly to files."),
               XO("Record to Files"));
            return false;
         }
         auto &fileIO = ProjectFileIO::Get(project);
         if (fileIO.IsTemporary() && !ProjectFileManager::Get(project).SaveAs())
            return false;
         const auto directory = wxFileName(fileIO.GetFileName()).GetPath();
         if (!wxFileName::IsDirWritable(directory)) {
            AudacityMessageBox(XO("Cannot write recording files beside the project in %s.")
               .Format(directory), XO("Record to Files"));
            return false;
         }

         const auto prepare = [&] {
            std::vector<std::shared_ptr<FileCapture>> captures;
            for (const auto &sequence : sequences.captureSequences) {
               const auto track = std::dynamic_pointer_cast<WaveTrack>(sequence);
               if (!track || track->NChannels() != 1 || track->GetRecordingInput() <= 0)
                  return false;
               const auto base = wxString::Format(wxT("%s_%02d"), takeStamp, track->GetRecordingInput());
               auto name = base;
               auto path = wxFileName(directory, name, wxT("rf64")).GetFullPath();
               for (int collision = 2; wxFileExists(path) || wxDirExists(path) || track->FindClipByName(name); ++collision) {
                  name = wxString::Format(wxT("%s_%02d"), base, collision);
                  path = wxFileName(directory, name, wxT("rf64")).GetFullPath();
               }
               captures.push_back(std::make_shared<FileCapture>(track, path, name, t0));
            }
            for (const auto &capture : captures)
               transportSequences.captureSequences.push_back(capture);
            mFileCaptures = std::move(captures);
            return true;
         };
         if (!GuardedCall<bool>(prepare))
            return false;
      }
      else if (appendRecord) {
         // Append recording:
         // Pad selected/all wave tracks to make them all the same length
         for (const auto &sequence : sequences.captureSequences) {
            WaveTrack *wt{};
            if (!(wt = dynamic_cast<WaveTrack *>(sequence.get()))) {
               assert(false);
               continue;
            }
            if (!wt->IsLeader())
               continue;
            auto endTime = wt->GetEndTime();

            // If the track was chosen for recording and playback both,
            // remember the original in preroll tracks, before making the
            // pending replacement.
            const auto shared = wt->SharedPointer<WaveTrack>();
            // playbackSequences contains only leaders; prerollSequences should
            // be a subset of it.  Non-leader might not be found, but that is
            // all right.
            const auto &range = transportSequences.playbackSequences;
            bool prerollTrack = any_of(range.begin(), range.end(),
               [&](const auto &pSequence){
                  return shared.get() == pSequence->FindChannelGroup(); });
            if (prerollTrack)
               transportSequences.prerollSequences.push_back(shared);

            // A function that copies all the non-sample data between
            // wave tracks; in case the track recorded to changes scale
            // type (for instance), during the recording.
            auto updater = [](Track &d, const Track &s){
               assert(d.IsLeader());
               assert(s.IsLeader());
               assert(d.NChannels() == s.NChannels());
               auto &dst = static_cast<WaveTrack&>(d);
               auto &src = static_cast<const WaveTrack&>(s);
               dst.Reinit(src);
            };

            // Get a copy of the track to be appended, to be pushed into
            // undo history only later.
            const auto pending = static_cast<WaveTrack*>(
               trackList.RegisterPendingChangedTrack(updater, wt)
            );
            // End of current track is before or at recording start time.
            // Less than or equal, not just less than, to ensure a clip boundary.
            // when append recording.
            //const auto pending = static_cast<WaveTrack*>(newTrack);
            const auto lastClip = pending->GetRightmostClip();
            // RoundedT0 to have a new clip created when punch-and-roll
            // recording with the cursor in the second half of the space
            // between two samples
            // (https://github.com/audacity/audacity/issues/5113#issuecomment-1705154108)
            const auto recordingStart =
               std::round(t0 * pending->GetRate()) / pending->GetRate();
            const auto recordingStartsBeforeTrackEnd =
               lastClip && recordingStart < lastClip->GetPlayEndTime();
            // Recording doesn't start before the beginning of the last clip
            // - or the check for creating a new clip or not should be more
            // general than that ...
            assert(
               !recordingStartsBeforeTrackEnd ||
               lastClip->WithinPlayRegion(recordingStart));
            if (!recordingStartsBeforeTrackEnd ||
               !lastClip->StretchRatioEquals(1))
               pending->CreateWideClip(t0, makeNewClipName(pending));
            transportSequences.captureSequences
               .push_back(pending->SharedPointer<WaveTrack>());
         }
         trackList.UpdatePendingTracks();
      }

      if (transportSequences.captureSequences.empty()) {
         // recording to NEW track(s).
         bool recordingNameCustom, useTrackNumber, useDateStamp, useTimeStamp;
         wxString defaultTrackName, defaultRecordingTrackName;

         // Count the tracks.
         auto numTracks = trackList.Any<const WaveTrack>().size();

         auto recordingChannels = std::max(1, AudioIORecordChannels.Read());

         gPrefs->Read(wxT("/GUI/TrackNames/RecordingNameCustom"), &recordingNameCustom, false);
         gPrefs->Read(wxT("/GUI/TrackNames/TrackNumber"), &useTrackNumber, false);
         gPrefs->Read(wxT("/GUI/TrackNames/DateStamp"), &useDateStamp, false);
         gPrefs->Read(wxT("/GUI/TrackNames/TimeStamp"), &useTimeStamp, false);
         defaultTrackName = trackList.MakeUniqueTrackName(WaveTrack::GetDefaultAudioTrackNamePreference());
         gPrefs->Read(wxT("/GUI/TrackNames/RecodingTrackName"), &defaultRecordingTrackName, defaultTrackName);

         wxString baseTrackName = recordingNameCustom? defaultRecordingTrackName : defaultTrackName;

         auto newTracks = WaveTrackFactory::Get(*p).Create(recordingChannels);
         const auto first = *newTracks->begin();
         int trackCounter = 0;
         const auto minimizeChannelView = recordingChannels > 2 &&
            !ProjectSettings::Get(*p).GetTracksFitVerticallyZoomed();
         for (auto newTrack : newTracks->Any<WaveTrack>()) {
            // Quantize bounds to the rate of the new track.
            if (newTrack == first) {
               if (t0 < DBL_MAX)
                  t0 = newTrack->SnapToSample(t0);
               if (t1 < DBL_MAX)
                  t1 = newTrack->SnapToSample(t1);
            }

            newTrack->MoveTo(t0);
            wxString nameSuffix = wxString(wxT(""));

            if (useTrackNumber) {
               nameSuffix += wxString::Format(wxT("%d"), 1 + (int) numTracks + trackCounter++);
            }

            if (useDateStamp) {
               if (!nameSuffix.empty()) {
                  nameSuffix += wxT("_");
               }
               nameSuffix += wxDateTime::Now().FormatISODate();
            }

            if (useTimeStamp) {
               if (!nameSuffix.empty()) {
                  nameSuffix += wxT("_");
               }
               nameSuffix += wxDateTime::Now().FormatISOTime();
            }

            // ISO standard would be nice, but ":" is unsafe for file name.
            nameSuffix.Replace(wxT(":"), wxT("-"));

            if (baseTrackName.empty())
               newTrack->SetName(nameSuffix);
            else if (nameSuffix.empty())
               newTrack->SetName(baseTrackName);
            else
               newTrack->SetName(baseTrackName + wxT("_") + nameSuffix);

            //create a new clip with a proper name before recording is started
            newTrack->CreateWideClip(t0, makeNewClipName(newTrack));

            transportSequences.captureSequences.push_back(
               std::static_pointer_cast<WaveTrack>(newTrack->shared_from_this())
            );
               
            for(auto channel : newTrack->Channels())
            {
               ChannelView::Get(*channel).SetMinimized(minimizeChannelView);
            }
         }
         trackList.RegisterPendingNewTracks(std::move(*newTracks));
         // Bug 1548.  First of new tracks needs the focus.
         TrackFocus::Get(project).Set(first);
         if (!trackList.empty())
            (*trackList.rbegin())->EnsureVisible();
      }

      //Automated Input Level Adjustment Initialization
      #ifdef EXPERIMENTAL_AUTOMATED_INPUT_LEVEL_ADJUSTMENT
         gAudioIO->AILAInitialize();
      #endif

      int token =
         gAudioIO->StartStream(transportSequences, t0, t1, t1, options);

      success = (token != 0);

      if (success) {
         ProjectAudioIO::Get( *p ).SetAudioIOToken(token);
         if (auto *toolbar = OperationsToolBar::Get(project)) {
            double bytesPerSecond = 0.0;
            unsigned channels = 0;
            for (const auto &sequence : transportSequences.captureSequences) {
               channels += sequence->NChannels();
               bytesPerSecond += sequence->GetRate() * sequence->NChannels() *
                  SAMPLE_SIZE_DISK(sequence->GetSampleFormat());
            }
            toolbar->StartRecordingDisplay(bytesPerSecond, channels);
         }
      }
      else {
         CancelRecording();

         // Show error message if stream could not be opened
         auto msg = XO("Error opening recording device.\nError code: %s")
            .Format( gAudioIO->LastPaErrorString() );
         using namespace BasicUI;
         ShowErrorDialog( *ProjectFramePlacement(&mProject),
            XO("Error"), msg, wxT("Error_opening_sound_device"),
            ErrorDialogOptions{ ErrorDialogType::ModalErrorReport } );
      }
   }

   return success;
}

void ProjectAudioManager::OnPause()
{
   auto &projectAudioManager = *this;
   bool canStop = projectAudioManager.CanStopAudioStream();

   if ( !canStop ) {
      return;
   }

   bool paused = !projectAudioManager.Paused();
   TogglePaused();

   auto gAudioIO = AudioIO::Get();

#ifdef EXPERIMENTAL_SCRUBBING_SUPPORT

   auto project = &mProject;
   auto &scrubber = Scrubber::Get( *project );

   // Bug 1494 - Pausing a seek or scrub should just STOP as
   // it is confusing to be in a paused scrub state.
   bool bStopInstead = paused &&
      ScrubState::IsScrubbing() &&
      !scrubber.IsSpeedPlaying() &&
      !scrubber.IsKeyboardScrubbing();

   if (bStopInstead) {
      Stop();
      return;
   }

   if (ScrubState::IsScrubbing())
      scrubber.Pause(paused);
   else
#endif
   {
      gAudioIO->SetPaused(paused);
   }
}


void ProjectAudioManager::TogglePaused()
{
   mPaused.fetch_xor(1, std::memory_order::memory_order_relaxed);
}

void ProjectAudioManager::SetPausedOff()
{
   mPaused.store(0, std::memory_order::memory_order_relaxed);
}

bool ProjectAudioManager::Paused() const
{
   return mPaused.load(std::memory_order_relaxed) == 1;
}


void ProjectAudioManager::CancelRecording()
{
   const auto project = &mProject;
   TrackList::Get( *project ).ClearPendingTracks();
   mFileCaptures.clear();
}

void ProjectAudioManager::OnAudioIORate(int rate)
{
   auto &project = mProject;

   mDisplayedRate = rate;

   auto display = FormatRate( rate );

   ProjectStatus::Get( project ).Set( display, rateStatusBarField );
}

void ProjectAudioManager::OnAudioIOStartRecording()
{
   // Auto-save was done here before, but it is unnecessary, provided there
   // are sufficient autosaves when pushing or modifying undo states.
}

// This is called after recording has stopped and all tracks have flushed.
void ProjectAudioManager::OnAudioIOStopRecording()
{
   auto &project = mProject;
   if (auto *toolbar = OperationsToolBar::Get(project))
      toolbar->StopRecordingDisplay();
   auto &projectAudioIO = ProjectAudioIO::Get( project );
   auto &projectFileIO = ProjectFileIO::Get( project );

   // Only push state if we were capturing and not monitoring
   if (projectAudioIO.GetAudioIOToken() > 0)
   {
      auto &history = ProjectHistory::Get( project );

      if (IsTimerRecordCancelled()) {
         // discard recording
         history.RollbackState();
         // Reset timer record
         ResetTimerRecordCancelled();
      }
      else {
         // Add to history
         // We want this to have No-fail-guarantee if we get here from exception
         // handling of recording, and that means we rely on the last autosave
         // successfully committed to the database, not risking a failure
         auto flags = AudioIO::Get()->HasRecordingException()
            ? UndoPush::NOAUTOSAVE
            : UndoPush::NONE;
         history.PushState(XO("Recorded Audio"), XO("Record"), flags);

         // Now, we may add a label track to give information about
         // dropouts.  We allow failure of this.
         auto gAudioIO = AudioIO::Get();
         auto &intervals = gAudioIO->LostCaptureIntervals();
         if (intervals.size())
            Publish( RecordingDropoutEvent{ intervals } );
      }
   }
}

void ProjectAudioManager::OnAudioIONewBlocks()
{
   auto &project = mProject;
   auto &projectFileIO = ProjectFileIO::Get( project );

   wxTheApp->CallAfter( [&]{ projectFileIO.AutoSave(true); });
}

bool ProjectAudioManager::UpdateRecordingEnvelopes()
{
   for (const auto &capture : mFileCaptures)
      capture->envelope.Update();
   return !mFileCaptures.empty();
}

const RecordingEnvelope *ProjectAudioManager::FindRecordingEnvelope(const Track &track) const
{
   for (const auto &capture : mFileCaptures)
      if (capture->destination.get() == &track)
         return &capture->envelope;
   return nullptr;
}

void ProjectAudioManager::LinkRecordedFiles()
{
   auto captures = std::move(mFileCaptures);
   mFileCaptures.clear();
   bool allLinked = true;
   for (const auto &capture : captures) {
      if (!capture->frames)
         continue;
      const auto link = [&] {
         if (!capture->finalized || !capture->destination->GetOwner())
            return false;
         auto imported = ImportLinkedWav(mProject, capture->filePath, {},
            [](double) { return true; });
         if (!imported)
            return false;
         auto *source = *imported->Any<WaveTrack>().begin();
         if (!source || source->NChannels() != 1 || source->GetRate() != capture->rate ||
             source->GetClips().size() != 1 ||
             source->GetClips().front()->GetVisibleSampleCount().as_long_long() != capture->frames)
            return false;
         source->MoveTo(capture->startTime);
         for (const auto &[time, duration] : capture->dropouts)
            source->InsertSilence(time, duration);
         auto &destination = *capture->destination;
         if (!destination.IsEmpty(source->GetStartTime(), source->GetEndTime()))
            return false;
         auto clip = source->RemoveAndReturnClip(source->GetClips().front().get());
         clip->SetName(capture->clipName);
         return destination.AddClip(std::move(clip));
      };
      const auto linked = GuardedCall<bool>(link);
      allLinked = allLinked && linked;
   }

   if (!allLinked)
      AudacityMessageBox(XO("Some takes could not be linked. Their RF64 files remain beside the project."),
         XO("Record to Files"));
}

void ProjectAudioManager::OnCommitRecording()
{
   if (!mFileCaptures.empty()) {
      LinkRecordedFiles();
      return;
   }
   TrackList::Get(mProject).ApplyPendingTracks();
}

void ProjectAudioManager::OnSoundActivationThreshold()
{
   auto& project = mProject;
   auto gAudioIO = AudioIO::Get();
   if (gAudioIO && &project == gAudioIO->GetOwningProject().get())
   {
      bool canStop =  CanStopAudioStream();

      gAudioIO->SetPaused(!gAudioIO->IsPaused());

      if (canStop)
      {
         // Instead of calling ::OnPause here, we can simply do the only thing it does (i.e. toggling the pause state),
         // because scrubbing can not happen while recording
         TogglePaused();
      }
   }
}

void ProjectAudioManager::OnCheckpointFailure(ProjectFileIOMessage message)
{
   if (message == ProjectFileIOMessage::CheckpointFailure)
      Stop();
}

bool ProjectAudioManager::Playing() const
{
   auto gAudioIO = AudioIO::Get();
   return
      gAudioIO->IsBusy() &&
      CanStopAudioStream() &&
      // ... and not merely monitoring
      !gAudioIO->IsMonitoring() &&
      // ... and not punch-and-roll recording
      gAudioIO->GetNumCaptureChannels() == 0;
}

bool ProjectAudioManager::Recording() const
{
   auto gAudioIO = AudioIO::Get();
   return
      gAudioIO->IsBusy() &&
      CanStopAudioStream() &&
      gAudioIO->GetNumCaptureChannels() > 0;
}

bool ProjectAudioManager::CanStopAudioStream() const
{
   auto gAudioIO = AudioIO::Get();
   return (!gAudioIO->IsStreamActive() ||
           gAudioIO->IsMonitoring() ||
           gAudioIO->GetOwningProject().get() == &mProject );
}

const ReservedCommandFlag&
   CanStopAudioStreamFlag(){ static ReservedCommandFlag flag{
      [](const AudacityProject &project){
         auto &projectAudioManager = ProjectAudioManager::Get( project );
         bool canStop = projectAudioManager.CanStopAudioStream();
         return canStop;
      }
   }; return flag; }

//! Install an implementation in a library hook
static ProjectAudioIO::DefaultOptions::Scope sScope {
[](AudacityProject &project, bool newDefault) -> AudioIOStartStreamOptions {
   //! Invoke the library default implemantation directly bypassing the hook
   auto options = ProjectAudioIO::DefaultOptionsFactory(project, newDefault);

   //! Decorate with more info
   options.listener = ProjectAudioManager::Get(project).shared_from_this();

   bool loopEnabled = ViewInfo::Get(project).playRegion.Active();
   options.loopEnabled = loopEnabled;

   if (newDefault) {
      const double trackEndTime = TrackList::Get(project).GetEndTime();
      const double loopEndTime = ViewInfo::Get(project).playRegion.GetEnd();
      options.policyFactory = [&project, trackEndTime, loopEndTime](
         const AudioIOStartStreamOptions &options)
            -> std::unique_ptr<PlaybackPolicy>
      {
         return std::make_unique<DefaultPlaybackPolicy>( project,
            trackEndTime, loopEndTime,
            options.loopEnabled, options.variableSpeed);
      };

      // Start play from left edge of selection
      options.pStartTime.emplace(ViewInfo::Get(project).selectedRegion.t0());
   }

   return options;
} };

AudioIOStartStreamOptions
DefaultSpeedPlayOptions( AudacityProject &project )
{
   auto result = ProjectAudioIO::GetDefaultOptions( project );
   auto gAudioIO = AudioIO::Get();
   auto PlayAtSpeedRate = gAudioIO->GetBestRate(
      false,     //not capturing
      true,      //is playing
      ProjectRate::Get( project ).GetRate()  //suggested rate
   );
   result.rate = PlayAtSpeedRate;
   return result;
}

// Stop playing or recording, if paused.
void ProjectAudioManager::StopIfPaused()
{
   if( AudioIOBase::Get()->IsPaused() )
      Stop();
}

bool ProjectAudioManager::DoPlayStopSelect( bool click, bool shift )
{
   auto &project = mProject;
   auto &scrubber = Scrubber::Get( project );
   auto token = ProjectAudioIO::Get( project ).GetAudioIOToken();
   auto &viewInfo = ViewInfo::Get( project );
   auto &selection = viewInfo.selectedRegion;
   auto gAudioIO = AudioIO::Get();

   //If busy, stop playing, make sure everything is unpaused.
   if (scrubber.HasMark() ||
       gAudioIO->IsStreamActive(token)) {
      // change the selection
      auto time = gAudioIO->GetStreamTime();
      // Test WasSpeedPlaying(), not IsSpeedPlaying()
      // as we could be stopped now. Similarly WasKeyboardScrubbing().
      if (click && (scrubber.WasSpeedPlaying() || scrubber.WasKeyboardScrubbing()))
      {
         ;// don't change the selection.
      }
      else if (shift && click) {
         // Change the region selection, as if by shift-click at the play head
         auto t0 = selection.t0(), t1 = selection.t1();
         if (time < t0)
            // Grow selection
            t0 = time;
         else if (time > t1)
            // Grow selection
            t1 = time;
         else {
            // Shrink selection, changing the nearer boundary
            if (fabs(t0 - time) < fabs(t1 - time))
               t0 = time;
            else
               t1 = time;
         }
         selection.setTimes(t0, t1);
      }
      else if (click){
         // avoid a point at negative time.
         time = wxMax( time, 0 );
         // Set a point selection, as if by a click at the play head
         selection.setTimes(time, time);
      } else
         // How stop and set cursor always worked
         // -- change t0, collapsing to point only if t1 was greater
         selection.setT0(time, false);

      ProjectHistory::Get( project ).ModifyState(false);           // without bWantsAutoSave
      return true;
   }
   return false;
}

// The code for "OnPlayStopSelect" is simply the code of "OnPlayStop" and
// "OnStopSelect" merged.
void ProjectAudioManager::DoPlayStopSelect()
{
   auto gAudioIO = AudioIO::Get();
   if (DoPlayStopSelect(false, false))
      Stop();
   else if (!gAudioIO->IsBusy()) {
      //Otherwise, start playing (assuming audio I/O isn't busy)

      // Will automatically set mLastPlayMode
      PlayCurrentRegion(false);
   }
}

static RegisteredMenuItemEnabler stopIfPaused{{
   []{ return PausedFlag(); },
   []{ return AudioIONotBusyFlag(); },
   []( const AudacityProject &project ){
      return MenuManager::Get( project ).mStopIfWasPaused; },
   []( AudacityProject &project, CommandFlag ){
      if ( MenuManager::Get( project ).mStopIfWasPaused )
         ProjectAudioManager::Get( project ).StopIfPaused();
   }
}};

// GetSelectedProperties collects information about
// currently selected audio tracks
PropertiesOfSelected
GetPropertiesOfSelected(const AudacityProject &proj)
{
   double rateOfSelection{ RATE_NOT_SELECTED };

   PropertiesOfSelected result;
   result.allSameRate = true;

   const auto selectedTracks{
      TrackList::Get(proj).Selected<const WaveTrack>() };

   for (const auto & track : selectedTracks) {
      if (rateOfSelection != RATE_NOT_SELECTED &&
         track->GetRate() != rateOfSelection)
         result.allSameRate = false;
      else if (rateOfSelection == RATE_NOT_SELECTED)
         rateOfSelection = track->GetRate();
   }

   result.anySelected = !selectedTracks.empty();
   result.rateOfSelected = rateOfSelection;

   return  result;
}
