#include "TrackWaveformPreview.h"

#include "BasicUI.h"
#include "Envelope.h"
#include "MixAndRender.h"
#include "Mix.h"
#include "Project.h"
#include "RealtimeEffectList.h"
#include "StretchingSequence.h"
#include "TrackPanel.h"
#include "WaveClip.h"
#include "WaveTrack.h"
#include "XMLWriter.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <map>

namespace {
constexpr size_t levelRatio = 16;

struct PreviewCache : ClientData::Base
{
   std::map<TrackId, TrackWaveformPreview> entries;
};

const AudacityProject::AttachedObjects::RegisteredFactory cacheKey{
   [](AudacityProject &) { return std::make_unique<PreviewCache>(); }
};

wxString Signature(const WaveTrack &track)
{
   XMLStringWriter writer;
   writer.StartTag("preview");
   const auto owner = track.GetOwner();
   if (owner && owner->GetOwner())
      writer.WriteAttr("enabled", RealtimeEffectList::Get(*owner->GetOwner()).AreProjectEffectsEnabled());
   writer.WriteAttr("rate", track.GetRate(), 17);
   RealtimeEffectList::Get(track).WriteXML(writer);
   for (const auto channel : track.Channels())
      for (const auto &clip : channel->GetTrack().GetClips()) {
         writer.StartTag("clip");
         writer.WriteAttr("identity", wxString::Format("%p", static_cast<const void *>(clip.get())));
         writer.WriteAttr("revision", static_cast<long>(clip->GetAudioRevision()));
         writer.WriteAttr("start", clip->GetPlayStartTime(), 17);
         writer.WriteAttr("end", clip->GetPlayEndTime(), 17);
         writer.WriteAttr("trim", clip->GetTrimLeft(), 17);
         clip->GetEnvelope()->WriteXML(writer);
         writer.EndTag("clip");
      }
   writer.EndTag("preview");
   return writer;
}

struct ProjectPreviewCache
{
   PreviewCache *cache{};
   AudacityProject *project{};
};

ProjectPreviewCache GetCache(WaveTrack &track)
{
   auto owner = track.GetOwner();
   auto *project = owner ? owner->GetOwner() : nullptr;
   if (!project)
      return {};
   return {&project->Get<PreviewCache>(cacheKey), project};
}

using Peak = TrackWaveformPreview::Peak;
Peak EmptyPeak()
{
   return {std::numeric_limits<float>::infinity(),
      -std::numeric_limits<float>::infinity()};
}

void Include(Peak &peak, Peak other)
{
   peak.first = std::min(peak.first, other.first);
   peak.second = std::max(peak.second, other.second);
}
}

const TrackWaveformPreview *TrackWaveformPreview::Find(const WaveTrack &track)
{
   const auto owner = track.GetOwner();
   auto *project = owner ? owner->GetOwner() : nullptr;
   const auto *cache = project ? project->Find<PreviewCache>(cacheKey) : nullptr;
   if (!cache)
      return nullptr;
   const auto &entries = cache->entries;
   const auto found = entries.find(track.GetId());
   return found == entries.end() ? nullptr : &found->second;
}

bool TrackWaveformPreview::IsStale(const WaveTrack &track) const
{
   return Signature(track) != signature;
}

void TrackWaveformPreview::Clear(WaveTrack &track)
{
   const auto [cache, project] = GetCache(track);
   if (cache && cache->entries.erase(track.GetId()))
      TrackPanel::Get(*project).RefreshTrack(&track);
}

void TrackWaveformPreview::Generate(WaveTrack &track, size_t resolution)
{
   auto [cache, project] = GetCache(track);
   if (!cache || track.GetEndTime() <= track.GetStartTime())
      return;

   TrackWaveformPreview result;
   result.resolution = resolution;
   result.rate = track.GetRate();
   result.start = track.GetStartTime();
   result.end = track.GetEndTime();
   result.signature = Signature(track);
   result.channels.resize(track.NChannels());
   const auto expected = static_cast<unsigned long long>(
      std::ceil((result.end - result.start) * result.rate));
   for (auto &levels : result.channels)
      levels.emplace_back().reserve(expected / resolution + 1);

   {
      Mixer::Inputs inputs;
      inputs.emplace_back(StretchingSequence::Create(track, track.GetClipInterfaces()),
         GetEffectStages(track));
      Mixer mixer{std::move(inputs), true, Mixer::WarpOptions{0.0, 0.0}, result.start, result.end,
         static_cast<unsigned>(result.channels.size()), 8192, false,
         result.rate, floatSample, true, nullptr, false};
      auto progress = BasicUI::MakeProgress(XO("Generating waveform preview"),
         Verbatim(track.GetName()), BasicUI::ProgressShowCancel);
      while (const auto count = mixer.Process()) {
         for (size_t channel = 0; channel < result.channels.size(); ++channel) {
            auto &buckets = result.channels[channel].front();
            const auto samples = reinterpret_cast<const float *>(mixer.GetBuffer(channel));
            for (size_t frame = 0; frame < count; ++frame) {
               if ((result.frames + frame) % resolution == 0)
                  buckets.push_back(EmptyPeak());
               Include(buckets.back(), {samples[frame], samples[frame]});
            }
         }
         result.frames += count;
         if (progress && progress->Poll(std::min<unsigned long long>(result.frames, expected),
               expected) != BasicUI::ProgressResult::Success)
            return;
      }
   }

   if (!result.frames || result.IsStale(track))
      return;

   for (auto &levels : result.channels) {
      while (levels.back().size() > levelRatio) {
         const auto &fine = levels.back();
         std::vector<Peak> coarse;
         for (size_t index = 0; index < fine.size(); ++index) {
            if (index % levelRatio == 0)
               coarse.push_back(EmptyPeak());
            Include(coarse.back(), fine[index]);
         }
         levels.push_back(std::move(coarse));
      }
   }

   // Reclaim cached previews for tracks which have been removed.
   for (auto entry = cache->entries.begin(); entry != cache->entries.end();) {
      const auto id = entry->first;
      const auto tracks = TrackList::Get(*project).Any<WaveTrack>();
      if (std::none_of(tracks.begin(), tracks.end(),
            [id](const WaveTrack *candidate) { return candidate->GetId() == id; }))
         entry = cache->entries.erase(entry);
      else
         ++entry;
   }
   cache->entries.insert_or_assign(track.GetId(), std::move(result));
   TrackPanel::Get(*project).RefreshTrack(&track);
}

TrackWaveformPreview::Peak TrackWaveformPreview::Range(
   size_t channel, double first, double last) const
{
   if (channel >= channels.size() || first >= last)
      return {};
   const auto limit = static_cast<double>(frames);
   const auto begin = static_cast<size_t>(std::clamp(
      std::floor((first - start) * rate), 0.0, limit));
   const auto endFrame = static_cast<size_t>(std::clamp(
      std::ceil((last - start) * rate), 0.0, limit));
   if (begin >= endFrame)
      return {};

   const auto &levels = channels[channel];
   size_t level = 0;
   size_t stride = resolution;
   while (level + 1 < levels.size() && stride * levelRatio <= endFrame - begin) {
      ++level;
      stride *= levelRatio;
   }
   auto result = EmptyPeak();
   for (auto index = begin / stride; index <= (endFrame - 1) / stride; ++index)
      Include(result, levels[level][index]);
   return result;
}
