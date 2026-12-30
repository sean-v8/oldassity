#include "TrackWaveformPreview.h"

#if USE_LV2
#include "LV2EffectBase.h"
#include "LV2Preferences.h"
#endif
#include <wx/log.h>
#include "effects/Invert.h"
#include "effects/RealtimeNoiseReduction.h"
#include "effects/RealtimeNoiseReductionDSP.h"
#include "PluginDescriptor.h"
#include "PluginManager.h"

#include "BasicUI.h"
#include "AudacityException.h"
#include "effects/LegacyLimiterDSP.h"
#include "effects/EBUR128.h"
#include "effects/BassTreble.h"
#include "effects/FourBand.h"
#include "effects/Invert.h"
#include "effects/PreviewPeakGain.h"
#include "effects/Reverb.h"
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
#include "XMLTagHandler.h"
#include "ProjectFileIO.h"
#include "SampleBlock.h"
#include "Sequence.h"
#include "LinkedWav.h"

#include <wx/base64.h>
#include <wx/log.h>
#include <array>
#include <cstring>

#include <algorithm>
#include <cmath>
#include <chrono>
#include <condition_variable>
#include <exception>
#include <mutex>
#include <thread>
#include <limits>
#include <map>
#include <numeric>
#include <set>

namespace {
constexpr size_t levelRatio = 16;

LinkedMeter MakeImportMeter(double rate, size_t channels)
{
   return [meter = std::make_shared<EBUR128>(rate, channels), channels](
      const float *data, size_t frames) {
      if (!data)
         return meter->IntegrativeLoudness();
      for (size_t i = 0; i < frames; ++i) {
         for (size_t c = 0; c < channels; ++c)
            meter->ProcessSampleFromChannel(*data++, c);
         meter->NextSample();
      }
      return 0.0;
   };
}
const auto installImportMeter = (SetLinkedMeterFactory(MakeImportMeter), true);

struct TrackStages
{
   std::vector<TrackWaveformPreview> outputs;
   std::vector<size_t> rows;
   std::vector<TrackListHolder> audio;
   wxString firstPassSignature;
   std::map<std::pair<size_t, size_t>, wxString> spanInputs;
   size_t requestedResolution{};
   size_t selected{}; // Zero displays the ordinary waveform.
};

struct PreviewCache : ClientData::Base, XMLTagHandler
{
   explicit PreviewCache(AudacityProject &project) : project{project} {}
   std::optional<TrackId> beforeClipNormalization;
   bool HandleXMLTag(const std::string_view &tag, const AttributesList &attrs) override;
   XMLTagHandler *HandleXMLChild(const std::string_view &tag) override;
   void HandleXMLEndTag(const std::string_view &tag) override;

