#include "TrackWaveformPreview.h"

#include "BasicUI.h"
#include "effects/EBUR128.h"
#include "effects/PreviewPeakGain.h"
#include "RealtimeEffectState.h"
#include "ProjectHistory.h"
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
   std::vector<TrackListHolder> audio;
   size_t requestedResolution{};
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

wxString Signature(const WaveTrack &track, std::optional<size_t> lastRow = {})
{
   XMLStringWriter writer;
   writer.StartTag("preview");
   const auto owner = track.GetOwner();
   if (owner && owner->GetOwner())
      writer.WriteAttr("enabled", RealtimeEffectList::Get(*owner->GetOwner()).AreProjectEffectsEnabled());
   writer.WriteAttr("rate", track.GetRate(), 17);
   auto &chain = RealtimeEffectList::Get(const_cast<WaveTrack &>(track));
   writer.WriteAttr("trackEnabled", chain.IsActive());
   const auto count = lastRow ? std::min(*lastRow + 1, chain.GetStatesCount())
                              : chain.GetStatesCount();
   for (size_t index = 0; index < count; ++index)
      chain.GetStateAt(index)->WriteXML(writer);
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

const TrackWaveformPreview *TrackWaveformPreview::FindRow(const WaveTrack &track, size_t row)
{
   if (const auto *stages = FindStages(track))
      for (const auto &output : stages->outputs)
         if (output.row == row)
            return &output;
   return nullptr;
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
   return stages && stages->outputs.back().IsStale(track);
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
   return Signature(track, row) != signature;
}

void TrackWaveformPreview::Clear(WaveTrack &track)
{
   const auto [cache, project] = GetCache(track);
   if (cache && cache->entries.erase(track.GetId()))
      TrackPanel::Get(*project).RefreshTrack(&track);
}

void TrackWaveformPreview::ClearAudioCache(AudacityProject &project)
{
   if (auto *cache = project.Find<PreviewCache>(cacheKey))
      for (auto &[id, stages] : cache->entries)
         stages.audio.clear();
}

bool TrackWaveformPreview::Generate(WaveTrack &track, size_t resolution)
{
   auto [cache, project] = GetCache(track);
   if (!cache || track.GetEndTime() <= track.GetStartTime())
      return false;

   TrackStages stages;
   stages.requestedResolution = resolution;
   auto effects = GetEffectStages(track, &stages.rows);
   if (effects.empty()) {
      Clear(track);
      return false;
   }

   TrackWaveformPreview result;
   result.resolution = resolution;
   result.rate = track.GetRate();
   result.start = track.GetStartTime();
   result.end = track.GetEndTime();
   const auto originalSignature = Signature(track);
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
   stages.audio.resize(effects.size());
   const auto measuredGain = [&](size_t index) {
      return index != 0 && PreviewPeakGain::ReadNormalization(effects[index].settings).has_value();
   };

   // Detached float tracks use ordinary project sample blocks. The project
   // document never references them, so Compact can discard them like undo audio.
   size_t firstStage{}, sourceStage{}; // sourceStage is one past the cached stage.
   if (const auto *previous = FindStages(track);
       previous && previous->requestedResolution == resolution) {
      while (firstStage < stages.rows.size() && firstStage < previous->outputs.size()) {
         const auto &output = previous->outputs[firstStage];
         if (output.row != stages.rows[firstStage] || output.IsStale(track))
            break;
         if (!measuredGain(firstStage)) {
            if (firstStage >= previous->audio.size() || !previous->audio[firstStage])
               break;
            stages.audio[firstStage] = previous->audio[firstStage];
            sourceStage = firstStage + 1;
         }
         stages.outputs[firstStage++] = output;
      }
   }
   if (firstStage == effects.size()) {
      SelectStage(track, effects.size());
      return true;
   }

   for (size_t index = firstStage; index < stages.outputs.size(); ++index)
      if (!measuredGain(index))
         for (auto &levels : stages.outputs[index].channels)
            levels.front().reserve(expected / result.resolution + 1);

   auto *toolbar = OperationsToolBar::Get(*project);
   const auto stageCount = static_cast<int>(stages.outputs.size());
   const auto firstNumber = static_cast<int>(firstStage + 1);
   auto progress = toolbar ? toolbar->StartEffectProgress(XO("Generating Previews"),
      firstNumber == stageCount ? XO("Stage %d · %s").Format(stageCount, track.GetName()) :
         XO("Stages %d–%d · %s").Format(firstNumber, stageCount, track.GetName()),
      BasicUI::ProgressShowCancel, true) : nullptr;
   if (!progress) {
      BasicUI::ShowMessageBox(XO("The Operations toolbar is busy. Try again when the current operation finishes."));
      return false;
   }

   // Polling lets the UI edit the live track list. Render a private snapshot.
   const auto original = track.SharedPointer<WaveTrack>();
   const auto snapshot = track.Duplicate();
   const auto *source = *snapshot->Any<const WaveTrack>().begin();
   std::vector<std::pair<size_t, double>> updatedGains;
   size_t totalPasses{};
   for (size_t index = firstStage; index < effects.size(); ++index)
      if (!measuredGain(index) && (index + 1 == effects.size() || measuredGain(index + 1)))
         ++totalPasses;
   size_t pass{};
   for (size_t begin = firstStage; begin < effects.size(); ) {
      auto boundary = begin;
      while (boundary < effects.size() && !measuredGain(boundary))
         ++boundary;
      if (boundary > begin) {
         std::vector<std::unique_ptr<EBUR128>> meters;
         for (auto index = begin; index < boundary; ++index) {
            meters.push_back(std::make_unique<EBUR128>(result.rate, result.channels.size()));
            auto audio = WaveTrackFactory::Get(*project).Create(
               result.channels.size(), floatSample, result.rate);
            auto *leader = *audio->Any<WaveTrack>().begin();
            for (const auto channel : leader->Channels())
               channel->GetTrack().CreateClip(result.start);
            stages.audio[index] = std::move(audio);
         }
         const auto *input = sourceStage
            ? *stages.audio[sourceStage - 1]->Any<const WaveTrack>().begin()
            : source;
         Mixer::Inputs inputs;
         inputs.emplace_back(StretchingSequence::Create(*input, input->GetClipInterfaces()),
            Mixer::Stages(effects.begin() + sourceStage, effects.begin() + boundary));
         inputs.back().observeStage = [&](size_t stage, const AudioGraph::Buffers &buffers,
                                        size_t count) {
            stage += sourceStage;
            if (stage < begin)
               return;
            auto *rendered = *stages.audio[stage]->Any<WaveTrack>().begin();
            for (size_t channel = 0; channel < result.channels.size(); ++channel)
               rendered->GetChannel(channel)->Append(
                  reinterpret_cast<constSamplePtr>(buffers.Positions()[channel]), floatSample, count);
            auto &output = stages.outputs[stage];
            auto &meter = *meters[stage - begin];
            for (size_t frame = 0; frame < count; ++frame) {
               for (size_t channel = 0; channel < output.channels.size(); ++channel) {
                  auto &buckets = output.channels[channel].front();
                  if ((output.frames + frame) % output.resolution == 0)
                     buckets.emplace_back();
                  const auto value = buffers.Positions()[channel][frame];
                  Include(buckets.back(), {value, value, double(value) * value, 1});
                  output.fullPeak = std::max(output.fullPeak, std::abs(value));
                  meter.ProcessSampleFromChannel(value, channel);
               }
               meter.NextSample();
            }
            output.frames += count;
         };
         Mixer mixer{std::move(inputs), true, Mixer::WarpOptions{0.0, 0.0}, result.start, result.end,
            static_cast<unsigned>(result.channels.size()), 8192, false,
            result.rate, floatSample, true, nullptr, false};
         size_t frames{};
         while (const auto count = mixer.Process()) {
            frames += count;
            if (progress->Poll(pass * expected + std::min<unsigned long long>(frames, expected),
                  totalPasses * expected) != BasicUI::ProgressResult::Success)
               return false;
         }
         ++pass;
         if (!frames || frames + 1 < expected)
            return false;
         for (auto index = begin; index < boundary; ++index) {
            auto &output = stages.outputs[index];
            if (output.frames != frames)
               return false;
            auto *rendered = *stages.audio[index]->Any<WaveTrack>().begin();
            rendered->Flush();
            output.row = stages.rows[index];
            // Match Loudness Normalization's default dual-mono convention.
            output.loudness = meters[index - begin]->IntegrativeLoudness() *
               (output.channels.size() == 1 ? 2.0 : 1.0);
         }
         sourceStage = boundary;
      }
      if (boundary < effects.size()) {
         auto &settings = effects[boundary].settings;
         const auto normalization = *PreviewPeakGain::ReadNormalization(settings);
         const auto &input = stages.outputs[boundary - 1];
         const auto peak = input.AbsolutePeak();
         const auto gain = normalization.mode == 1
            ? normalization.peakTarget - 20.0 * std::log10(peak)
            : normalization.loudnessTarget - 10.0 * std::log10(input.loudness);
         if (std::isfinite(gain) && std::abs(gain) <= 300.0) {
            PreviewPeakGain::SetGain(settings, gain);
            updatedGains.emplace_back(stages.rows[boundary], gain);
         }
         // Reuse the unscaled audio checkpoint. The next batch runs this gain
         // before its first measured effect, with no extra PCM copy.
         auto &output = stages.outputs[boundary];
         output = input;
         output.row = stages.rows[boundary];
         const double factor = std::pow(10.0, *PreviewPeakGain::Read(settings) / 20.0);
         for (auto &levels : output.channels)
            for (auto &level : levels)
               for (auto &bucket : level) {
                  bucket.minimum *= factor;
                  bucket.maximum *= factor;
                  bucket.sumSquares *= factor * factor;
               }
         output.fullPeak *= factor;
         output.loudness *= factor * factor;
      }
      begin = boundary + 1;
   }

   if (*TrackList::Get(*project).Find(original.get()) != original.get() ||
       originalSignature != Signature(track))
      return false;

   auto &chain = RealtimeEffectList::Get(track);
   bool changed{};
   for (const auto &[row, gain] : updatedGains) {
      const auto state = chain.GetStateAt(row);
      auto settings = state->GetSettings();
      if (PreviewPeakGain::Read(settings) == gain)
         continue;
      PreviewPeakGain::SetGain(settings, gain);
      state->RestoreSettings(std::move(settings));
      changed = true;
   }
   if (changed)
      ProjectHistory::Get(*project).ModifyState(false);
   for (auto &output : stages.outputs) {
      const auto row = output.row;
      output.signature = Signature(track, row);
   }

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
   return true;
}

void TrackWaveformPreview::InsertedBypassedStage(WaveTrack &track, size_t row)
{
   const auto [cache, project] = GetCache(track);
   if (!cache)
      return;
   const auto entry = cache->entries.find(track.GetId());
   if (entry == cache->entries.end())
      return;
   auto &stages = entry->second;
   for (size_t index = 0; index < stages.outputs.size(); ++index) {
      auto &output = stages.outputs[index];
      if (output.row >= row) {
         ++output.row;
         stages.rows[index] = output.row;
         output.signature = Signature(track, output.row);
      }
   }
}

float TrackWaveformPreview::Peak::Rms() const
{
   return samples ? static_cast<float>(std::sqrt(sumSquares / samples)) : 0.0f;
}

float TrackWaveformPreview::AbsolutePeak() const
{
   return fullPeak;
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
