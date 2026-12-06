#include "TrackWaveformPreview.h"

#include "BasicUI.h"
#include "Envelope.h"
#include "MixAndRender.h"
#include "Mix.h"
#include "Project.h"
#include "RealtimeEffectList.h"
#include "StretchingSequence.h"
#include "TrackPanel.h"
#include "toolbars/OperationsToolBar.h"
#include "WaveClip.h"
#include "WaveTrack.h"
#include "XMLWriter.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <map>

namespace {
constexpr size_t levelRatio = 16;

struct TrackStages
{
   std::vector<TrackWaveformPreview> outputs;
   std::vector<size_t> rows;
   size_t selected{}; // Zero displays the ordinary waveform.
};

struct PreviewCache : ClientData::Base
{
   std::map<TrackId, TrackStages> entries;
   TrackWaveformPreview::Color color{TrackWaveformPreview::Color::Automatic};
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
void Include(Peak &peak, const Peak &other)
{
   if (!peak.samples) {
      peak = other;
      return;
   }
   if (!other.samples)
      return;
   peak.minimum = std::min(peak.minimum, other.minimum);
   peak.maximum = std::max(peak.maximum, other.maximum);
   peak.sumSquares += other.sumSquares;
   peak.samples += other.samples;
}
}

namespace {
const PreviewCache *FindCache(const WaveTrack &track)
{
   const auto owner = track.GetOwner();
   auto *project = owner ? owner->GetOwner() : nullptr;
   return project ? project->Find<PreviewCache>(cacheKey) : nullptr;
}

const TrackStages *FindStages(const WaveTrack &track)
{
   const auto *cache = FindCache(track);
   if (!cache)
      return nullptr;
   const auto &entries = cache->entries;
   const auto found = entries.find(track.GetId());
   return found == entries.end() ? nullptr : &found->second;
}

}

const TrackWaveformPreview *TrackWaveformPreview::Find(const WaveTrack &track)
{
   const auto *stages = FindStages(track);
   return stages && stages->selected ? &stages->outputs[stages->selected - 1] : nullptr;
}

TrackWaveformPreview::Color TrackWaveformPreview::GetColor(const WaveTrack &track)
{
   const auto *cache = FindCache(track);
   return cache ? cache->color : Color::Automatic;
}

void TrackWaveformPreview::SetColor(WaveTrack &track, Color color)
{
   const auto [cache, project] = GetCache(track);
   if (cache) {
      cache->color = color;
      TrackPanel::Get(*project).Refresh(false);
   }
}

wxColour TrackWaveformPreview::StageColor(const WaveTrack &track, size_t stage)
{
   static const wxColour palette[] = {
      {220, 116, 163}, {233, 190, 90}, {174, 150, 232}, {129, 201, 127},
   };
   const auto color = GetColor(track);
   const auto index = color == Color::Automatic
      ? (stage == 0 ? 0 : (stage - 1) % 4)
      : static_cast<size_t>(color) - 1;
   return palette[index];
}

const std::vector<size_t> &TrackWaveformPreview::StageRows(const WaveTrack &track)
{
   static const std::vector<size_t> empty;
   const auto *stages = FindStages(track);
   return stages ? stages->rows : empty;
}

bool TrackWaveformPreview::StagesStale(const WaveTrack &track)
{
   const auto *stages = FindStages(track);
   return stages && stages->outputs.front().IsStale(track);
}

size_t TrackWaveformPreview::StageCount(const WaveTrack &track)
{
   const auto *stages = FindStages(track);
   return stages ? stages->outputs.size() : 0;
}

size_t TrackWaveformPreview::SelectedStage(const WaveTrack &track)
{
   const auto *stages = FindStages(track);
   return stages ? stages->selected : 0;
}

void TrackWaveformPreview::SelectStage(WaveTrack &track, size_t stage)
{
   const auto [cache, project] = GetCache(track);
   if (!cache)
      return;
   const auto entry = cache->entries.find(track.GetId());
   if (entry == cache->entries.end() || stage > entry->second.outputs.size())
      return;
   entry->second.selected = stage;
   TrackPanel::Get(*project).RefreshTrack(&track);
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

   TrackStages stages;
   auto effects = GetEffectStages(track, &stages.rows);
   if (effects.empty()) {
      Clear(track);
      return;
   }

   TrackWaveformPreview result;
   result.resolution = resolution;
   result.rate = track.GetRate();
   result.start = track.GetStartTime();
   result.end = track.GetEndTime();
   result.signature = Signature(track);
   result.channels.resize(track.NChannels());
   const auto expected = static_cast<unsigned long long>(
      std::ceil((result.end - result.start) * result.rate));
   // Bound the new summaries for a long track with many stages.
   constexpr size_t fineSummaryBudget = 128 * 1024 * 1024;
   while ((expected / result.resolution + 1) * result.channels.size()
          * effects.size() * sizeof(Peak) > fineSummaryBudget)
      result.resolution *= 2;

   for (auto &levels : result.channels)
      levels.emplace_back();
   stages.outputs.assign(effects.size(), result);
   for (auto &output : stages.outputs)
      for (auto &levels : output.channels)
         levels.front().reserve(expected / result.resolution + 1);

   auto *toolbar = OperationsToolBar::Get(*project);
   const auto stageCount = static_cast<int>(stages.outputs.size());
   auto progress = toolbar ? toolbar->StartEffectProgress(XO("Generating Previews"),
      stageCount == 1 ? XO("Stage 1 · %s").Format(track.GetName()) :
         XO("Stages 1–%d · %s").Format(stageCount, track.GetName()),
      BasicUI::ProgressShowCancel, true) : nullptr;
   if (!progress) {
      BasicUI::ShowMessageBox(XO("The Operations toolbar is busy. Try again when the current operation finishes."));
      return;
   }

   // Polling lets the UI edit the live track list. Render a private snapshot.
   const auto original = track.SharedPointer<WaveTrack>();
   const auto snapshot = track.Duplicate();
   const auto *source = *snapshot->Any<const WaveTrack>().begin();
   {
      Mixer::Inputs inputs;
      inputs.emplace_back(StretchingSequence::Create(*source, source->GetClipInterfaces()),
         std::move(effects));
      inputs.back().observeStage = [&](size_t stage, const AudioGraph::Buffers &buffers,
                                     size_t count) {
         auto &output = stages.outputs[stage];
         for (size_t channel = 0; channel < output.channels.size(); ++channel) {
            auto &buckets = output.channels[channel].front();
            const auto samples = buffers.Positions()[channel];
            for (size_t frame = 0; frame < count; ++frame) {
               if ((output.frames + frame) % output.resolution == 0)
                  buckets.emplace_back();
               const double value = samples[frame];
               Include(buckets.back(), {samples[frame], samples[frame], value * value, 1});
            }
         }
         output.frames += count;
      };
      Mixer mixer{std::move(inputs), true, Mixer::WarpOptions{0.0, 0.0}, result.start, result.end,
         static_cast<unsigned>(result.channels.size()), 8192, false,
         result.rate, floatSample, true, nullptr, false};
      while (const auto count = mixer.Process()) {
         result.frames += count;
         if (progress->Poll(std::min<unsigned long long>(result.frames, expected),
               expected) != BasicUI::ProgressResult::Success)
            return;
      }
   }

   if (*TrackList::Get(*project).Find(original.get()) != original.get() ||
       !result.frames || result.frames + 1 < expected || result.IsStale(track) ||
       std::any_of(stages.outputs.begin(), stages.outputs.end(),
          [&](const auto &output) { return output.frames != result.frames; }))
      return;

   for (auto &output : stages.outputs)
      for (auto &levels : output.channels) {
         while (levels.back().size() > levelRatio) {
            const auto &fine = levels.back();
            std::vector<Peak> coarse;
            for (size_t index = 0; index < fine.size(); ++index) {
               if (index % levelRatio == 0)
                  coarse.emplace_back();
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
   stages.selected = stages.outputs.size();
   cache->entries.insert_or_assign(track.GetId(), std::move(stages));
   TrackPanel::Get(*project).RefreshTrack(&track);
}

float TrackWaveformPreview::Peak::Rms() const
{
   return samples ? static_cast<float>(std::sqrt(sumSquares / samples)) : 0.0f;
}

float TrackWaveformPreview::AbsolutePeak() const
{
   return AbsolutePeak(start, start + frames / rate);
}

float TrackWaveformPreview::AbsolutePeak(double first, double last) const
{
   float peak{};
   for (size_t channel = 0; channel < channels.size(); ++channel) {
      const auto range = Range(channel, first, last);
      peak = std::max({peak, std::abs(range.minimum), std::abs(range.maximum)});
   }
   return peak;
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
   // Use larger summaries only when fully covered. Only the fine
   // buckets at the edges can include samples outside the query.
   const auto endBucket = (endFrame - 1) / resolution + 1;
   Peak result;
   for (auto bucket = begin / resolution; bucket < endBucket;) {
      size_t level = 0;
      size_t stride = 1;
      while (level + 1 < levels.size() && stride <= (endBucket - bucket) / levelRatio &&
             bucket % (stride * levelRatio) == 0) {
         ++level;
         stride *= levelRatio;
      }
      Include(result, levels[level][bucket / stride]);
      bucket += stride;
   }
   return result;
}