   AudacityProject &project;
   std::map<size_t, TrackStages> restored;
   size_t readingTrack{};
   bool readValid{};
   // Keep the saved document alive independently of mutable rail entries.
   // An irreversible CloseLock on load would leak superseded blocks.
   bool savedManifest{};
   std::vector<SampleBlockPtr> savedBlocks;
   std::vector<SampleBlockPtr> *writingBlocks{};
   void ProtectSaved() noexcept
   {
      for (const auto &block : savedBlocks)
         block->CloseLock();
      savedBlocks.clear();
   }
   ~PreviewCache() override { ProtectSaved(); }
   TrackId previewing;
   std::optional<TrackWaveformPreview::Progress> progress;
   std::map<TrackId, TrackStages> entries;
   struct MixCheckpoint {
      wxString signature;
      double start{}, end{};
      TrackListHolder audio;
      size_t stages{};
   };
   std::map<TrackId, MixCheckpoint> mixCheckpoints;
   std::map<size_t, MixCheckpoint> restoredMix;
   WaveClip *readingMixClip{};
   size_t readingMixSamples{};
   size_t remainingMixClips{};
   TrackWaveformPreview::Color color{TrackWaveformPreview::Color::Automatic};
};

const AudacityProject::AttachedObjects::RegisteredFactory cacheKey{
   [](AudacityProject &project) { return std::make_unique<PreviewCache>(project); }
};

#if USE_LV2
bool NeedsLV2RenderVersion(const RealtimeEffectState &state)
{
   const auto *effect = dynamic_cast<const LV2EffectBase *>(state.GetEffect());
   if (!effect || effect->mPorts.mLatencyPort < 0 || !state.IsEnabled())
      return false;
   // Preserve existing zero-latency LSP caches. Old lookahead renders
   // contain leading silence and may be missing the end of the signal.
   const auto &uri = effect->mPorts.mLspPluginURI;
   const bool eq = uri.find("/para_equalizer_") != std::string::npos;
   const bool multi = uri.find("/mb_compressor_") != std::string::npos ||
      uri.find("/mb_gate_") != std::string::npos;
   const auto *settings = state.GetSettings().cast<LV2EffectSettings>();
   if (settings && settings->values.size() == effect->mPorts.mControlPorts.size() &&
       (eq || multi || uri.find("/compressor_") != std::string::npos ||
        uri.find("/gate_") != std::string::npos)) {
      bool delayed = false;
      for (size_t i = 0; i < settings->values.size(); ++i) {
         const auto &port = *effect->mPorts.mControlPorts[i];
         const auto value = settings->values[i];
         if (!port.mIsInput || value == 0)
            continue;
         const auto &symbol = port.mSymbol;
         // The shared hold rule also changed for zero-lookahead presets.
         if (uri.find("/compressor_") != std::string::npos &&
             (symbol == wxT("nf") || symbol.StartsWith(wxT("nf_"))))
            return true;
         if (symbol.StartsWith(wxT("sla")) ||
             (eq && (symbol == wxT("decramp") || symbol == wxT("mode"))) ||
             (multi && symbol == wxT("mode") && value == 2)) {
            delayed = true;
         }
      }
      if (!delayed)
         return false;
   }
   bool enabled = true;
   LV2Preferences::GetUseLatency(*effect, enabled);
   return enabled;
}
#endif

wxString Signature(const WaveTrack &track, std::optional<size_t> lastRow = {},
   bool persistent = false, bool effectsOnly = false, bool includeEnvelopes = true,
   std::optional<size_t> omitRow = {},
   const std::shared_ptr<RealtimeEffectState> &removed = {})
{
   XMLStringWriter writer;
   writer.StartTag("preview");
   const auto owner = track.GetOwner();
   if (owner && owner->GetOwner())
      writer.WriteAttr("enabled", RealtimeEffectList::Get(*owner->GetOwner()).AreProjectEffectsEnabled());
   writer.WriteAttr("rate", track.GetRate(), 17);
   auto &chain = RealtimeEffectList::Get(const_cast<WaveTrack &>(track));
   writer.WriteAttr("trackEnabled", chain.IsActive());
   // Remove notifications arrive after the list has changed. Replay the
   // removed row in its original slot when validating cached signatures.
   const auto size = chain.GetStatesCount() + (removed ? 1 : 0);
   const auto count = lastRow ? std::min(*lastRow + 1, size) : size;
   for (size_t index = 0; index < count; ++index) {
      if (omitRow && index == *omitRow && !removed)
         continue;
      const bool replay = removed && index == *omitRow;
      const auto current = index - (removed && index > *omitRow ? 1 : 0);
      const auto state = replay ? removed : chain.GetStateAt(current);
      state->WriteXML(writer);
      // Reject old renders that applied a gain under a bypassed parent.
      if (state->IsEnabled() && RealtimeEffectState::FollowsParent(state->GetSettings()) &&
          (replay || !chain.IsStageEnabled(current))) {
         writer.StartTag("suppressed-normalization");
         writer.EndTag("suppressed-normalization");
      }
#if USE_LV2
      if (NeedsLV2RenderVersion(*state)) {
         writer.StartTag("lv2-render");
         writer.WriteAttr("version", 1);
         writer.EndTag("lv2-render");
      }
#endif
      if (state->IsEnabled() && LegacyLimiter::UsesHardLimit(state->GetSettings())) {
         writer.StartTag("hard-limit-exact-unity");
         writer.EndTag("hard-limit-exact-unity");
      }
      // Checkpoints generated with the older wet mix must be regenerated.
      if (state->GetSettings().cast<EffectReverbSettings>()) {
         writer.StartTag("reverb-render");
         writer.WriteAttr("version", 2);
         writer.EndTag("reverb-render");
      }
   }
   if (effectsOnly) {
      writer.EndTag("preview");
      return writer;
   }
   for (const auto channel : track.Channels())
      for (const auto &clip : channel->GetTrack().GetClips()) {
         writer.StartTag("clip");
         if (!persistent)
            writer.WriteAttr("identity", clip->GetAudioIdentity());
         const int digits = persistent ? 8 : 17;
         writer.WriteAttr("offset", clip->GetSequenceStartTime(), digits);
         writer.WriteAttr("trimLeft", clip->GetTrimLeft(), digits);
         writer.WriteAttr("trimRight", clip->GetTrimRight(), digits);
         writer.WriteAttr("stretch", clip->GetStretchRatio(), digits);
         writer.WriteAttr("gain", clip->GetClipGain(), 17);
         if (persistent) {
            const auto &sequence = *clip->GetSequence(0);
            if (sequence.GetAppendBufferLen())
               return {};
            for (const auto &block : sequence.GetBlockArray()) {
               writer.StartTag("block");
               writer.WriteAttr("id", block.sb->GetBlockID());
               writer.WriteAttr("length", block.sb->GetSampleCount());
               writer.EndTag("block");
            }
         }
         if (includeEnvelopes)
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

// The project document contains only a small overview. Zoomed views can
// use the immutable audio blocks already retained for rendering. Keep a
// bounded working set per displayed channel, shared by virtual stages.
struct TrackWaveformPreview::Detail {
   explicit Detail(const TrackListHolder &source) : audio(source) {}
   std::weak_ptr<TrackList> audio;
   struct Page {
      size_t index{size_t(-1)};
      std::vector<float> data;
   };
   struct ChannelCache {
      std::array<Page, 128> summaries;
      std::array<Page, 4> samples;
   };
   std::array<std::unique_ptr<ChannelCache>, 2> cache;

   Peak Read(size_t channel, size_t begin, size_t end, double factor)
   {
      const auto source = audio.lock();
      if (!source || channel >= cache.size())
         return {};
      const auto *leader = *source->Any<const WaveTrack>().begin();
      if (channel >= leader->NChannels())
         return {};
      const auto &clips = leader->GetChannel(channel)->GetTrack().GetClips();
      if (clips.size() != 1)
         return {};
      const auto &blocks = clips.front()->GetSequence(0)->GetBlockArray();
      auto it = std::upper_bound(blocks.begin(), blocks.end(), begin,
         [](size_t pos, const SeqBlock &block) { return pos < block.start.as_size_t(); });
      if (it == blocks.begin())
         return {};
      --it;
      if (!cache[channel])
         cache[channel] = std::make_unique<ChannelCache>();
      auto &pages = *cache[channel];
      const bool raw = end - begin < 256;
      Peak result;
      while (begin < end) {
         if (it == blocks.end())
            return {};
         const auto index = size_t(it - blocks.begin());
         const auto offset = it->start.as_size_t();
         const auto count = it->sb->GetSampleCount();
         if (begin < offset || begin - offset >= count)
            return {};
         const auto stop = std::min(end - offset, count);
         auto &page = raw ? pages.samples[index % pages.samples.size()]
                          : pages.summaries[index % pages.summaries.size()];
         if (page.index != index) {
            page.index = size_t(-1);
            const auto bins = (count + 255) / 256;
            page.data.resize(raw ? count : 3 * bins);
            if (raw) {
               if (it->sb->GetSamples(reinterpret_cast<samplePtr>(page.data.data()),
                     floatSample, 0, count, false) != count)
                  return {};
            }
            else if (!it->sb->GetSummary256(page.data.data(), 0, bins))
               return {};
            page.index = index;
         }
         if (raw) {
            for (auto i = begin - offset; i < stop; ++i) {
               const auto x = page.data[i];
               Include(result, {x, x, double(x) * x, 1});
            }
         }
         else {
            for (auto i = (begin - offset) / 256; i * 256 < stop; ++i) {
               const auto *p = page.data.data() + 3 * i;
               const auto n = std::min<size_t>(256, count - i * 256);
               Include(result, {p[0], p[1], double(p[2]) * p[2] * n, n});
            }
         }
         begin = offset + stop;
         ++it;
      }
      result.minimum *= factor;
      result.maximum *= factor;
      if (factor < 0)
         std::swap(result.minimum, result.maximum);
      result.sumSquares *= factor * factor;
      return result;
   }
};

namespace {
TrackWaveformPreview ScaledPreview(const TrackWaveformPreview &input, size_t row, double gain)
{
   auto output = input;
   output.row = row;
   const double factor = std::pow(10.0, gain / 20.0);
   for (auto &levels : output.channels)
      for (auto &level : levels)
         for (auto &bucket : level) {
            bucket.minimum *= factor;
            bucket.maximum *= factor;
            bucket.sumSquares *= factor * factor;
         }
   output.detailScale *= factor;
   output.fullPeak *= factor;
   output.loudness *= factor * factor;
   return output;
}

TrackWaveformPreview InvertedPreview(const TrackWaveformPreview &input, size_t row)
{
   auto output = input;
   output.row = row;
   output.detailScale *= -1;
   for (auto &levels : output.channels)
      for (auto &level : levels)
         for (auto &bucket : level) {
            const auto minimum = bucket.minimum;
            bucket.minimum = -bucket.maximum;
            bucket.maximum = -minimum;
         }
   return output;
}

constexpr auto cacheTag = "oldassity-preview-cache";
constexpr size_t savedBuckets = 8192;
// Without backing audio, zoom cannot fetch finer detail after reopening.
// Share an extra 4 MiB (before base64) per track across those rows.
constexpr size_t maxSavedBuckets = 65536;
using PackedPeak = std::array<double, 4>;

template<typename T>
T Attribute(const AttributesList &attrs, const std::string_view &name, T fallback = {})
{
   for (const auto &[key, value] : attrs)
      if (key == name)
         return value.Get<T>(fallback);
   return fallback;
}

wxString TextAttribute(const AttributesList &attrs, const std::string_view &name)
{
   for (const auto &[key, value] : attrs)
      if (key == name)
         return value.ToWString();
   return {};
}

bool PreviewCache::HandleXMLTag(const std::string_view &tag, const AttributesList &attrs)
{
   if (tag == cacheTag) {
      restored.clear();
      restoredMix.clear();
      readingMixClip = nullptr;
      savedManifest = true;
      readValid = Attribute<int>(attrs, "version") == 1 &&
         Attribute<int>(attrs, "byteorder") == wxBYTE_ORDER;
      return true;
   }
   if (!readValid)
      return false;
   if (tag == "previewtrack") {
      readingTrack = Attribute<unsigned long long>(attrs, "index");
      restored[readingTrack] = {};
      restoredMix.erase(readingTrack);
      restored[readingTrack].selected =
         Attribute<unsigned long long>(attrs, "selected", std::numeric_limits<size_t>::max());
      restored[readingTrack].requestedResolution =
         Attribute<unsigned long long>(attrs, "requested");
      return true;
   }

   if (tag == "mixcheckpoint") {
      readingMixClip = nullptr;
      remainingMixClips = Attribute<unsigned long long>(attrs, "clips");
      auto &entry = restoredMix[readingTrack];
      entry.start = Attribute<double>(attrs, "start");
      entry.end = Attribute<double>(attrs, "end");
      entry.stages = Attribute<unsigned long long>(attrs, "stages");
      entry.signature = TextAttribute(attrs, "signature");
      const auto channels = Attribute<unsigned>(attrs, "channels");
      const auto rate = Attribute<double>(attrs, "rate");
      if (!entry.stages || !remainingMixClips || entry.signature.empty() ||
          !std::isfinite(entry.start) || !std::isfinite(entry.end) || entry.end <= entry.start ||
          channels < 1 || channels > 2 || !std::isfinite(rate) || rate <= 0) {
         wxLogMessage("Preview restore: mix checkpoint %zu has invalid metadata", readingTrack + 1);
         restoredMix.erase(readingTrack);
         return false;
      }
      entry.audio = WaveTrackFactory::Get(project).Create(channels, floatSample, rate);
      return true;
   }
   if (tag == "mixclip" || tag == "mixblock") {
      const auto found = restoredMix.find(readingTrack);
      if (found == restoredMix.end() || found->second.signature.empty())
         return false;
      auto &entry = found->second;
      const auto reject = [&](const wxChar *reason) {
         wxLogMessage("Preview restore: mix checkpoint %zu rejected (%s)", readingTrack + 1, reason);
         entry.signature.clear();
         readingMixClip = nullptr;
         return false;
      };
      auto *audio = *entry.audio->Any<WaveTrack>().begin();
      if (tag == "mixclip") {
         const auto start = Attribute<double>(attrs, "start");
         const auto channel = Attribute<unsigned>(attrs, "channel");
         readingMixSamples = Attribute<unsigned long long>(attrs, "samples");
         if (readingMixClip || !remainingMixClips || channel >= audio->NChannels() ||
             !std::isfinite(start) || !readingMixSamples ||
             start < entry.start - 0.5 / audio->GetRate() ||
             start + readingMixSamples / audio->GetRate() > entry.end + 0.5 / audio->GetRate())
            return reject(wxT("invalid clip bounds or sample count"));
         readingMixClip = audio->GetChannel(channel)->GetTrack().CreateClip(start);
         --remainingMixClips;
         return true;
      }
      const auto id = Attribute<long long>(attrs, "blockid");
      if (!readingMixClip || !id ||
          id < -static_cast<long long>(readingMixClip->GetSequence(0)->GetMaxBlockSize()))
         return reject(wxT("invalid sample block reference"));
      try {
         const AttributesList blockAttrs{{"blockid", XMLAttributeValueView{id}}};
         auto block = WaveTrackFactory::Get(project).GetSampleBlockFactory()
            ->CreateFromXML(floatSample, blockAttrs);
         if (!block || block->GetSampleCount() > readingMixSamples)
            return reject(wxT("sample block missing or longer than clip"));
         readingMixSamples -= block->GetSampleCount();
         savedBlocks.push_back(block);
         readingMixClip->GetSequence(0)->AppendSharedBlock(block, floatSample);
         return true;
      }
      catch (const AudacityException &) {
         return reject(wxT("could not load or append sample block"));
      }
   }

   const auto track = restored.find(readingTrack);
   if (track == restored.end())
      return false;
   auto &stages = track->second;
   if (tag == "previewstage") {
      auto &output = stages.outputs.emplace_back();
      output.row = Attribute<unsigned long long>(attrs, "row");
      output.resolution = Attribute<unsigned long long>(attrs, "resolution");
      output.frames = Attribute<unsigned long long>(attrs, "frames");
      output.rate = Attribute<double>(attrs, "rate");
      output.start = Attribute<double>(attrs, "start");
      output.end = Attribute<double>(attrs, "end");
      output.fullPeak = Attribute<float>(attrs, "peak");
      output.loudness = Attribute<double>(attrs, "loudness");
      output.signature = TextAttribute(attrs, "signature");
      const auto channels = Attribute<unsigned>(attrs, "channels");
      stages.rows.push_back(output.row);
      auto &audio = stages.audio.emplace_back();
      if (!output.resolution || !output.frames || !(output.rate > 0.0) ||
          !std::isfinite(output.rate) || !std::isfinite(output.start) ||
          !std::isfinite(output.end) || output.end <= output.start || channels < 1 || channels > 2) {
         output.signature.clear();
         return false;
      }
      if (Attribute<bool>(attrs, "audio")) {
         audio = WaveTrackFactory::Get(project).Create(channels, floatSample, output.rate);
         auto *leader = *audio->Any<WaveTrack>().begin();
         for (const auto channel : leader->Channels())
            channel->GetTrack().CreateClip(output.start);
      }
      return true;
   }

   if (stages.outputs.empty() || stages.outputs.back().signature.empty())
      return false;
   auto &output = stages.outputs.back();
   if (tag == "previewpeaks") {
      const auto text = TextAttribute(attrs, "data");
      const auto expected = (output.frames - 1) / output.resolution + 1;
      if (expected > maxSavedBuckets || text.length() > 2 * maxSavedBuckets * sizeof(PackedPeak))
         return false;
      const auto bytes = wxBase64Decode(text);
      if (bytes.GetDataLen() != expected * sizeof(PackedPeak))
         return false;
      auto &level = output.channels.emplace_back().emplace_back();
      const auto raw = static_cast<const char *>(bytes.GetData());
      for (size_t index = 0; index < expected; ++index) {
         PackedPeak values;
         std::memcpy(values.data(), raw + index * sizeof(values), sizeof(values));
         if (!(values[3] > 0 && values[3] <= output.resolution) ||
             !std::isfinite(values[0]) || !std::isfinite(values[1]) ||
             !std::isfinite(values[2])) {
            output.signature.clear();
            return false;
         }
         level.push_back({static_cast<float>(values[0]), static_cast<float>(values[1]),
            values[2], static_cast<size_t>(values[3])});
      }
      return true;
   }
   if (tag == "previewblock") {
      const auto &audio = stages.audio.back();
      if (!audio)
         return false;
      auto *leader = *audio->Any<WaveTrack>().begin();
      const auto channel = Attribute<unsigned>(attrs, "channel");
      const auto id = Attribute<long long>(attrs, "blockid");
      if (channel >= leader->NChannels() || !id)
         return false;
      auto &clip = *leader->GetChannel(channel)->GetTrack().GetClips().front();
      if (id < -static_cast<long long>(clip.GetSequence(0)->GetMaxBlockSize())) {
         output.signature.clear();
         return false;
      }
      try {
         const AttributesList blockAttrs{{"blockid", XMLAttributeValueView{id}}};
         auto block = WaveTrackFactory::Get(project).GetSampleBlockFactory()
            ->CreateFromXML(floatSample, blockAttrs);
         if (!block)
            return false;
         // The previously saved manifest can still refer to this block
         // until a new project document is committed or Compact prunes it.
         savedBlocks.push_back(block);
         clip.GetSequence(0)->AppendSharedBlock(block, floatSample);
         return true;
      }
      catch (const AudacityException &) {
         output.signature.clear();
         return false;
      }
   }
   return false;
}

XMLTagHandler *PreviewCache::HandleXMLChild(const std::string_view &tag)
{
   return readValid && (tag == "previewtrack" || tag == "previewstage" ||
      tag == "previewpeaks" || tag == "previewblock" ||
      tag == "mixcheckpoint" || tag == "mixclip" || tag == "mixblock") ? this : nullptr;
}

void PreviewCache::HandleXMLEndTag(const std::string_view &tag)
{
   if (!readValid)
      return;
   if (tag == "mixclip" || tag == "mixcheckpoint") {
      const auto found = restoredMix.find(readingTrack);
      if (found == restoredMix.end())
         return;
      auto &entry = found->second;
      if (tag == "mixclip") {
         if (!readingMixClip || readingMixSamples) {
            if (!entry.signature.empty())
               wxLogMessage("Preview restore: mix checkpoint %zu has an incomplete clip (%zu samples missing)",
                  readingTrack + 1, readingMixSamples);
            entry.signature.clear();
         }
         if (readingMixClip)
            readingMixClip->UpdateEnvelopeTrackLen();
         readingMixClip = nullptr;
      }
      else if (remainingMixClips || entry.signature.empty()) {
         if (!entry.signature.empty())
            wxLogMessage("Preview restore: mix checkpoint %zu is missing %zu clips",
               readingTrack + 1, remainingMixClips);
         restoredMix.erase(found);
      }
      else {
         (*entry.audio->Any<WaveTrack>().begin())->Flush();
         wxLogMessage("Preview restore: loaded mix checkpoint blocks for track %zu",
            readingTrack + 1);
      }
      return;
   }
   if (tag != "previewstage")
      return;
   const auto track = restored.find(readingTrack);
   if (track == restored.end() || track->second.outputs.empty())
      return;
   auto &stages = track->second;
   auto &output = stages.outputs.back();
   const auto &audio = stages.audio.back();
   if (output.channels.empty() || output.channels.size() > 2 ||
       std::any_of(output.channels.begin(), output.channels.end(),
          [&](const auto &levels) {
             return levels.empty() || levels.front().size() !=
                (output.resolution && output.frames ? (output.frames - 1) / output.resolution + 1 : 0);
          }))
      output.signature.clear();
   if (audio) {
      auto *leader = *audio->Any<WaveTrack>().begin();
      for (const auto channel : leader->Channels()) {
         auto &clip = *channel->GetTrack().GetClips().front();
         clip.UpdateEnvelopeTrackLen();
         if (clip.GetVisibleSampleCount().as_long_long() != static_cast<long long>(output.frames))
            output.signature.clear();
      }
      if (!output.signature.empty())
         (*audio->Any<WaveTrack>().begin())->Flush();
   }
}

static ProjectFileIORegistry::ObjectReaderEntry previewReader{
   cacheTag, [](AudacityProject &project) {
      return &project.Get<PreviewCache>(cacheKey);
   }};

}

namespace {
const PreviewCache *FindCache(const WaveTrack &track)
{
   const auto owner = track.GetOwner();
   auto *project = owner ? owner->GetOwner() : nullptr;
   return project ? project->Find<PreviewCache>(cacheKey) : nullptr;
}

void RestorePreviews(PreviewCache &cache)
{
   if (cache.restored.empty() && cache.restoredMix.empty())
      return;
   size_t index{};
   for (auto *track : TrackList::Get(cache.project).Any<WaveTrack>()) {
      const auto mix = cache.restoredMix.find(index);
      if (mix != cache.restoredMix.end()) {
         auto &entry = mix->second;
         const auto *audio = *entry.audio->Any<const WaveTrack>().begin();
         const auto *reason = audio->GetRate() != track->GetRate() ||
               audio->NChannels() != track->NChannels() ? wxT("rate or channel count changed")
            : entry.stages != GetEffectStages(*track).size() ? wxT("effect stage count changed")
            : entry.signature != Signature(*track, {}, true) ? wxT("source or effect signature changed")
            : nullptr;
         if (reason)
            wxLogMessage("Preview restore: rejected mix checkpoint for %s (%s)",
               track->GetName(), reason);
         else {
            entry.signature = Signature(*track);
            cache.mixCheckpoints.try_emplace(track->GetId(), std::move(entry));
            wxLogMessage("Preview restore: restored mix checkpoint for %s", track->GetName());
         }
      }
      const auto found = cache.restored.find(index++);
      if (found == cache.restored.end())
         continue;
      auto &stages = found->second;
      size_t valid{};
      while (valid < stages.outputs.size()) {
         auto &output = stages.outputs[valid];
         const auto reason = output.channels.size() != track->NChannels()
            ? wxT("channel count changed") : output.signature.empty()
            ? wxT("saved stage failed validation") :
            output.signature != Signature(*track, output.row, true)
            ? wxT("saved effect or source signature changed") : nullptr;
         if (reason) {
            wxLogMessage("Preview restore: %s stopped at effect row %llu (%s)",
               track->GetName(), static_cast<unsigned long long>(output.row + 1), reason);
            break;
         }
         if (stages.audio[valid])
            output.detail = std::make_shared<TrackWaveformPreview::Detail>(stages.audio[valid]);
         else if (valid) {
            // Normalization and Invert have no audio blocks of their own.
            const auto &input = stages.outputs[valid - 1];
            const auto state = RealtimeEffectList::Get(*track).GetStateAt(output.row);
            if (state && input.frames == output.frames && input.rate == output.rate &&
                input.start == output.start) {
               if (dynamic_cast<const EffectInvert *>(state->GetEffect())) {
                  output.detail = input.detail;
                  output.detailScale = -input.detailScale;
               }
               else if (const auto gain = PreviewPeakGain::Read(state->GetSettings())) {
                  output.detail = input.detail;
                  output.detailScale = input.detailScale * std::pow(10.0, *gain / 20.0);
               }
            }
         }
         output.signature = Signature(*track, output.row);
         ++valid;
      }
      if (!valid)
         continue;
      stages.outputs.resize(valid);
      stages.rows.resize(valid);
      stages.audio.resize(valid);
      stages.selected = std::min(stages.selected, valid);
      wxLogMessage("Preview restore: %s restored %zu valid stages", track->GetName(), valid);
      cache.entries.try_emplace(track->GetId(), std::move(stages));
   }
   cache.restored.clear();
   cache.restoredMix.clear();
}

const TrackStages *FindStages(const WaveTrack &track)
{
   const auto owner = track.GetOwner();
   auto *project = owner ? owner->GetOwner() : nullptr;
   auto *cache = project ? project->Find<PreviewCache>(cacheKey) : nullptr;
   if (!cache)
      return nullptr;
   RestorePreviews(*cache);
   const auto found = cache->entries.find(track.GetId());
   if (found == cache->entries.end())
      return nullptr;
   const auto &stages = found->second;
   // Per-stage signatures validate audio across Undo track replacements.
   return &stages;
}



static ProjectFileIORegistry::ObjectWriterEntry previewWriter{
   [](const AudacityProject &project, XMLWriter &writer) {
      auto *cache = const_cast<AudacityProject &>(project).Find<PreviewCache>(cacheKey);
      if (!cache || !cache->writingBlocks)
         return;
      // Only the first document is the live save. A subsequent compact
      // copy of the old file must never acquire this manifest.
      auto &written = *cache->writingBlocks;
      cache->writingBlocks = nullptr;
      writer.StartTag(cacheTag);
      writer.WriteAttr("version", 1);
      writer.WriteAttr("byteorder", static_cast<int>(wxBYTE_ORDER));
      size_t index{};
      for (const auto *track : TrackList::Get(project).Any<const WaveTrack>()) {
         const auto found = cache->entries.find(track->GetId());
         const auto mix = cache->mixCheckpoints.find(track->GetId());
         const auto persistent = mix != cache->mixCheckpoints.end() &&
             mix->second.signature == Signature(*track) ? Signature(*track, {}, true) : wxString{};
         ++index;
         if (found == cache->entries.end() && persistent.empty())
            continue;
         const auto *stages = found == cache->entries.end() ? nullptr : &found->second;
         writer.StartTag("previewtrack");
         writer.WriteAttr("index", index - 1);
         writer.WriteAttr("selected", stages ? stages->selected : size_t{});
         writer.WriteAttr("requested", stages ? stages->requestedResolution : size_t{});
         if (!persistent.empty()) {
            const auto &entry = mix->second;
            const auto *audio = *entry.audio->Any<const WaveTrack>().begin();
            size_t clips{};
            for (const auto channel : audio->Channels())
               clips += channel->GetTrack().GetClips().size();
            writer.StartTag("mixcheckpoint");
            writer.WriteAttr("signature", persistent);
            writer.WriteAttr("start", entry.start, 17);
            writer.WriteAttr("end", entry.end, 17);
            writer.WriteAttr("stages", entry.stages);
            writer.WriteAttr("channels", audio->NChannels());
            writer.WriteAttr("rate", audio->GetRate(), 17);
            writer.WriteAttr("clips", clips);
            for (size_t channel = 0; channel < audio->NChannels(); ++channel) {
               for (const auto &clip : audio->GetChannel(channel)->GetTrack().GetClips()) {
                  writer.StartTag("mixclip");
                  writer.WriteAttr("channel", channel);
                  writer.WriteAttr("start", clip->GetPlayStartTime(), 17);
                  writer.WriteAttr("samples", clip->GetVisibleSampleCount().as_long_long());
                  for (const auto &block : clip->GetSequence(0)->GetBlockArray()) {
                     writer.StartTag("mixblock");
                     written.push_back(block.sb);
                     writer.WriteAttr("blockid", block.sb->GetBlockID());
                     writer.EndTag("mixblock");
                  }
                  writer.EndTag("mixclip");
               }
            }
            writer.EndTag("mixcheckpoint");
            wxLogMessage("Preview cache: saved mix checkpoint for %s (%zu clips, %zu stages)",
               track->GetName(), clips, entry.stages);
         }
         size_t unbackedChannels{};
         if (stages)
            for (const auto &out : stages->outputs)
               if (!out.detail)
                  unbackedChannels += out.channels.size();
         const size_t summaryBuckets = std::min(maxSavedBuckets, savedBuckets +
            (4 * 1024 * 1024 / sizeof(PackedPeak)) / std::max<size_t>(1, unbackedChannels));
         for (size_t stage = 0; stages && stage < stages->outputs.size(); ++stage) {
            const auto &output = stages->outputs[stage];
            if (output.sourceInverted || output.IsStale(*track))
               break;
            const auto signature = Signature(*track, output.row, true);
            if (signature.empty())
               break;
            const auto audio = stage < stages->audio.size() ? stages->audio[stage] : nullptr;
            const auto &fine = output.channels.front().front();
            const auto budget = output.detail ? savedBuckets : summaryBuckets;
            const auto stride = std::max<size_t>(1, (fine.size() + budget - 1) / budget);
            writer.StartTag("previewstage");
            writer.WriteAttr("row", output.row);
            writer.WriteAttr("resolution", output.resolution * stride);
            writer.WriteAttr("frames", output.frames);
            writer.WriteAttr("rate", output.rate, 17);
            writer.WriteAttr("start", output.start, 17);
            writer.WriteAttr("end", output.end, 17);
            writer.WriteAttr("peak", output.fullPeak, 9);
            writer.WriteAttr("loudness", output.loudness, 17);
            writer.WriteAttr("signature", signature);
            writer.WriteAttr("channels", output.channels.size());
            writer.WriteAttr("audio", bool(audio));
            for (const auto &levels : output.channels) {
               std::vector<PackedPeak> packed;
               for (size_t offset = 0; offset < levels.front().size(); offset += stride) {
                  Peak summary{};
                  for (size_t bucket = offset; bucket < std::min(offset + stride, levels.front().size()); ++bucket)
                     Include(summary, levels.front()[bucket]);
                  packed.push_back({summary.minimum, summary.maximum,
                     summary.sumSquares, static_cast<double>(summary.samples)});
               }
               writer.StartTag("previewpeaks");
               writer.WriteAttr("data", wxBase64Encode(packed.data(), packed.size() * sizeof(PackedPeak)));
               writer.EndTag("previewpeaks");
            }
            if (audio) {
               const auto *leader = *audio->Any<const WaveTrack>().begin();
               for (size_t channel = 0; channel < leader->NChannels(); ++channel)
                  for (const auto &block : leader->GetChannel(channel)->GetTrack()
                        .GetClips().front()->GetSequence(0)->GetBlockArray()) {
                     writer.StartTag("previewblock");
                     writer.WriteAttr("channel", channel);
                     written.push_back(block.sb);
                     writer.WriteAttr("blockid", block.sb->GetBlockID());
                     writer.EndTag("previewblock");
                  }
            }
            writer.EndTag("previewstage");
         }
         writer.EndTag("previewtrack");
      }
      writer.EndTag(cacheTag);
   }};

}

static size_t DisplayedStage(const WaveTrack &track, const TrackStages *stages)
{
   auto selected = stages ? stages->selected : 0;
   while (selected && stages->outputs[selected - 1].IsStale(track))
      --selected;
   return selected;
}

const TrackWaveformPreview *TrackWaveformPreview::Find(const WaveTrack &track)
{
   const auto *stages = FindStages(track);
   const auto selected = DisplayedStage(track, stages);
   return selected ? &stages->outputs[selected - 1] : nullptr;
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
   return DisplayedStage(track, FindStages(track));
}

void TrackWaveformPreview::SelectStage(WaveTrack &track, size_t stage)
{
   const auto [cache, project] = GetCache(track);
   if (!cache)
      return;
   RestorePreviews(*cache);
   if (cache->beforeClipNormalization == track.GetId())
      cache->beforeClipNormalization.reset();
   const auto entry = cache->entries.find(track.GetId());
   if (entry != cache->entries.end() && stage <= entry->second.outputs.size())
      entry->second.selected = stage;
   TrackPanel::Get(*project).RefreshTrack(&track);
}

void TrackWaveformPreview::ShowBeforeClipNormalization(WaveTrack &track)
{
   SelectStage(track, 0);
   const auto [cache, project] = GetCache(track);
   if (cache) {
      cache->beforeClipNormalization = track.GetId();
      TrackPanel::Get(*project).RefreshTrack(&track);
   }
}

bool TrackWaveformPreview::IsShowingBeforeClipNormalization(const WaveTrack &track)
{
   const auto *cache = FindCache(track);
   return cache && cache->beforeClipNormalization == track.GetId();
}

bool TrackWaveformPreview::IsStale(const WaveTrack &track) const
{
   return Signature(track, row, false, sourceInverted) != signature;
}

void TrackWaveformPreview::Clear(WaveTrack &track)
{
   const auto [cache, project] = GetCache(track);
   if (!cache)
      return;
   RestorePreviews(*cache);
   cache->mixCheckpoints.erase(track.GetId());
   if (cache->entries.erase(track.GetId()))
      TrackPanel::Get(*project).RefreshTrack(&track);
}

bool TrackWaveformPreview::HasAudioCache(AudacityProject &project)
{
   auto *cache = project.Find<PreviewCache>(cacheKey);
   if (!cache)
      return false;
   RestorePreviews(*cache);
   for (const auto *track : TrackList::Get(project).Any<WaveTrack>()) {
      const auto mix = cache->mixCheckpoints.find(track->GetId());
      if (mix != cache->mixCheckpoints.end() && mix->second.signature == Signature(*track) &&
          !Signature(*track, {}, true).empty())
         return true;
      const auto entry = cache->entries.find(track->GetId());
      if (entry == cache->entries.end())
         continue;
      const auto &stages = entry->second;
      for (size_t i = 0; i < stages.outputs.size(); ++i) {
         const auto &output = stages.outputs[i];
         if (output.sourceInverted || output.IsStale(*track) ||
             Signature(*track, output.row, true).empty())
            break;
         if (!output.channels.empty())
            return true; // Waveform-only manifests contain no block references.
      }
   }
   return false;
}

size_t TrackWaveformPreview::InspectStorage(AudacityProject &project,
   const std::function<void(long long)> &addBlock)
{
   const auto *cache = project.Find<PreviewCache>(cacheKey);
   if (!cache)
      return 0;
   size_t bytes{};
   const auto add = [&](const TrackListHolder &audio) {
      if (audio)
         InspectBlocks(*audio, [&](const SampleBlock &b) { addBlock(b.GetBlockID()); });
   };
   std::set<const Detail *> seen;
   const auto inspect = [&](const auto &entries) {
      for (const auto &item : entries) {
         for (const auto &audio : item.second.audio)
            add(audio);
         for (const auto &output : item.second.outputs) {
            for (const auto &levels : output.channels)
               for (const auto &level : levels)
                  bytes += level.capacity() * sizeof(Peak);
            if (output.detail && seen.insert(output.detail.get()).second)
               for (const auto &channel : output.detail->cache)
                  if (channel) {
                     for (const auto &page : channel->summaries)
                        bytes += page.data.capacity() * sizeof(float);
                     for (const auto &page : channel->samples)
                        bytes += page.data.capacity() * sizeof(float);
                  }
         }
      }
   };
   inspect(cache->entries);
   inspect(cache->restored);
   for (const auto &item : cache->mixCheckpoints)
      add(item.second.audio);
   for (const auto &item : cache->restoredMix)
      add(item.second.audio);
   for (const auto &block : cache->savedBlocks)
      addBlock(block->GetBlockID());
   return bytes;
}

bool TrackWaveformPreview::HasSavedAudio(AudacityProject &project)
{
   const auto *cache = project.Find<PreviewCache>(cacheKey);
   return cache && (cache->savedManifest || !cache->savedBlocks.empty());
}

namespace {
template<typename Save>
bool WriteWithPreviews(PreviewCache &cache, bool keep, Save save)
{
   std::vector<SampleBlockPtr> pending;
   struct Reset {
      PreviewCache &cache;
      ~Reset() { cache.writingBlocks = nullptr; }
   } reset{cache};
   cache.writingBlocks = keep ? &pending : nullptr;
   if (!save() || (keep && cache.writingBlocks)) {
      // The project document can be written before autosave deletion
      // fails. Protect both sets until the next successful save.
      cache.savedBlocks.insert(cache.savedBlocks.end(), pending.begin(), pending.end());
      return false;
   }
   // Only release the previous generation after its replacement succeeded.
   cache.savedManifest = keep;
   cache.savedBlocks.swap(pending);
   wxLogMessage("Preview cache: saved %zu block references", cache.savedBlocks.size());
   return true;
}
}

bool TrackWaveformPreview::SaveProjectWithCache(AudacityProject &project,
   const wxString &fileName, const TrackList *lastSaved)
{
   auto &io = ProjectFileIO::Get(project);
   auto *cache = project.Find<PreviewCache>(cacheKey);
   if (!cache) {
      const bool saved = io.SaveProject(fileName, lastSaved);
      if (saved && gPrefs->ReadBool("/OLP/Reclaim", false))
         io.ReclaimPages();
      return saved;
   }
   BlockIDs previous;
   if (fileName != io.GetFileName())
      for (const auto &block : cache->savedBlocks)
         previous.insert(block->GetBlockID());
   const bool saved = WriteWithPreviews(*cache, HasAudioCache(project), [&] {
      return io.SaveProject(fileName, lastSaved, previous);
   });
   if (saved && gPrefs->ReadBool("/OLP/Reclaim", false))
      io.ReclaimPages();
   return saved;
}

bool TrackWaveformPreview::SaveAudioCacheOnClose(AudacityProject &project, bool keep)
{
   auto &cache = project.Get<PreviewCache>(cacheKey);
   if (!WriteWithPreviews(cache, keep, [&] {
         return ProjectFileIO::Get(project).UpdateSaved();
      }))
      return false;
   if (keep) {
      wxLogMessage("Preview cache: retained %zu block references on close",
         cache.savedBlocks.size());
      cache.ProtectSaved();
   }
   return true;
}

size_t TrackWaveformPreview::ClearIntermediateAudio(AudacityProject &project)
{
   auto *cache = project.Find<PreviewCache>(cacheKey);
   if (!cache || cache->progress)
      return 0;
   RestorePreviews(*cache);
   size_t cleared{};
   for (auto *track : TrackList::Get(project).Any<WaveTrack>()) {
      const auto found = cache->entries.find(track->GetId());
      if (found == cache->entries.end())
         continue;
      auto &entry = found->second;
      TrackListHolder keep;
      for (size_t i = entry.audio.size(); i-- > 0;) {
         if (!entry.audio[i])
            continue;
         if (!keep && !entry.outputs[i].IsStale(*track))
            keep = entry.audio[i];
         else {
            entry.audio[i].reset();
            ++cleared;
         }
      }
      for (auto &out : entry.outputs)
         if (out.detail && (!keep || out.detail->audio.lock() != keep))
            out.detail.reset();
      TrackPanel::Get(project).RefreshTrack(track);
   }
   return cleared;
}

void TrackWaveformPreview::ClearAudioCache(AudacityProject &project)
{
   if (auto *cache = project.Find<PreviewCache>(cacheKey)) {
      // On teardown without a new save the old document may still be live.
      cache->ProtectSaved();
      cache->restored.clear();
      cache->restoredMix.clear();
      cache->mixCheckpoints.clear();
      cache->entries.clear();
   }
}

std::vector<size_t> TrackWaveformPreview::AvailableRows(const WaveTrack &track)
{
   std::vector<size_t> rows;
   const auto owner = track.GetOwner();
   const auto *project = owner ? owner->GetOwner() : nullptr;
   const auto &chain = RealtimeEffectList::Get(track);
   if (!chain.IsActive() ||
       (project && !RealtimeEffectList::Get(*project).AreProjectEffectsEnabled()))
      return rows;
   for (size_t row = 0; row < chain.GetStatesCount(); ++row) {
      const auto state = chain.GetStateAt(row);
      if (chain.IsStageEnabled(row) && state->GetEffect() && state->GetSettings().has_value())
         rows.push_back(row);
   }
   return rows;
}

std::optional<TrackWaveformPreview::Progress>
TrackWaveformPreview::GetProgress(const WaveTrack &track)
{
   const auto *cache = FindCache(track);
   return cache && cache->previewing == track.GetId() ? cache->progress : std::nullopt;
}

namespace {

struct PreviewSpan
{
   size_t start, end;
};

bool CanStartAfterSilence(const RealtimeEffectState &state)
{
   const auto &settings = state.GetSettings();
   const auto *effect = state.GetEffect();
   return (effect && effect->GetSymbol().Internal() == EffectInvert::Symbol.Internal()) ||
      settings.cast<EffectBassTrebleSettings>() ||
      settings.cast<EffectFourBandSettings>() ||
      settings.cast<EffectReverbSettings>() ||
      PreviewPeakGain::Read(settings).has_value();
}

struct SilenceRule
{
   size_t period{};
   double seconds{};
};

SilenceRule EffectSilenceRule(const RealtimeEffectState &state, const EffectSettings &settings,
   bool workerOnly = false)
{
   if (dynamic_cast<const EffectInvert *>(state.GetEffect()))
      return {1, 0};
   if (const auto *reverb = settings.cast<EffectReverbSettings>()) {
      // Estimate decay to -180 dB from the longest comb, plus margin for
      // damping and the all-pass filters. Keep the full pre-delay.
      constexpr double scale = 1629.0 / 44100.0;
      const auto feedback = 1.0 - 0.7 * std::exp(std::log(0.02 / 0.7) *
         reverb->mReverberance / 100.0);
      const auto longestComb = scale * (0.1 + 0.9 * reverb->mRoomSize / 100.0);
      if (!(feedback > 0.0 && feedback < 1.0) || !std::isfinite(longestComb) ||
          !std::isfinite(reverb->mPreDelay))
         return {};
      const auto decay = std::log(1e-9) / std::log(feedback) * longestComb;
      return {1, 2 + 1.25 * decay + reverb->mPreDelay / 1000.0};
   }

   const auto *plugin = PluginManager::Get().GetPlugin(state.GetID());
   wxString name;
   if (!plugin || !plugin->GetPath().StartsWith(wxT("http://lsp-plug.in/plugins/lv2/"), &name))
      return {};
   // Use conservative edge windows and an aligned restart for FFT modes.
   constexpr size_t fftGrid = 65536;
   const auto separator = name.Find(wxT('_'), true);
   if (separator == wxNOT_FOUND)
      return {};
   const auto layout = name.Mid(separator + 1);
   if (layout != wxT("mono") && layout != wxT("stereo") &&
       layout != wxT("lr") && layout != wxT("ms"))
      return {};
   const auto family = name.Left(separator);
   if (family == wxT("para_equalizer_x8") || family == wxT("para_equalizer_x16") ||
       family == wxT("para_equalizer_x32"))
      return {fftGrid, 12};
#if USE_LV2
   if (family == wxT("gate") || family == wxT("compressor") ||
       family == wxT("mb_gate") || family == wxT("mb_compressor")) {
      const auto *effect = dynamic_cast<const LV2EffectBase *>(state.GetEffect());
      const auto *values = settings.cast<LV2EffectSettings>();
      if (!effect || !values || values->values.size() != effect->mPorts.mControlPorts.size())
         return {};
      double settle = 30;
      for (size_t i = 0; i < values->values.size(); ++i) {
         const auto &port = *effect->mPorts.mControlPorts[i];
         const auto value = values->values[i];
         if (!port.mIsInput || value == 0)
            continue;
         const auto &symbol = port.mSymbol;
         if (symbol == wxT("sct") || symbol.StartsWith(wxT("sct_")) ||
             symbol == wxT("lk2in") || symbol == wxT("lk2sc") ||
             port.mName.StartsWith(wxT("Link ->")))
            return {};
         // Internal dynamics may run on a worker even when they must
         // run continuously. A held envelope has no finite settling time.
         if (!workerOnly && family == wxT("compressor")) {
            if (symbol == wxT("nf") || symbol.StartsWith(wxT("nf_")))
               return {};
            if (symbol == wxT("rt") || symbol.StartsWith(wxT("rt_")) ||
                symbol == wxT("at") || symbol.StartsWith(wxT("at_"))) {
               if (!std::isfinite(value) || value < 0 || value > 30000)
                  return {};
               settle = std::max(settle, 2.0 + 20.0 * value / 1000.0);
            }
         }
      }
      return {fftGrid, settle};
   }
#endif
   return {};
}

std::vector<PreviewSpan> PreviewSpans(const WaveTrack &track, const Mixer::Stages &effects,
   size_t limit, size_t frames, double startTime, bool fillTrailingSilence = true,
   const std::vector<SilenceRule> &rules = {}, bool scanSilentBlocks = false)
{
   const auto rate = track.GetRate();
   double settledSeconds = 10.0;
   for (const auto &rule : rules)
      settledSeconds = std::max(settledSeconds, rule.seconds);
   const auto guard = static_cast<size_t>(std::ceil(settledSeconds * rate));
   const std::vector<PreviewSpan> whole{{0, frames}};
   size_t period = 1;
   for (size_t index = 0; index < limit; ++index) {
      const auto &settings = effects[index].settings;
      if (PreviewPeakGain::Read(settings) ||
          (rate >= 16000 && settings.cast<EffectBassTrebleSettings>()))
         continue;
      if (const auto *eq = settings.cast<EffectFourBandSettings>()) {
         const auto safeFrequency = [rate](bool enabled, double gain, double frequency) {
            return !enabled || gain == 0 || (frequency >= 20 && frequency <= 0.45 * rate);
         };
         if (safeFrequency(eq->mBassEnabled, eq->mBass, eq->mBassHz) &&
             safeFrequency(eq->mTrebleEnabled, eq->mTreble, eq->mTrebleHz) &&
             safeFrequency(eq->mLowMidEnabled, eq->mLowMid, eq->mLowMidHz) &&
             safeFrequency(eq->mHighMidEnabled, eq->mHighMid, eq->mHighMidHz) &&
             eq->mLowMidQ <= 4 && eq->mHighMidQ <= 4)
            continue;
         return whole;
      }
      const auto rule = rules.empty() ? SilenceRule{} : rules[index];
      const auto effectPeriod = rule.period ? rule.period :
         RealtimeNoiseReduction::IsNoiseReduction(settings) ? RealtimeNoiseReduction::hop :
         LegacyLimiter::PreviewSilencePeriod(settings, rate);
      if (!effectPeriod)
         return whole;
      const auto multiplier = effectPeriod / std::gcd(period, effectPeriod);
      // The restart grid can be longer than the settling window when
      // effects have different hop sizes. Keep it if it fits the timeline.
      if (multiplier > frames / period)
         return whole;
      period *= multiplier;
   }

   const auto origin = std::llround(startTime * rate);
   const auto toFrame = [&](double time) {
      return static_cast<size_t>(std::clamp(std::llround(time * rate) - origin,
         0LL, static_cast<long long>(frames)));
   };
   std::vector<PreviewSpan> clips;
   for (const auto channel : track.Channels())
      for (const auto &clip : channel->GetTrack().GetClips()) {
         const auto first = toFrame(clip->GetPlayStartTime());
         const auto last = toFrame(clip->GetPlayEndTime());
         if (first >= last)
            continue;
         const auto *sequence = clip->GetSequence(0);
         if (!scanSilentBlocks || clip->GetStretchRatio() != 1.0 ||
             clip->GetRate() != rate || sequence->GetAppendBufferLen()) {
            clips.push_back({first, last});
            continue;
         }
         // Preview PCM uses SQLite silent sample blocks for exact zeros.
         // Preserve ordinary blocks, including any residual effect tails.
         for (const auto &block : sequence->GetBlockArray()) {
            if (block.sb->GetBlockID() <= 0)
               continue;
            const auto offset = clip->GetSequenceStartTime() +
               block.start.as_double() / rate;
            const auto blockFirst = std::max(first, toFrame(offset));
            const auto blockLast = std::min(last,
               toFrame(offset + static_cast<double>(block.sb->GetSampleCount()) / rate));
            if (blockFirst < blockLast)
               clips.push_back({blockFirst, blockLast});
         }
      }
   std::sort(clips.begin(), clips.end(),
      [](const auto &a, const auto &b) { return a.start < b.start; });

   std::vector<PreviewSpan> spans{{0, 0}};
   for (const auto clip : clips) {
      const auto paddedStart = clip.start > guard ? clip.start - guard : 0;
      const auto first = paddedStart - paddedStart % period;
      const auto last = clip.end + std::min(guard, frames - clip.end);
      if (first > spans.back().end && first - spans.back().end >= guard)
         spans.push_back({first, last});
      else
         spans.back().end = std::max(spans.back().end, last);
   }
   if (fillTrailingSilence)
      spans.back().end = frames;
   return spans;
}

// Coalesce mixer chunks into ordinary sample blocks. At most one completed
// block per channel is kept for comparison with the next stage in this pass.
struct PreviewWriter {
   WaveClip *dest{};
   const BlockArray *source{}, *replayed{};
   bool spareWorker{};
   size_t replayStart{}, replayEnd{};
   PreviewWriter *parent{};
   size_t capacity{}, written{}, lastStart{};
   std::vector<float> pending, last;
   std::vector<SampleBlockPtr> parts;
   bool nonzero{};
   size_t firstData{}, lastData{};

   void Flush(SampleBlockFactory &factory, Sequence::PreviewScope &views, size_t &bytes)
   {
      const auto n = pending.size();
      if (!n)
         return;
      ProjectFileIO::PreviewWrite writing{spareWorker};
      parts.clear();
      // A mixer chunk may straddle a block boundary. Its tail
      // (or just one side of a stereo pair) can still be silence.
      if (!nonzero || std::all_of(pending.begin(), pending.end(),
            [](float x) { return x == 0.0f && !std::signbit(x); }))
         parts.push_back(factory.CreateSilent(n, floatSample));
      else if (parent && parent->lastStart == written && parent->last.size() == n &&
               !std::memcmp(parent->last.data(), pending.data(), n * sizeof(float)))
         parts = parent->parts;
      // A whole aligned block inside an unchanged independent span
      // already came from this exact checkpoint. Do not write it again.
      if (parts.empty() && replayed && written >= replayStart && written + n <= replayEnd) {
         const auto it = std::lower_bound(replayed->begin(), replayed->end(), written,
            [](const SeqBlock &b, size_t pos) { return b.start.as_size_t() < pos; });
         if (it != replayed->end() && it->start.as_size_t() == written &&
             it->sb->GetSampleCount() == n)
            parts.push_back(it->sb);
      }
      if (parts.empty() && source) {
         const auto it = std::lower_bound(source->begin(), source->end(), written,
            [](const SeqBlock &b, size_t pos) { return b.start.as_size_t() < pos; });
         if (it != source->end() && it->start.as_size_t() == written &&
             it->sb->GetSampleCount() == n)
            parts = views.Reuse(it->sb, pending.data(), n, factory, bytes);
      }
      if (parts.empty()) {
         // Keep long leading/trailing gaps virtual even in a partial
         // block. Fold small fragments into the data to bound metadata.
         const auto left = firstData >= 4096 ? firstData : 0;
         const auto right = n - lastData >= 4096 ? lastData : n;
         if (left)
            parts.push_back(factory.CreateSilent(left, floatSample));
         parts.push_back(factory.Create(reinterpret_cast<constSamplePtr>(pending.data() + left),
            right - left, floatSample));
         bytes += (right - left) * sizeof(float);
         if (right != n)
            parts.push_back(factory.CreateSilent(n - right, floatSample));
      }
      for (const auto &part : parts)
         dest->GetSequence(0)->AppendSharedBlock(part, floatSample);
      lastStart = written;
      written += n;
      last.swap(pending);
      pending.clear();
      nonzero = false;
   }

   void Append(const float *p, size_t count, SampleBlockFactory &factory,
      Sequence::PreviewScope &views, size_t &bytes)
   {
      while (count) {
         if (!p && pending.empty() && count >= capacity) {
            dest->GetSequence(0)->AppendSharedBlock(factory.CreateSilent(capacity, floatSample), floatSample);
            written += capacity;
            count -= capacity;
            continue;
         }
         if (pending.capacity() < capacity)
            pending.reserve(capacity);
         const auto n = std::min(capacity - pending.size(), count);
         if (p) {
            if (!nonzero)
               firstData = pending.size();
            pending.insert(pending.end(), p, p + n);
            lastData = pending.size();
            nonzero = true;
            p += n;
         }
         else
            pending.insert(pending.end(), n, 0.0f);
         count -= n;
         if (pending.size() == capacity)
            Flush(factory, views, bytes);
      }
   }
};

void IncludePreviewSilence(TrackWaveformPreview &output, size_t count)
{
   for (auto &levels : output.channels) {
      auto &buckets = levels.front();
      size_t frame = output.frames;
      for (auto remaining = count; remaining > 0;) {
         const auto within = frame % output.resolution;
         if (!within)
            buckets.emplace_back();
         const auto length = std::min(remaining, output.resolution - within);
         Include(buckets.back(), {0, 0, 0, length});
         frame += length;
         remaining -= length;
      }
   }
   output.frames += count;
}

// Each stage belongs to one lane for the whole pass. Only private waveform
// summaries and meters move off the owner thread. Mixer buffers are borrowed
// until the observer returns, so queued jobs must own their samples.
void MeasurePreview(TrackWaveformPreview &output, EBUR128 &meter,
   const float *const *samples, size_t count)
{
   if (!samples) {
      IncludePreviewSilence(output, count);
      meter.SkipSettledSilence(count);
      return;
   }
   const auto channels = output.channels.size();
   for (size_t start = 0; start < count; ) {
      const auto offset = (output.frames + start) % output.resolution;
      const auto end = start + std::min(count - start, output.resolution - offset);
      for (size_t c = 0; c < channels; ++c) {
         auto &buckets = output.channels[c].front();
         if (!offset)
            buckets.emplace_back();
         auto &peak = buckets.back();
         if (!peak.samples)
            peak.minimum = peak.maximum = samples[c][start];
         for (auto i = start; i < end; ++i) {
            const auto x = samples[c][i];
            peak.minimum = std::min(peak.minimum, x);
            peak.maximum = std::max(peak.maximum, x);
            peak.sumSquares += double(x) * x;
         }
         peak.samples += end - start;
         output.fullPeak = std::max({output.fullPeak, std::abs(peak.minimum),
            std::abs(peak.maximum)});
      }
      start = end;
   }
   for (size_t i = 0; i < count; ++i) {
      for (size_t c = 0; c < channels; ++c)
         meter.ProcessSampleFromChannel(samples[c][i], c);
      meter.NextSample();
   }
   output.frames += count;
}

class PreviewAnalysis final {
   struct Block {
      TrackWaveformPreview *output{};
      EBUR128 *meter{};
      size_t count{};
      std::vector<float> data;
      std::vector<const float *> channels;
   };
   std::array<Block, 4> blocks;
   std::mutex mutex;
   std::condition_variable ready;
   size_t front{}, used{};
   bool stopping{};
   std::exception_ptr error;
   std::thread thread;

   void Run()
   {
      std::unique_lock lock{mutex};
      for (;;) {
         ready.wait(lock, [&] { return stopping || used; });
         if (stopping)
            return;
         auto &block = blocks[front];
         lock.unlock();
         try {
            MeasurePreview(*block.output, *block.meter,
               block.channels.empty() ? nullptr : block.channels.data(), block.count);
         }
         catch (...) {
            lock.lock();
            error = std::current_exception();
            ready.notify_all();
            return;
         }
         lock.lock();
         front = (front + 1) % blocks.size();
         --used;
         ready.notify_one();
      }
   }

public:
   PreviewAnalysis() : thread{[this] { Run(); }} {}
   ~PreviewAnalysis()
   {
      {
         std::lock_guard lock{mutex};
         stopping = true;
      }
      ready.notify_one();
      thread.join();
   }

   void Submit(TrackWaveformPreview &output, EBUR128 &meter,
      const float *const *samples, size_t count)
   {
      std::unique_lock lock{mutex};
      ready.wait(lock, [&] { return error || used < blocks.size(); });
      if (error)
         std::rethrow_exception(error);
      auto &block = blocks[(front + used) % blocks.size()];
      block.output = &output;
      block.meter = &meter;
      block.count = count;
      block.channels.clear();
      if (samples) {
         block.data.resize(output.channels.size() * count);
         for (size_t c = 0; c < output.channels.size(); ++c) {
            auto *dest = block.data.data() + c * count;
            std::copy_n(samples[c], count, dest);
            block.channels.push_back(dest);
         }
      }
      ++used;
      ready.notify_one();
   }

   void Finish()
   {
      std::unique_lock lock{mutex};
      ready.wait(lock, [&] { return error || !used; });
      if (error)
         std::rethrow_exception(error);
   }
};

}

bool TrackWaveformPreview::Generate(WaveTrack &track, size_t resolution,
   std::optional<size_t> throughRow, const std::function<void()> &onUpdate,
   Diagnostics *report)
{
   Diagnostics local;
   auto &stats = report ? *report : local;
   stats = {};
   const auto name = track.GetName();
   const auto start = std::chrono::steady_clock::now();
   wxLogMessage("Preview: %s starting (%zu samples per bucket)", name, resolution);
   bool ok{};
   try {
      ok = GenerateMeasured(track, resolution, throughRow, onUpdate, stats);
   }
   catch (...) {
      wxLogMessage("Preview: %s failed with an exception", name);
      throw;
   }
   const double elapsed = std::chrono::duration<double>(
      std::chrono::steady_clock::now() - start).count();
   if (ok)
      wxLogMessage("Preview: %s complete in %.2f s, %zu stages reused, %zu built, "
         "%.2f MiB new PCM, %.1fx realtime (including cache hits)", name,
         elapsed, stats.reused, stats.built, stats.pcmBytes / 1048576.0,
         elapsed > 0 ? stats.audioSeconds / elapsed : 0.0);
   else
      wxLogMessage("Preview: %s %s after %.2f s (%s)", name,
         stats.cancelled ? wxT("cancelled") : wxT("failed"), elapsed, stats.reason);
   return ok;
}

bool TrackWaveformPreview::GenerateMeasured(WaveTrack &track, size_t resolution,
   std::optional<size_t> throughRow, const std::function<void()> &onUpdate,
   Diagnostics &stats)
{
   const auto fail = [&](const wxString &reason) {
      stats.reason = reason;
      return false;
   };
   stats.audioSeconds = track.GetEndTime() - track.GetStartTime();
   auto [cache, project] = GetCache(track);
   if (!cache || cache->progress || track.GetEndTime() <= track.GetStartTime())
      return fail("cache unavailable, busy or empty track");

   TrackStages stages;
   stages.requestedResolution = resolution;
   auto effects = GetEffectStages(track, &stages.rows);
   if (effects.empty()) {
      Clear(track);
      return fail("no enabled stages");
   }

   size_t limit = effects.size();
   if (throughRow) {
      const auto endStage = std::find(stages.rows.begin(), stages.rows.end(), *throughRow);
      if (endStage == stages.rows.end())
         return fail("requested stage unavailable");
      limit = static_cast<size_t>(endStage - stages.rows.begin()) + 1;
      stages.rows.resize(limit);
   }

   TrackWaveformPreview result;
   result.resolution = resolution;
   result.rate = track.GetRate();
   result.start = track.GetStartTime();
   result.end = track.GetEndTime();
   const auto originalSignature = Signature(track, throughRow);
   // A lone Invert can draw directly from the existing source waveform.
   if (effects.size() == 1 && dynamic_cast<const EffectInvert *>(
         RealtimeEffectList::Get(track).GetStateAt(stages.rows.front())->GetEffect())) {
      result.row = stages.rows.front();
      // This stage draws the live source, so clip changes need no cache invalidation.
      result.signature = Signature(track, result.row, false, true);
      result.sourceInverted = true;
      stages.outputs.push_back(std::move(result));
      stages.audio.resize(1);
      cache->entries.insert_or_assign(track.GetId(), std::move(stages));
      SelectStage(track, 1);
      stats.built = 1;
      wxLogMessage("Preview: %s Invert uses the source waveform", track.GetName());
      return true;
   }

   const auto &previewChain = RealtimeEffectList::Get(track);
   std::vector<SilenceRule> rules;
   rules.reserve(limit);
   bool needsMixOrigin = false;
   for (size_t index = 0; index < limit; ++index) {
      const auto state = previewChain.GetStateAt(stages.rows[index]);
      rules.push_back(EffectSilenceRule(*state, effects[index].settings));
      needsMixOrigin |= !CanStartAfterSilence(*state);
   }
   const auto toSample = [rate = result.rate](double time) {
      return std::llround(time * rate);
   };
   const auto spanPlan = [&](double start) {
      const auto frames = static_cast<size_t>(toSample(result.end) - toSample(start));
      return PreviewSpans(track, effects, limit, frames, start, true, rules);
   };
   auto spans = spanPlan(result.start);
   if (needsMixOrigin) {
      auto projectStart = result.start;
      for (const auto *source : TrackList::Get(*project).Any<const WaveTrack>())
         if (source->GetStartTime() < source->GetEndTime())
            projectStart = std::min(projectStart, source->GetStartTime());
      const auto leading = toSample(result.start) - toSample(projectStart);
      if (leading > 0) {
         auto aligned = spanPlan(projectStart);
         const auto firstAudio = std::find_if(aligned.begin(), aligned.end(),
            [](const PreviewSpan &span) { return span.start < span.end; });
         // Use the project origin if the extra lead-in is short, or if
         // the span planner can skip most of it on the effects' grid.
         constexpr double maxExtraSeconds = 10.0;
         const auto skipped = firstAudio == aligned.end() ? 0 : firstAudio->start;
         if (leading <= maxExtraSeconds * result.rate ||
             skipped >= static_cast<size_t>(leading / 2)) {
            result.start = projectStart;
            spans = std::move(aligned);
         }
      }
   }

   result.channels.resize(track.NChannels());
   const auto expected = static_cast<unsigned long long>(
      std::ceil((result.end - result.start) * result.rate));
   // Bound the new summaries for a long track with many stages.
   constexpr size_t fineSummaryBudget = 128 * 1024 * 1024;
   while ((expected / result.resolution + 1) * result.channels.size()
          * limit * sizeof(Peak) > fineSummaryBudget)
      result.resolution *= 2;

   for (auto &levels : result.channels)
      levels.emplace_back();
   stages.outputs.assign(limit, result);
   stages.audio.resize(limit);
   std::vector<bool> invertStages(limit);
   for (size_t index = 1; index < limit; ++index)
      invertStages[index] = dynamic_cast<const EffectInvert *>(
         previewChain.GetStateAt(stages.rows[index])->GetEffect()) != nullptr;

   const auto virtualStage = [&](size_t index) {
      return index != 0 && (invertStages[index] ||
         PreviewPeakGain::ReadNormalization(effects[index].settings).has_value());
   };

   using Retention = RealtimeEffectList::Retention;
   const auto retention = previewChain.PreviewRetention();
   size_t lastPhysical = limit - 1;
   while (lastPhysical && virtualStage(lastPhysical))
      --lastPhysical;
   const auto keepAudio = [&](size_t index) {
      return retention == Retention::All ||
         (retention == Retention::Last && index == lastPhysical);
   };
   const auto trim = [&](TrackStages &entry) {
      for (size_t i = 0; i < entry.audio.size(); ++i)
         if (!keepAudio(i))
            entry.audio[i].reset();
      // Other owners (e.g. an ongoing audition) can keep discarded
      // audio alive. Keep fine detail only for retained checkpoints.
      for (auto &out : entry.outputs)
         if (out.detail) {
            const auto owner = out.detail->audio.lock();
            if (!owner || std::find(entry.audio.begin(), entry.audio.end(), owner) == entry.audio.end())
               out.detail.reset();
         }
   };
   // A missing physical checkpoint does not invalidate the waveform. Rewind
   // only when a later edit needs audio that wasn't retained.
   size_t firstStage{}, sourceStage{}; // sourceStage is one past the cached stage.
   if (const auto *previous = FindStages(track);
       previous && previous->requestedResolution == resolution) {
      while (firstStage < stages.rows.size() && firstStage < previous->outputs.size()) {
         const auto &output = previous->outputs[firstStage];
         if (output.sourceInverted || output.row != stages.rows[firstStage] ||
             toSample(output.start) != toSample(result.start) || output.IsStale(track))
            break;
         // Older rail previews could be signed with a gain calculated
         // before the parent changed. Stop reuse at the first such row.
         if (firstStage) {
            const auto &settings = effects[firstStage].settings;
            if (const auto target = PreviewPeakGain::ReadNormalization(settings)) {
               const auto &parent = previous->outputs[firstStage - 1];
               const auto gain = PreviewPeakGain::RequiredGain(
                  *target, parent.AbsolutePeak(), parent.loudness);
               if (gain && PreviewPeakGain::NeedsRefresh(*PreviewPeakGain::Read(settings), *gain))
                  break;
            }
         }
         if (!virtualStage(firstStage)) {
            if (firstStage < previous->audio.size() && previous->audio[firstStage]) {
               stages.audio[firstStage] = previous->audio[firstStage];
               sourceStage = firstStage + 1;
            }
            else if (keepAudio(firstStage))
               break;
         }
         ++firstStage;
      }
      if (firstStage < limit) {
         auto reusable = sourceStage;
         while (reusable < firstStage && virtualStage(reusable))
            ++reusable;
         firstStage = reusable;
      }
      // A full cache hit only selects the rail. Avoid duplicating potentially
      // hundreds of MiB of waveform levels just to throw them away.
      if (firstStage && firstStage < limit) {
         std::copy_n(previous->outputs.begin(), firstStage, stages.outputs.begin());
         // Keep the input map only if the full first pass is still valid.
         // A rebuilt prefix must never inherit an old clip identity map.
         size_t physical{};
         while (physical < limit && !virtualStage(physical))
            ++physical;
         if (firstStage >= physical) {
            stages.firstPassSignature = previous->firstPassSignature;
            stages.spanInputs = previous->spanInputs;
         }
      }
   }
   stats.reused = firstStage;
   stats.built = limit - firstStage;
   wxLogMessage("Preview: %s reusing %zu of %zu stages", track.GetName(), firstStage, limit);
   if (firstStage == limit) {
      auto &entry = cache->entries.at(track.GetId());
      entry.rows.resize(limit);
      entry.outputs.resize(limit);
      entry.audio.resize(limit);
      trim(entry);
      SelectStage(track, limit);
      return true;
   }

   std::vector<double> dsp(limit);
   std::vector<size_t> bytes(limit);
   std::vector<wxString> names;
   for (const auto row : stages.rows) {
      const auto state = previewChain.GetStateAt(row);
      const auto *effect = state ? state->GetEffect() : nullptr;
      names.push_back(effect ? effect->GetName().Translation() : wxString{"Unknown"});
   }
   if (toSample(result.start) < toSample(track.GetStartTime()))
      wxLogMessage("Preview: %s aligned to project audio start %.3f s", track.GetName(), result.start);

   for (size_t index = firstStage; index < stages.outputs.size(); ++index)
      if (!virtualStage(index))
         for (auto &levels : stages.outputs[index].channels)
            levels.front().reserve(expected / result.resolution + 1);

   auto *toolbar = OperationsToolBar::Get(*project);
   auto progress = toolbar ? toolbar->StartEffectProgress(XO("Generating Preview"),
      track.GetName().empty() ? XO("Audio track") : Verbatim(track.GetName()),
      BasicUI::ProgressShowCancel, true, false, true) : nullptr;
   if (!progress) {
      BasicUI::ShowMessageBox(XO("The Operations toolbar is busy. Try again when the current operation finishes."));
      return fail("operations toolbar busy");
   }

   cache->previewing = track.GetId();
   cache->progress.emplace();
   struct ResetProgress {
      std::optional<Progress> &value;
      ~ResetProgress() { value.reset(); }
   } resetProgress{cache->progress};
   const auto started = std::chrono::steady_clock::now();

   // Polling lets the UI edit the live track list. Render a private snapshot.
   const auto original = track.SharedPointer<WaveTrack>();
   const auto snapshot = track.Duplicate();
   const auto *source = *snapshot->Any<const WaveTrack>().begin();
   std::vector<std::pair<size_t, double>> updatedGains;
   size_t totalPasses{};
   for (size_t index = firstStage; index < limit; ++index)
      if (!virtualStage(index) && (index + 1 == limit || virtualStage(index + 1)))
         ++totalPasses;
   const auto timelineFrames = static_cast<size_t>(
      std::llround(result.end * result.rate) - std::llround(result.start * result.rate));
   const bool skipGaps = spans.size() > 1;
   std::vector<bool> reuseSpan(spans.size());
   std::vector<TrackListHolder> reusableAudio;
   // Reuse only restart boundaries already chosen by PreviewSpans. Never
   // cut a continuous song into arbitrary pieces. An edit can also move,
   // add or remove a clip, so match both ends plus all contributing inputs.
   if (skipGaps && firstStage == 0) {
      size_t physical{};
      while (physical < limit && !virtualStage(physical))
         ++physical;
      stages.firstPassSignature = Signature(track, stages.rows[physical - 1], false, true);
      const auto *previous = FindStages(track);
      const bool compatible = previous && previous->audio.size() >= physical &&
         previous->outputs.size() >= physical && previous->rows.size() >= physical &&
         std::equal(stages.rows.begin(), stages.rows.begin() + physical, previous->rows.begin()) &&
         previous->firstPassSignature == stages.firstPassSignature &&
         previous->outputs.front().channels.size() == result.channels.size() &&
         toSample(previous->outputs.front().start) == toSample(result.start) &&
         std::all_of(previous->audio.begin(), previous->audio.begin() + physical,
            [](const auto &audio) { return static_cast<bool>(audio); });

      const auto origin = toSample(result.start);
      size_t c{};
      for (const auto channel : source->Channels()) {
         for (const auto &clip : channel->GetTrack().GetClips()) {
            const auto start = toSample(clip->GetPlayStartTime()) - origin;
            const auto end = toSample(clip->GetPlayEndTime()) - origin;
            const auto pos = std::upper_bound(spans.begin(), spans.end(), start,
               [](long long first, const PreviewSpan &span) {
                  return first < static_cast<long long>(span.end);
               });
            if (pos == spans.end() || end <= static_cast<long long>(pos->start))
               continue;
            XMLStringWriter writer;
            writer.StartTag("input");
            writer.WriteAttr("channel", c);
            writer.WriteAttr("identity", clip->GetAudioIdentity());
            writer.WriteAttr("rate", clip->GetRate());
            writer.WriteAttr("offset", clip->GetSequenceStartTime(), 17);
            writer.WriteAttr("left", clip->GetTrimLeft(), 17);
            writer.WriteAttr("right", clip->GetTrimRight(), 17);
            writer.WriteAttr("stretch", clip->GetStretchRatio(), 17);
            writer.WriteAttr("gain", clip->GetClipGain(), 17);
            clip->GetEnvelope()->WriteXML(writer);
            writer.EndTag("input");
            for (auto it = pos; it != spans.end() && static_cast<long long>(it->start) < end; ++it)
               stages.spanInputs[{it->start, it->end}] += static_cast<const wxString &>(writer);
         }
         ++c;
      }
      if (compatible) {
         size_t reused{};
         for (size_t i = 0; i < spans.size(); ++i) {
            const auto key = std::make_pair(spans[i].start, spans[i].end);
            const auto old = previous->spanInputs.find(key);
            const auto now = stages.spanInputs.find(key);
            if (old != previous->spanInputs.end() && now != stages.spanInputs.end() &&
                old->second == now->second && key.second <= previous->outputs.front().frames) {
               reuseSpan[i] = true;
               ++reused;
            }
         }
         if (reused) {
            reusableAudio.assign(previous->audio.begin(), previous->audio.begin() + physical);
            wxLogMessage("Preview: %s reusing %zu independent spans on first pass",
               track.GetName(), reused);
         }
      }
   }
   // Drop only stale PCM. Unchanged spans have already pinned the inputs
   // they need and savedBlocks separately protects the committed document.
   const auto old = cache->entries.find(track.GetId());
   if (old != cache->entries.end()) {
      auto &entry = old->second;
      for (size_t i = firstStage; i < entry.audio.size(); ++i)
         if (entry.outputs[i].IsStale(track)) {
            entry.audio[i].reset();
            entry.outputs[i].detail.reset();
         }
   }
   const auto mix = cache->mixCheckpoints.find(track.GetId());
   if (mix != cache->mixCheckpoints.end() && mix->second.signature != Signature(track))
      cache->mixCheckpoints.erase(mix);
   size_t workFrames = expected;
   if (skipGaps) {
      workFrames = 0;
      for (const auto span : spans)
         workFrames += span.end - span.start;
      wxLogMessage("Preview: %s skipping %.2f s of timeline per pass",
         track.GetName(), (timelineFrames - workFrames) / result.rate);
   }
   double nextLog = 15.0;
   size_t pass{};
   for (size_t begin = firstStage; begin < limit; ) {
      auto boundary = begin;
      while (boundary < limit && !virtualStage(boundary))
         ++boundary;
      if (boundary > begin) {
         wxLogMessage("Preview: %s pass %zu/%zu, stages %zu-%zu (%s to %s)",
            track.GetName(), pass + 1, static_cast<size_t>(totalPasses),
            begin + 1, boundary, names[begin], names[boundary - 1]);
         auto &activity = *cache->progress;
         activity.firstRow = stages.rows[begin];
         activity.lastRow = stages.rows[boundary - 1];
         const auto state = RealtimeEffectList::Get(track).GetStateAt(activity.lastRow);
         if (const auto *effect = state ? state->GetEffect() : nullptr)
            progress->SetMessage(XO("%s · %s").Format(track.GetName(), effect->GetName()));
         std::vector<std::unique_ptr<EBUR128>> meters;
         for (auto index = begin; index < boundary; ++index) {
            meters.push_back(std::make_unique<EBUR128>(result.rate, result.channels.size()));
            // Only a subsequent pass needs a temporary normalization input.
            if (!keepAudio(index) && !(index + 1 == boundary && boundary < lastPhysical))
               continue;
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
         Sequence::PreviewScope views;
         const auto width = result.channels.size();
         std::vector<PreviewWriter> writers((boundary - begin) * width);
         std::vector<size_t> pendingSilence(boundary - begin);
         constexpr double meterSettleSeconds = 2.0;
         auto &factory = *WaveTrackFactory::Get(*project).GetSampleBlockFactory();
         for (size_t i = begin; i < boundary; ++i) {
            if (!stages.audio[i])
               continue;
            auto *dest = *stages.audio[i]->Any<WaveTrack>().begin();
            for (size_t c = 0; c < width; ++c) {
               const auto slot = (i - begin) * width + c;
               auto &writer = writers[slot];
               writer.dest = dest->GetChannel(c)->GetTrack().GetClips().front().get();
               writer.parent = i > begin ? &writers[slot - width] : nullptr;
               writer.capacity = writer.dest->GetSequence(0)->GetMaxBlockSize();
               const auto &clips = input->GetChannel(c)->GetTrack().GetClips();
               if (clips.size() == 1 && clips.front()->GetRate() == result.rate &&
                   clips.front()->GetStretchRatio() == 1.0 &&
                   toSample(clips.front()->GetSequenceStartTime()) == toSample(result.start) &&
                   clips.front()->GetSequence(0)->GetSampleFormats().Stored() == floatSample)
                  writer.source = &clips.front()->GetSequence(0)->GetBlockArray();
            }
         }
         const auto write = [&](size_t i, size_t c, const float *data, size_t count) {
            auto &writer = writers[(i - begin) * width + c];
            if (writer.dest)
               writer.Append(data, count, factory, views, bytes[i]);
         };
         const auto limitWorkers = static_cast<size_t>(OperationsToolBar::OfflineWorkerLimit());
         const auto helpers = std::min(limitWorkers - 1, boundary - begin);
         for (auto &writer : writers)
            writer.spareWorker = limitWorkers > helpers + 1;
         std::vector<std::unique_ptr<PreviewAnalysis>> workers;
         for (size_t i = 0; i < helpers; ++i)
            workers.emplace_back(std::make_unique<PreviewAnalysis>());
         wxLogMessage("Preview: %s processing on owner thread with %zu analysis workers (limit %zu)",
            track.GetName(), helpers, limitWorkers);
         const auto measure = [&](size_t index, const float *const *data, size_t n) {
            auto &out = stages.outputs[index];
            auto &meter = *meters[index - begin];
            if (workers.empty())
               MeasurePreview(out, meter, data, n);
            else
               workers[(index - begin) % workers.size()]->Submit(out, meter, data, n);
         };
         std::vector<const float *> pointers(result.channels.size());
         const auto observe = [&](size_t stage, const auto &samplesForChannel, size_t count) {
            if (stage < begin)
               return;
            auto &pending = pendingSilence[stage - begin];
            bool silent = true;
            for (size_t channel = 0; channel < result.channels.size() && silent; ++channel) {
               const auto *samples = samplesForChannel(channel);
               silent = std::all_of(samples, samples + count, [](float sample) { return sample == 0; });
            }
            const auto fastMeter = silent && pending >= meterSettleSeconds * result.rate;
            pending = silent ? pending + count : 0;
            for (size_t c = 0; c < width; ++c)
               write(stage, c, silent ? nullptr : samplesForChannel(c), count);
            if (!fastMeter)
               for (size_t c = 0; c < pointers.size(); ++c)
                  pointers[c] = samplesForChannel(c);
            measure(stage, fastMeter ? nullptr : pointers.data(), count);
         };
         size_t frames{}, worked{};
         const auto advance = [&](size_t count) {
            frames += count;
            worked += count;
            const auto completed = pass * workFrames + std::min(worked, workFrames);
            const auto total = totalPasses * workFrames;
            activity.fraction = total ? static_cast<double>(completed) / total : 0.0;
            const auto elapsed = std::chrono::duration<double>(
               std::chrono::steady_clock::now() - started).count();
            if (elapsed >= 1.0 && activity.fraction > 0.0)
               activity.etaSeconds = static_cast<int>(std::min(86400.0,
                  elapsed * (1.0 - activity.fraction) / activity.fraction));
            if (elapsed >= nextLog) {
               wxLogMessage("Preview: %s %.1f%% after %.1f s (pass %zu/%zu)",
                  track.GetName(), activity.fraction * 100, elapsed, pass + 1,
                  static_cast<size_t>(totalPasses));
               nextLog = elapsed + 15.0;
            }
            const auto status = progress->Poll(completed, total);
            if (status != BasicUI::ProgressResult::Success) {
               stats.cancelled = status == BasicUI::ProgressResult::Cancelled ||
                  status == BasicUI::ProgressResult::Stopped;
               return fail(wxString::Format("pass %zu, %.1f%% complete", pass + 1,
                  activity.fraction * 100));
            }
            if (onUpdate)
               onUpdate();
            return true;
         };
         for (size_t spanIndex = 0; spanIndex < spans.size(); ++spanIndex) {
            const auto span = spans[spanIndex];
            if (span.start == span.end)
               continue;
            const auto gap = span.start > frames ? span.start - frames : 0;
            if (gap) {
               for (auto index = begin; index < boundary; ++index) {
                  pendingSilence[index - begin] += gap;
                  for (size_t c = 0; c < width; ++c)
                     write(index, c, nullptr, gap);
                  measure(index, nullptr, gap);
               }
               frames += gap;
            }
            const auto toTime = [&](size_t frame) {
               return (std::llround(result.start * result.rate) + static_cast<double>(frame)) /
                  result.rate;
            };
            if (begin == 0 && reuseSpan[spanIndex]) {
               for (size_t i = begin; i < boundary; ++i) {
                  const auto *audio = *reusableAudio[i]->Any<const WaveTrack>().begin();
                  for (size_t c = 0; c < width; ++c) {
                     auto &writer = writers[i * width + c];
                     writer.replayed = &audio->GetChannel(c)->GetTrack().GetClips().front()
                        ->GetSequence(0)->GetBlockArray();
                     writer.replayStart = span.start;
                     writer.replayEnd = span.end;
                  }
               }
               constexpr size_t block = 8192;
               std::vector<std::vector<float>> samples(result.channels.size(),
                  std::vector<float>(block));
               while (frames < span.end) {
                  const auto count = std::min(block, span.end - frames);
                  for (auto index = begin; index < boundary; ++index) {
                     const auto *audio = *reusableAudio[index]->Any<const WaveTrack>().begin();
                     const auto start = audio->TimeToLongSamples(toTime(frames));
                     for (size_t channel = 0; channel < samples.size(); ++channel)
                        if (!audio->GetChannel(channel)->GetFloats(samples[channel].data(), start, count))
                           return fail("cached audio read error");
                     observe(index, [&](size_t channel) { return samples[channel].data(); }, count);
                  }
                  if (!advance(count))
                     return false;
               }
               continue;
            }
            Mixer::Inputs inputs;
            inputs.emplace_back(StretchingSequence::Create(*input, input->GetClipInterfaces()),
               Mixer::Stages(effects.begin() + sourceStage, effects.begin() + boundary));
            inputs.back().observeTime = [&](size_t stage, double seconds) {
               dsp[sourceStage + stage] += seconds;
            };
            inputs.back().observeStage = [&](size_t stage, const AudioGraph::Buffers &buffers,
                                            size_t count) {
               observe(sourceStage + stage, [&](size_t channel) {
                  return buffers.Positions()[channel];
               }, count);
            };
            Mixer mixer{std::move(inputs), true, Mixer::WarpOptions{0.0, 0.0},
               skipGaps ? toTime(span.start) : result.start, skipGaps ? toTime(span.end) : result.end,
               static_cast<unsigned>(result.channels.size()), 8192, false,
               result.rate, floatSample, true, nullptr, false};
            if (!mixer.AllSourceEffectsInitialized())
               return fail(wxString::Format("effect initialization in pass %zu", pass + 1));
            while (const auto count = mixer.Process())
               if (!advance(count))
                  return false;
            if (skipGaps && frames != span.end)
               return fail("span length mismatch");
         }
         for (auto &worker : workers)
            worker->Finish();
         workers.clear();
         for (auto &writer : writers)
            writer.spareWorker = limitWorkers > 1;
         ++pass;
         if (!frames || frames + 1 < expected)
            return fail("incomplete render");
         for (auto index = begin; index < boundary; ++index) {
            auto &output = stages.outputs[index];
            if (output.frames != frames)
               return fail("stage length mismatch");
            if (stages.audio[index]) {
               for (size_t c = 0; c < width; ++c) {
                  auto &writer = writers[(index - begin) * width + c];
                  writer.Flush(factory, views, bytes[index]);
                  writer.dest->UpdateEnvelopeTrackLen();
                  if (writer.written != frames)
                     return fail("checkpoint length mismatch");
               }
               output.detail = std::make_shared<Detail>(stages.audio[index]);
            }
            stats.pcmBytes += bytes[index];
            wxLogMessage("Preview: %s stage %zu/%zu %s: %.3f s DSP, %.2f MiB new PCM",
               track.GetName(), index + 1, limit, names[index], dsp[index], bytes[index] / 1048576.0);
            output.row = stages.rows[index];
            // Match Loudness Normalization's default dual-mono convention.
            output.loudness = meters[index - begin]->IntegrativeLoudness() *
               (output.channels.size() == 1 ? 2.0 : 1.0);
         }
         if (sourceStage && !keepAudio(sourceStage - 1))
            stages.audio[sourceStage - 1].reset();
         sourceStage = boundary;
      }
      const auto virtualStart = std::chrono::steady_clock::now();
      if (boundary < limit && invertStages[boundary]) {
         stages.outputs[boundary] = InvertedPreview(
            stages.outputs[boundary - 1], stages.rows[boundary]);
      }
      else if (boundary < limit) {
         auto &settings = effects[boundary].settings;
         const auto normalization = *PreviewPeakGain::ReadNormalization(settings);
         const auto &input = stages.outputs[boundary - 1];
         if (const auto adjustment = PreviewPeakGain::RequiredGain(
               normalization, input.AbsolutePeak(), input.loudness)) {
            PreviewPeakGain::SetGain(settings, *adjustment);
            updatedGains.emplace_back(stages.rows[boundary], *adjustment);
         }
         // Reuse the unscaled audio checkpoint. The next batch runs this gain
         // before its first measured effect, with no extra PCM copy.
         stages.outputs[boundary] = ScaledPreview(input, stages.rows[boundary],
            *PreviewPeakGain::Read(settings));
      }
      if (boundary < limit)
         wxLogMessage("Preview: %s stage %zu/%zu %s: %.3f s virtual, shared PCM",
            track.GetName(), boundary + 1, limit, names[boundary],
            std::chrono::duration<double>(std::chrono::steady_clock::now() - virtualStart).count());
      begin = boundary + 1;
   }

   if (*TrackList::Get(*project).Find(original.get()) != original.get() ||
       originalSignature != Signature(track, throughRow))
      return fail("track removed or modified");

   auto &chain = RealtimeEffectList::Get(track);
   bool changed{};
   for (const auto &[row, gain] : updatedGains) {
      const auto state = chain.GetStateAt(row);
      auto settings = state->GetSettings();
      if (gain == 0.0) {
         // This virtual stage passed its input through unchanged. Remove
         // its rail stop before signing the remaining stages for the new chain.
         settings.extra.SetActive(false);
         const auto pos = std::find(stages.rows.begin(), stages.rows.end(), row);
         const auto index = pos - stages.rows.begin();
         stages.rows.erase(pos);
         stages.outputs.erase(stages.outputs.begin() + index);
         stages.audio.erase(stages.audio.begin() + index);
      }
      else if (PreviewPeakGain::Read(settings) == gain)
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
   trim(stages);
   stages.selected = stages.outputs.size();
   cache->entries.insert_or_assign(track.GetId(), std::move(stages));
   TrackPanel::Get(*project).RefreshTrack(&track);
   return true;
}

std::shared_ptr<TrackList> TrackWaveformPreview::RenderSparseExportSource(
   const WaveTrack &track, WaveTrackFactory &factory, double start, double end,
   size_t &processedStages, const std::function<bool(size_t, size_t)> &progress,
   const WaveTrack *checkpoint, size_t checkpointStages)
{
   processedStages = 0;
   const auto rate = track.GetRate();
   // Restrict reuse to whole, sample-aligned tracks and leave arbitrary
   // ranged cuts to the ordinary export mixer.
   if (start > track.GetStartTime() || end < track.GetEndTime() ||
       end <= start || std::abs(start * rate - std::round(start * rate)) > 1e-6 ||
       std::abs(end * rate - std::round(end * rate)) > 1e-6) {
      wxLogMessage("Sparse render: %s sparse preparation skipped: export range is cropped or not sample-aligned",
         track.GetName());
      return {};
   }

   const auto frames = static_cast<size_t>(std::llround(end * rate) -
      std::llround(start * rate));
   std::vector<size_t> rows;
   const auto effects = GetEffectStages(track, &rows);
   if (checkpointStages >= effects.size())
      return {};
   const auto &initialSource = checkpoint ? *checkpoint : track;
   auto preparedStages = checkpointStages;
   const auto &chain = RealtimeEffectList::Get(track);
   struct Pass {
      Mixer::Stages stages;
      std::vector<SilenceRule> rules;
      bool sparse{};
   };
   std::vector<Pass> passes;
   for (size_t index = checkpointStages; index < effects.size(); ++index) {
      const auto state = chain.GetStateAt(rows[index]);
      const auto rule = EffectSilenceRule(*state, effects[index].settings);
      const auto spans = PreviewSpans(initialSource, {effects[index]}, 1, frames, start, false,
         {rule}, checkpoint != nullptr);
      size_t work{};
      for (const auto &span : spans)
         work += span.end - span.start;
      const bool sparse = work && frames - work >= static_cast<size_t>(10 * rate);
      const auto *plugin = PluginManager::Get().GetPlugin(state->GetID());
      const auto &id = plugin ? plugin->GetPath() : state->GetID();
      wxLogMessage("Sparse render: %s stage %zu [%s]: %s, planned skip %.2f s",
         track.GetName(), index + 1, id,
         sparse ? wxT("sparse candidate") : wxT("continuous"),
         work ? (frames - work) / rate : 0.0);
      if (passes.empty() || passes.back().sparse != sparse)
         passes.push_back({{}, {}, sparse});
      passes.back().stages.push_back(effects[index]);
      passes.back().rules.push_back(rule);
   }
   // The final continuous group can run directly in the export mixer.
   if (!passes.empty() && !passes.back().sparse)
      passes.pop_back();

   TrackListHolder output;
   const auto *source = &initialSource;
   const auto toTime = [rate, origin = std::llround(start * rate)](size_t frame) {
      return (origin + static_cast<double>(frame)) / rate;
   };
   for (const auto &pass : passes) {
      const auto spans = pass.sparse
         ? PreviewSpans(*source, pass.stages, pass.stages.size(), frames, start, false, pass.rules, source == checkpoint)
         : std::vector<PreviewSpan>{{0, frames}};
      size_t work{};
      for (const auto &span : spans)
         work += span.end - span.start;
      auto next = factory.Create(track.NChannels(), floatSample, rate);
      auto *rendered = *next->Any<WaveTrack>().begin();
      const auto passStart = std::chrono::steady_clock::now();
      size_t completed{};
      auto *input = source;
      TrackListHolder padded;
      if (!spans.empty() && std::llround(toTime(spans.back().end) * rate) >
            std::llround(source->GetEndTime() * rate)) {
         // The mixer stops at the source end. Extend the temporary input
         // with a silent marker so it also processes the settling window.
         padded = source->Duplicate();
         auto *extended = *padded->Any<WaveTrack>().begin();
         const float zero = 0.0f;
         constSamplePtr samples[]{reinterpret_cast<constSamplePtr>(&zero)};
         for (const auto channel : extended->Channels()) {
            auto *marker = channel->GetTrack().CreateClip(toTime(spans.back().end - 1));
            marker->Append(samples, floatSample, 1, 1, floatSample);
            marker->Flush();
         }
         input = extended;
      }
      for (const auto &span : spans) {
         if (span.start == span.end)
            continue;
         Mixer::Inputs inputs;
         inputs.emplace_back(StretchingSequence::Create(*input, input->GetClipInterfaces()),
            pass.stages);
         Mixer mixer{std::move(inputs), true, Mixer::WarpOptions{0.0, 0.0},
            toTime(span.start), toTime(span.end), static_cast<unsigned>(track.NChannels()),
            8192, false, rate, floatSample, true, nullptr, false};
         if (!mixer.AllSourceEffectsInitialized())
            return {};
         std::vector<WaveClip *> clips;
         size_t spanFrames{};
         while (const auto count = mixer.Process()) {
            bool silent = true;
            for (size_t channel = 0; channel < track.NChannels() && silent; ++channel) {
               const auto *samples = reinterpret_cast<const float *>(mixer.GetBuffer(channel));
               silent = std::all_of(samples, samples + count, [](float sample) { return sample == 0; });
            }
            if (silent) {
               for (auto *clip : clips)
                  clip->Flush();
               clips.clear();
            }
            else {
               if (clips.empty())
                  for (const auto channel : rendered->Channels())
                     clips.push_back(channel->GetTrack().CreateClip(toTime(span.start + spanFrames)));
               for (size_t channel = 0; channel < clips.size(); ++channel) {
                  constSamplePtr samples[]{mixer.GetBuffer(channel)};
                  clips[channel]->Append(samples, floatSample, count, 1, floatSample);
               }
            }
            spanFrames += count;
            completed += count;
            if (!progress(std::min(completed, work), work))
               return {};
         }
         if (spanFrames != span.end - span.start) {
            wxLogMessage("Sparse render: %s preparation discarded: span produced %zu of %zu frames",
               track.GetName(), spanFrames, span.end - span.start);
            return {};
         }
         for (auto *clip : clips)
            clip->Flush();
      }
      // Preserve the ordinary mixer path if a stage silences the entire input.
      if (!rendered->GetNumClips()) {
         wxLogMessage("Sparse render: %s preparation discarded: pass produced no nonzero blocks",
            track.GetName());
         return {};
      }
      wxLogMessage("Sparse render: %s stages %zu-%zu prepared, skipped %.2f s of timeline in %.2f s",
         track.GetName(), preparedStages + 1, preparedStages + pass.stages.size(),
         (frames - work) / rate,
         std::chrono::duration<double>(std::chrono::steady_clock::now() - passStart).count());
      rendered->SetGain(track.GetGain());
      rendered->SetPan(track.GetPan());
      rendered->SetStereoPan(track.GetStereoPan());
      preparedStages += pass.stages.size();
      source = rendered;
      output = std::move(next);
   }
   if (output)
      processedStages = preparedStages;
   return output;
}

void TrackWaveformPreview::AppendMixCheckpointBlock(WaveTrack &audio,
   std::vector<WaveClip *> &clips, double time, const AudioGraph::Buffers &buffers, size_t count)
{
   ProjectFileIO::PreviewWrite writing;
   const auto samples = buffers.Positions();
   const bool silent = std::all_of(samples, samples + clips.size(), [count](const float *channel) {
      return std::all_of(channel, channel + count, [](float value) { return value == 0; });
   });
   for (size_t channel = 0; channel < clips.size(); ++channel) {
      auto *&clip = clips[channel];
      if (silent) {
         if (clip)
            clip->Flush();
         clip = nullptr;
      }
      else {
         if (!clip)
            clip = audio.GetChannel(channel)->GetTrack().CreateClip(time);
         constSamplePtr input[]{reinterpret_cast<constSamplePtr>(samples[channel])};
         clip->Append(input, floatSample, count, 1, floatSample);
      }
   }
}

bool TrackWaveformPreview::AllowLspOfflineWorker(const WaveTrack &track, size_t row)
{
#if USE_LV2
   const auto state = RealtimeEffectList::Get(track).GetStateAt(row);
   const auto *plugin = state ? PluginManager::Get().GetPlugin(state->GetID()) : nullptr;
   // Reuse the same LSP family and internal-sidechain check as sparse renders.
   return plugin && plugin->GetPath().StartsWith(wxT("http://lsp-plug.in/plugins/lv2/")) &&
      EffectSilenceRule(*state, state->GetSettings(), true).period != 0;
#else
   (void)track;
   (void)row;
   return false;
#endif
}

wxString TrackWaveformPreview::RenderCacheSignature(const WaveTrack &track)
{
   return Signature(track);
}

std::shared_ptr<TrackList> TrackWaveformPreview::FindMixCheckpoint(
   const WaveTrack &track, double start, double end, size_t &processedStages)
{
   const auto [cache, project] = GetCache(const_cast<WaveTrack &>(track));
   if (!cache)
      return {};
   RestorePreviews(*cache);
   const auto found = cache->mixCheckpoints.find(track.GetId());
   if (found == cache->mixCheckpoints.end())
      return {};
   const auto &entry = found->second;
   const auto rate = track.GetRate();
   const auto sample = [rate](double time) { return std::llround(time * rate); };
   if (sample(entry.start) != sample(start) || sample(entry.end) != sample(end)) {
      wxLogMessage("Preview cache: %s mix range changed (cached %.9f–%.9f s, requested %.9f–%.9f s)",
         track.GetName(), entry.start, entry.end, start, end);
      return {};
   }
   if (entry.signature != Signature(track)) {
      wxLogMessage("Preview cache: %s mix checkpoint is stale", track.GetName());
      return {};
   }
   auto copy = (*entry.audio->Any<const WaveTrack>().begin())->Duplicate();
   auto *source = *copy->Any<WaveTrack>().begin();
   source->SetGain(track.GetGain());
   source->SetPan(track.GetPan());
   source->SetStereoPan(track.GetStereoPan());
   processedStages = entry.stages;
   return copy;
}

void TrackWaveformPreview::RememberMixCheckpoint(WaveTrack &track, const wxString &signature,
   double start, double end, std::shared_ptr<TrackList> audio, size_t processedStages)
{
   const auto [cache, project] = GetCache(track);
   if (!cache || signature != Signature(track)) {
      wxLogMessage("Preview cache: skipped %s checkpoint because the source changed",
         track.GetName());
      return;
   }
   auto &entries = cache->mixCheckpoints;
   auto &tracks = TrackList::Get(*project);
   for (auto it = entries.begin(); it != entries.end();) {
      if (!tracks.FindById(it->first))
         it = entries.erase(it);
      else
         ++it;
   }
   entries.insert_or_assign(track.GetId(),
      PreviewCache::MixCheckpoint{signature, start, end, std::move(audio), processedStages});
   wxLogMessage("Mix and Render: cached %zu stages for %s", processedStages, track.GetName());
}

// Audition only. Use a physical checkpoint and keep the original track as
// the control/meter group. Never truncate tails after a short source ends.
std::shared_ptr<TrackList> TrackWaveformPreview::PlaybackSource(const WaveTrack &track,
   double end, std::vector<std::shared_ptr<const RealtimeEffectState>> &frozen)
{
   frozen.clear();
   const auto *stages = FindStages(track);
   if (!stages)
      return {};
   const auto &chain = RealtimeEffectList::Get(track);
   const auto target = chain.PreviewTarget();
   const auto rows = AvailableRows(track);
   const auto rate = track.GetRate();
   const auto frame = [rate](double t) { return std::llround(t * rate); };
   for (size_t i = stages->audio.size(); i-- > 0;) {
      const auto &holder = stages->audio[i];
      const auto &out = stages->outputs[i];
      if (!holder || out.row >= chain.GetStatesCount() || (target >= 0 && out.row >= static_cast<size_t>(target)) ||
          !std::binary_search(rows.begin(), rows.end(), out.row) ||
          out.rate != rate || frame(out.start) > frame(track.GetStartTime()) ||
          frame(out.end) < frame(end) || out.IsStale(track))
         continue;
      const auto *audio = *holder->Any<const WaveTrack>().begin();
      if (!audio || audio->GetRate() != rate || audio->NChannels() != track.NChannels() ||
          frame(audio->GetStartTime()) != frame(out.start) ||
          frame(audio->GetEndTime()) != frame(out.end))
         continue;
      for (size_t row = 0; row <= out.row; ++row)
         frozen.push_back(chain.GetStateAt(row));
      return holder;
   }
   return {};
}

std::shared_ptr<TrackList> TrackWaveformPreview::MakeRenderSource(
   const WaveTrack &track, double mixStart, size_t &processedStages)
{
   const auto miss = [&](const wxChar *reason) -> std::shared_ptr<TrackList> {
      wxLogMessage("Mix and Render: Preview miss for %s (%s)", track.GetName(), reason);
      return {};
   };
   processedStages = 0;
   const auto *stages = FindStages(track);
   if (!stages)
      return miss(wxT("no restored Preview stages"));
   const auto rows = AvailableRows(track);
   if (rows.empty())
      return miss(wxT("no active effects"));

   const auto rate = track.GetRate();
   const auto sameSample = [rate](double a, double b) {
      return std::llround(a * rate) == std::llround(b * rate);
   };
   if (!std::isfinite(mixStart) ||
       (mixStart > track.GetStartTime() && !sameSample(mixStart, track.GetStartTime())))
      return miss(wxT("track does not fit render start"));
   const auto &chain = RealtimeEffectList::Get(track);
   const auto firstSensitive = std::find_if(rows.begin(), rows.end(), [&](size_t row) {
      return !CanStartAfterSilence(*chain.GetStateAt(row));
   });

   const auto findStage = [&](size_t row) -> std::optional<size_t> {
      const auto found = std::lower_bound(stages->rows.begin(), stages->rows.end(), row);
      if (found == stages->rows.end() || *found != row)
         return {};
      const auto index = static_cast<size_t>(found - stages->rows.begin());
      const auto &output = stages->outputs[index];
      const bool sensitive = firstSensitive != rows.end() && row >= *firstSensitive;
      if (output.IsStale(track) || (sensitive && !sameSample(output.start, mixStart)))
         return {};
      return index;
   };
   // Prefer the deepest backed stage. Summary-only rows have no PCM.
   size_t count = rows.size();
   std::optional<size_t> index;
   for (; count > 0; --count) {
      index = findStage(rows[count - 1]);
      if (index && stages->audio[*index])
         break;
   }
   if (!count || !index)
      return miss(wxT("no usable cached stage for this effect chain and render start"));

   double gain = 1.0;
   if (count + 1 == rows.size() && rows[count - 1] + 1 == rows.back() &&
       findStage(rows.back())) {
      const auto &settings = chain.GetStateAt(rows.back())->GetSettings();
      if (PreviewPeakGain::ReadNormalization(settings)) {
         if (const auto db = PreviewPeakGain::Read(settings)) {
            gain = static_cast<float>(std::pow(10.0, *db / 20.0));
            ++count;
         }
      }
   }

   const auto *audio = *stages->audio[*index]->Any<const WaveTrack>().begin();
   const auto &output = stages->outputs[*index];
   if (!audio || output.rate != track.GetRate() || audio->GetRate() != output.rate ||
       audio->NChannels() != track.NChannels())
      return miss(wxT("checkpoint rate or channel count differs"));
   if (!sameSample(audio->GetStartTime(), output.start) ||
       !sameSample(audio->GetEndTime(), track.GetEndTime()) ||
       output.start > track.GetStartTime() ||
       !sameSample(output.end, track.GetEndTime()))
      return miss(wxT("checkpoint boundaries differ from track"));

   auto copy = audio->Duplicate();
   auto *source = *copy->Any<WaveTrack>().begin();
   if (gain != 1.0) {
      for (const auto channel : source->Channels()) {
         auto *clip = channel->GetTrack().GetClipByIndex(0);
         if (!clip)
            return {};
         clip->SetClipGain(gain);
         if (clip->GetClipGain() != gain)
            return miss(wxT("normalization gain could not be represented"));
      }
   }
   source->SetGain(track.GetGain());
   source->SetPan(track.GetPan());
   source->SetStereoPan(track.GetStereoPan());
   processedStages = count;
   return copy;
}

void TrackWaveformPreview::RemovedStage(WaveTrack &track, size_t row,
   const std::shared_ptr<RealtimeEffectState> &removed)
{
   auto &chain = RealtimeEffectList::Get(track);
   const auto parent = row ? chain.GetStateAt(row - 1) : nullptr;
   // The panel removes the attached normalization first. It can still
   // have its own switch on while suppressed by the bypassed parent.
   if (removed && row <= chain.GetStatesCount() &&
       (!removed->IsEnabled() ||
        (RealtimeEffectState::FollowsParent(removed->GetSettings()) &&
         parent && !parent->IsEnabled()))) {
      const auto [cache, project] = GetCache(track);
      if (!cache)
         return;
      RestorePreviews(*cache);
      const auto rebase = [&](wxString &signature, std::optional<size_t> end,
                              bool effectsOnly = false, bool envelopes = true) {
         if (signature.empty() || signature != Signature(track, end, false,
               effectsOnly, envelopes, row, removed))
            return;
         if (end)
            --*end;
         signature = Signature(track, end, false, effectsOnly, envelopes);
      };
      const auto mix = cache->mixCheckpoints.find(track.GetId());
      if (mix != cache->mixCheckpoints.end())
         rebase(mix->second.signature, {});
      const auto entry = cache->entries.find(track.GetId());
      if (entry == cache->entries.end())
         return;
      auto &stages = entry->second;
      for (size_t i = 0; i < stages.rows.size(); ) {
         auto &output = stages.outputs[i];
         if (output.row == row) {
            // An earlier render from before bypass may still occupy this slot.
            stages.rows.erase(stages.rows.begin() + i);
            stages.outputs.erase(stages.outputs.begin() + i);
            if (i < stages.audio.size())
               stages.audio.erase(stages.audio.begin() + i);
            if (stages.selected > i)
               --stages.selected;
            continue;
         }
         if (output.row > row) {
            rebase(output.signature, output.row, output.sourceInverted);
            stages.rows[i] = --output.row;
         }
         ++i;
      }
      stages.firstPassSignature.clear();
      stages.spanInputs.clear();
      if (stages.rows.empty())
         cache->entries.erase(entry);
      TrackPanel::Get(*project).RefreshTrack(&track);
      return;
   }

   const auto selected = SelectedStage(track);
   const auto &cachedRows = StageRows(track);
   if (!selected || selected > cachedRows.size() || cachedRows[selected - 1] < row)
      return;

   const auto enabled = AvailableRows(track);
   for (auto stage = selected; stage > 0; --stage) {
      const auto cachedRow = cachedRows[stage - 1];
      if (cachedRow < row && std::binary_search(enabled.begin(), enabled.end(), cachedRow)) {
         const auto *output = FindRow(track, cachedRow);
         if (output && !output->IsStale(track)) {
            SelectStage(track, stage);
            return;
         }
      }
   }
   SelectStage(track, 0);
}

void TrackWaveformPreview::RefreshNormalizationStage(WaveTrack &track, size_t row)
{
   const auto [cache, project] = GetCache(track);
   if (!cache || !row || !FindStages(track))
      return;
   RestorePreviews(*cache);
   const auto entry = cache->entries.find(track.GetId());
   if (entry == cache->entries.end())
      return;
   auto &stages = entry->second;
   auto &chain = RealtimeEffectList::Get(track);
   const auto state = chain.GetStateAt(row);
   if (!state || !PreviewPeakGain::ReadNormalization(state->GetSettings()))
      return;

   const auto position = std::lower_bound(stages.rows.begin(), stages.rows.end(), row);
   const auto index = static_cast<size_t>(position - stages.rows.begin());
   const bool exists = position != stages.rows.end() && *position == row;
   bool changed = false;
   if (chain.IsStageEnabled(row)) {
      if (!index || stages.rows[index - 1] != row - 1 ||
          stages.outputs[index - 1].IsStale(track))
         return;
      const auto &parent = stages.outputs[index - 1];
      auto settings = state->GetSettings();
      const auto gain = PreviewPeakGain::RequiredGain(
         *PreviewPeakGain::ReadNormalization(settings), parent.AbsolutePeak(), parent.loudness);
      // A rail visit can follow a partial render ending at the parent.
      // Update the actual effect before signing any scaled preview.
      if (gain && PreviewPeakGain::NeedsRefresh(*PreviewPeakGain::Read(settings), *gain)) {
         PreviewPeakGain::SetGain(settings, *gain);
         settings.extra.SetActive(*gain != 0.0);
         state->RestoreSettings(std::move(settings));
         ProjectHistory::Get(*project).ModifyState(false);
         changed = true;
      }
   }
   if (!chain.IsStageEnabled(row)) {
      if (!exists)
         return;
      stages.rows.erase(position);
      stages.outputs.erase(stages.outputs.begin() + index);
      if (index < stages.audio.size())
         stages.audio.erase(stages.audio.begin() + index);
      if (stages.selected > index)
         --stages.selected;
   }
   else {
      if (!changed && exists && !stages.outputs[index].IsStale(track))
         return;
      const auto gain = *PreviewPeakGain::Read(state->GetSettings());
      auto output = ScaledPreview(stages.outputs[index - 1], row, gain);
      output.signature = Signature(track, row);
      if (exists) {
         stages.outputs[index] = std::move(output);
         if (stages.selected == index)
            ++stages.selected;
      }
      else {
         stages.audio.resize(stages.rows.size());
         stages.rows.insert(position, row);
         stages.outputs.insert(stages.outputs.begin() + index, std::move(output));
         stages.audio.insert(stages.audio.begin() + index, TrackListHolder{});
         if (stages.selected >= index)
            ++stages.selected;
      }
   }
   TrackPanel::Get(*project).RefreshTrack(&track);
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
         // Reconstruct the old chain before trusting the cached samples.
         const auto inserted = RealtimeEffectList::Get(track).GetStateAt(row);
         if (inserted && !inserted->IsEnabled() &&
             output.signature == Signature(track, output.row, false,
                output.sourceInverted, true, row))
            output.signature = Signature(track, output.row, false, output.sourceInverted);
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

   if (detail && endFrame - begin < resolution) {
      const auto fine = detail->Read(channel, begin, endFrame, detailScale);
      if (fine.samples)
         return fine;
   }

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
