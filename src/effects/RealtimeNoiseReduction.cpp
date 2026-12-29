// SPDX-License-Identifier: GPL-2.0-or-later
#include "RealtimeNoiseReduction.h"
#include "RealtimeNoiseReductionDSP.h"

#include "BasicUI.h"
#include "EffectUI.h"
#include "ViewInfo.h"
#include <wx/button.h>
#include "EffectAutomationParameters.h"
#include "EffectEditor.h"
#include "LoadEffects.h"
#include "MixAndRender.h"
#include "ShuttleAutomation.h"
#include "ShuttleGui.h"
#include "StatelessPerTrackEffect.h"
#include "StretchingSequence.h"
#include "WaveTrack.h"
#include "WaveClip.h"
#include "Envelope.h"
#include "RealtimeEffectList.h"
#include "RealtimeEffectState.h"
#include "XMLWriter.h"
#include <cstdint>
#include "../widgets/valnum.h"

#include <cstring>
#include <optional>
#include <wx/base64.h>
#include <wx/checkbox.h>
#include <wx/textctrl.h>
#include <wx/valgen.h>

namespace {
using RealtimeNoiseReduction::Channel;
using RealtimeNoiseReduction::Learner;
using RealtimeNoiseReduction::Profile;
using RealtimeNoiseReduction::bands;
using RealtimeNoiseReduction::fftSize;
using RealtimeNoiseReduction::hop;

struct NoiseSettings
{
   double reduction{6}, sensitivity{6}, smoothing{6};
   bool legacy{};
   bool noiseOnly{};
   Profile profile;
   uint64_t learnedInput{};
};

// Stable across project reloads. Compare the processing actually heard by
// Learn, excluding bypassed rows, the NR controls and all downstream effects.
uint64_t InputKey(const WaveTrack &track, size_t row)
{
   XMLStringWriter xml;
   xml.StartTag("input");
   xml.WriteAttr("rate", track.GetRate(), 17);
   for (const auto channel : track.Channels())
      for (const auto &clip : channel->GetTrack().GetClips()) {
         xml.StartTag("clip");
         xml.WriteAttr("gain", clip->GetClipGain(), 17);
         clip->GetEnvelope()->WriteXML(xml);
         xml.EndTag("clip");
      }
   const auto owner = track.GetOwner();
   const auto *project = owner ? owner->GetOwner() : nullptr;
   auto &chain = RealtimeEffectList::Get(const_cast<WaveTrack &>(track));
   if (chain.IsActive() && (!project || RealtimeEffectList::Get(*project).AreProjectEffectsEnabled()))
      for (size_t i = 0; i < row; ++i) {
         auto state = chain.GetStateAt(i);
         if (state && chain.IsStageEnabled(i) && state->GetEffect())
            state->WriteXML(xml);
      }
   xml.EndTag("input");
   const auto text = static_cast<const wxString &>(xml).utf8_str();
   uint64_t key = 14695981039346656037ULL;
   for (size_t i = 0; i < text.length(); ++i)
      key = (key ^ static_cast<unsigned char>(text[i])) * 1099511628211ULL;
   return key ? key : 1;
}

using NoiseEffectBase = EffectWithSettings<NoiseSettings, StatelessPerTrackEffect>;
class EffectRealtimeNoiseReduction final : public NoiseEffectBase
{
public:
   static const ComponentInterfaceSymbol Symbol;
   ComponentInterfaceSymbol GetSymbol() const override { return Symbol; }
   TranslatableString GetDescription() const override
   {
      return XO("Reduces steady noise using a spectrum learned from a noise-only selection.");
   }
   EffectType GetType() const override { return EffectTypeProcess; }
   RealtimeSince RealtimeSupport() const override { return RealtimeSince::After_3_1; }

   // Serialize the learned spectrum in menu presets as well as stack XML.
   bool VisitSettings(SettingsVisitor &, EffectSettings &) override { return false; }
   bool VisitSettings(ConstSettingsVisitor &, const EffectSettings &) const override { return false; }

   bool CheckWhetherSkipEffect(const EffectSettings &settings) const override
   {
      if (GetSettings(settings).profile.rate > 0)
         return false;
      BasicUI::ShowMessageBox(XO("Get a noise profile before applying Noise Reduction."));
      return true;
   }

   bool SaveSettings(const EffectSettings &settings, CommandParameters &parms) const override
   {
      if (!NoiseEffectBase::SaveSettings(settings, parms))
         return false;
      const auto &data = GetSettings(settings);
      if (!parms.Write("Sensitivity", data.sensitivity) ||
          !parms.Write("FreqSmoothing", data.smoothing) ||
          !parms.Write("LegacyCurve", data.legacy))
         return false;
      const auto &profile = data.profile;
      if (!(profile.rate > 0))
         // Distinguish old unlearned previews (especially Noise Only).
         return parms.Write("UnlearnedPassthrough", true);
      if (data.learnedInput && !parms.Write("NoiseProfileInput",
            wxString::Format("%016llx", static_cast<unsigned long long>(data.learnedInput))))
         return false;
      return parms.Write("NoiseProfileRate", profile.rate) &&
         parms.Write("NoiseProfileByteOrder", static_cast<long>(wxBYTE_ORDER)) &&
         parms.Write("NoiseProfile", wxBase64Encode(profile.power.data(), sizeof(profile.power)));
   }

   bool LoadSettings(const CommandParameters &parms, EffectSettings &settings) const override
   {
      if (!NoiseEffectBase::LoadSettings(parms, settings))
         return false;
      auto &data = GetSettings(settings);
      parms.Read("LegacyCurve", &data.legacy, !parms.HasEntry("Sensitivity"));
      if (!parms.ReadAndVerify("Sensitivity", &data.sensitivity, 6., .01, 24.) ||
          !parms.ReadAndVerify("FreqSmoothing", &data.smoothing, 6., 0., 12.) ||
          !std::isfinite(data.smoothing) || !std::isfinite(data.sensitivity))
         return false;
      auto &profile = data.profile;
      profile = {};
      data.learnedInput = 0;
      double rate{};
      long order{};
      if (!parms.Read("NoiseProfileRate", &rate) || !std::isfinite(rate) || rate <= 0 ||
          !parms.Read("NoiseProfileByteOrder", &order) || order != wxBYTE_ORDER)
         return true;
      const auto encoded = parms.Read("NoiseProfile", wxEmptyString);
      if (encoded.length() > sizeof(profile.power) * 2)
         return true;
      const auto bytes = wxBase64Decode(encoded);
      if (bytes.GetDataLen() == sizeof(profile.power)) {
         std::memcpy(profile.power.data(), bytes.GetData(), sizeof(profile.power));
         profile.rate = rate;
         unsigned long long key{};
         if (parms.Read("NoiseProfileInput", wxEmptyString).ToULongLong(&key, 16))
            data.learnedInput = key;
      }
      return true;
   }

   std::shared_ptr<EffectInstance> MakeInstance() const override;
   std::unique_ptr<EffectEditor> MakeEditor(ShuttleGui &, EffectInstance &,
      EffectSettingsAccess &, const EffectOutputs *) const override;

private:
   struct Instance;
   struct Editor;

   static constexpr EffectParameter Reduction{
      &NoiseSettings::reduction, L"Reduction", 6.0, 0.0, 48.0, 1 };
   static constexpr EffectParameter NoiseOnly{
      &NoiseSettings::noiseOnly, L"NoiseOnly", false, false, true, 1 };

   const EffectParameterMethods &Parameters() const override
   {
      static CapturedParameters<EffectRealtimeNoiseReduction, Reduction, NoiseOnly> parameters;
      return parameters;
   }
};

const ComponentInterfaceSymbol EffectRealtimeNoiseReduction::Symbol{
   wxT("Noise Reduction"), XO("Noise Reduction") };
BuiltinEffectsModule::Registration<EffectRealtimeNoiseReduction> registration;

struct EffectRealtimeNoiseReduction::Instance final
   : PerTrackEffect::Instance, EffectInstanceWithBlockSize
{
   using PerTrackEffect::Instance::Instance;
   unsigned GetAudioInCount() const override { return 1; }
   unsigned GetAudioOutCount() const override { return 1; }

   bool ProcessInitialize(EffectSettings &, double rate, ChannelNames) override
   {
      offline.emplace(rate);
      return true;
   }
   bool ProcessFinalize() noexcept override
   {
      offline.reset();
      return true;
   }
   size_t ProcessBlock(EffectSettings &settings, const float *const *in,
      float *const *out, size_t count) override
   {
      const auto &data = GetSettings(settings);
      offline->Process(data.profile, data.reduction, data.noiseOnly,
         data.sensitivity, size_t(data.smoothing), data.legacy, in[0], out[0], count);
      return count;
   }

   bool RealtimeInitialize(EffectSettings &settings, double) override
   {
      SetBlockSize(hop);
      bypass = !settings.extra.GetActive();
      channels.clear();
      return true;
   }
   bool RealtimeAddProcessor(EffectSettings &, EffectOutputs *, unsigned, float rate) override
   {
      channels.emplace_back(rate);
      return true;
   }
   bool RealtimeFinalize(EffectSettings &) noexcept override
   {
      channels.clear();
      return true;
   }
   size_t GetRealtimeLookahead(double rate) const override { return Channel::Latency(rate); }
   SampleCount GetLatency(const EffectSettings &, double rate) const override { return Channel::Latency(rate); }
   void RealtimeReset(const EffectSettings &settings) noexcept override
   {
      bypass = !settings.extra.GetActive();
      for (auto &channel : channels)
         channel.Reset();
   }
   bool RealtimeSuspend() override { bypass = true; return true; }
   bool RealtimeResume() override { bypass = false; return true; }

   size_t RealtimeProcess(size_t group, EffectSettings &settings,
      const float *const *in, float *const *out, size_t count) override
   {
      if (group >= channels.size())
         return 0;
      const auto &data = GetSettings(settings);
      channels[group].Process(data.profile, bypass ? 0.0 : data.reduction,
         !bypass && data.noiseOnly,
         data.sensitivity, size_t(data.smoothing), data.legacy, in[0], out[0], count);
      return count;
   }

   std::optional<Channel> offline;
   std::vector<Channel> channels;
   bool bypass{};
};

struct EffectRealtimeNoiseReduction::Editor final : EffectEditor
{
   Editor(const EffectRealtimeNoiseReduction &effect, EffectSettingsAccess &access, ShuttleGui &gui)
      : EffectEditor{effect, access}, parent{gui.GetParent()}, effect{effect},
        host{dynamic_cast<EffectUIHost *>(wxGetTopLevelParent(parent))}
   {
      gui.StartVerticalLay();
      if (host && !host->HasPriorState()) {
         auto *learn = gui.AddButton(XXO("Get Noise Profile from Selection"));
         BindTo(*learn, wxEVT_BUTTON, &Editor::LearnSelection);
      }
      else
         gui.AddVariableText(XO("Select noise only, then right-click this effect in the stack to learn the profile."));
      gui.StartMultiColumn(2, wxEXPAND);
      auto *amount = gui.Validator<FloatingPointValidator<double>>(
         1, &reduction, NumValidatorStyle::DEFAULT, Reduction.min, Reduction.max)
         .AddTextBox(XXO("Reduction (dB)"), wxString{}, 8);
      auto *sense = gui.Validator<FloatingPointValidator<double>>(
         2, &sensitivity, NumValidatorStyle::DEFAULT, .01, 24.)
         .AddTextBox(XXO("Sensitivity"), wxString{}, 8);
      auto *smooth = gui.Validator<FloatingPointValidator<double>>(
         0, &smoothing, NumValidatorStyle::DEFAULT, 0., 12.)
         .AddTextBox(XXO("Frequency smoothing (bands)"), wxString{}, 8);
      BindTo(*sense, wxEVT_TEXT, &Editor::OnCurveChange);
      BindTo(*smooth, wxEVT_TEXT, &Editor::OnCurveChange);
      auto *residue = gui.Validator<wxGenericValidator>(&noiseOnly)
         .AddCheckBox(XXO("Noise Only"), false);
      BindTo(*amount, wxEVT_TEXT, &Editor::OnChange);
      BindTo(*residue, wxEVT_CHECKBOX, &Editor::OnChange);
      gui.EndMultiColumn();
      gui.EndVerticalLay();
      UpdateUI();
   }

   bool ValidateUI() override
   {
      if (!parent->TransferDataFromWindow())
         return false;
      mAccess.ModifySettings([this](EffectSettings &target) {
         auto &settings = GetSettings(target);
         settings.sensitivity = sensitivity;
         settings.smoothing = smoothing;
         settings.legacy = legacy;
         settings.reduction = reduction;
         settings.noiseOnly = noiseOnly;
         return nullptr;
      });
      return true;
   }

   bool UpdateUI() override
   {
      const auto guard = valueRestorer(updating, true);
      const auto &settings = GetSettings(mAccess.Get());
      sensitivity = settings.sensitivity;
      smoothing = settings.smoothing;
      legacy = settings.legacy;
      reduction = settings.reduction;
      noiseOnly = settings.noiseOnly;
      return parent->TransferDataToWindow();
   }

   void LearnSelection(wxCommandEvent &)
   {
      auto &project = host->Project();
      const auto &region = ViewInfo::Get(project).selectedRegion;
      for (auto track : TrackList::Get(project).Selected<const WaveTrack>()) {
         auto candidate = mAccess.Get();
         if (RealtimeNoiseReduction::Learn(candidate, *track, 0, region.t0(), region.t1())) {
            // Closing the menu dialog reloads CurrentSettings. Retain the
            // profile for step two without rendering the noise selection.
            if (!effect.SaveUserPreset(CurrentSettingsGroup(), candidate)) {
               BasicUI::ShowMessageBox(XO("Could not store the noise profile."));
               return;
            }
            mAccess.ModifySettings([&](EffectSettings &settings) {
               GetSettings(settings).profile = GetSettings(candidate).profile;
               GetSettings(settings).learnedInput = GetSettings(candidate).learnedInput;
               return nullptr;
            });
            Publish(EffectSettingChanged{});
            BasicUI::ShowMessageBox(XO("Noise profile learned from the selected audio."));
            return;
         }
      }
      BasicUI::ShowMessageBox(XO("Select at least 2048 samples of noise on an audio track."));
   }

   void OnCurveChange(wxCommandEvent &event)
   {
      if (!updating)
         legacy = false;
      OnChange(event);
   }

   void OnChange(wxCommandEvent &)
   {
      if (!updating && ValidateUI())
         Publish(EffectSettingChanged{});
   }

   wxWindow *parent;
   const EffectRealtimeNoiseReduction &effect;
   EffectUIHost *host;
   double reduction{6}, sensitivity{6}, smoothing{6};
   bool legacy{};
   bool noiseOnly{}, updating{};
};

std::shared_ptr<EffectInstance> EffectRealtimeNoiseReduction::MakeInstance() const
{
   return std::make_shared<Instance>(*this);
}

std::unique_ptr<EffectEditor> EffectRealtimeNoiseReduction::MakeEditor(ShuttleGui &gui,
   EffectInstance &, EffectSettingsAccess &access, const EffectOutputs *) const
{
   return std::make_unique<Editor>(*this, access, gui);
}
}

bool RealtimeNoiseReduction::IsNoiseReduction(const EffectSettings &settings)
{
   return settings.cast<NoiseSettings>() != nullptr;
}

void RealtimeNoiseReduction::ClearProfile(EffectSettings &settings)
{
   if (auto *values = settings.cast<NoiseSettings>()) {
      values->profile = {};
      values->learnedInput = 0;
   }
}

RealtimeNoiseReduction::ProfileStatus RealtimeNoiseReduction::Status(
   const EffectSettings &settings, const WaveTrack &track, size_t row)
{
   const auto *data = settings.cast<NoiseSettings>();
   if (!data || !(data->profile.rate > 0))
      return ProfileStatus::Missing;
   if (!data->learnedInput)
      return ProfileStatus::Unknown;
   return data->learnedInput == InputKey(track, row)
      ? ProfileStatus::Current : ProfileStatus::Stale;
}

bool RealtimeNoiseReduction::Learn(EffectSettings &settings, const WaveTrack &track,
   size_t row, double start, double end)
{
   auto *values = settings.cast<NoiseSettings>();
   const auto rate = track.GetRate();
   start = std::max(start, track.GetStartTime());
   end = std::min(end, track.GetEndTime());
   if (!values || end - start < fftSize / rate || track.NChannels() > 2)
      return false;

   std::vector<size_t> rows;
   const auto key = InputKey(track, row);
   auto stages = GetEffectStages(track, &rows);
   const auto prefix = std::lower_bound(rows.begin(), rows.end(), row) - rows.begin();
   const double preStart = prefix ? std::max(track.GetStartTime(), start - 1.0) : start;
   auto toSkip = static_cast<size_t>(std::llround((start - preStart) * rate));
   Mixer::Inputs inputs;
   inputs.emplace_back(StretchingSequence::Create(track, track.GetClipInterfaces()),
      Mixer::Stages(stages.begin(), stages.begin() + prefix));
   Mixer mixer{std::move(inputs), true, Mixer::WarpOptions{0.0, 0.0}, preStart, end,
      static_cast<unsigned>(track.NChannels()), 8192, false, rate, floatSample, true, nullptr, false};

   std::array<Learner, 2> learners;
   while (const auto count = mixer.Process()) {
      const auto skip = std::min(toSkip, count);
      toSkip -= skip;
      for (size_t channel = 0; channel < track.NChannels(); ++channel)
         learners[channel].Feed(reinterpret_cast<const float *>(mixer.GetBuffer(channel)) + skip, count - skip);
   }
   Profile profile;
   bool hasNoise{};
   for (size_t channel = 0; channel < track.NChannels(); ++channel) {
      Profile measured;
      hasNoise |= learners[channel].Finish(measured, rate);
      for (size_t bin = 0; bin < bands; ++bin)
         profile.power[bin] += measured.power[bin] / track.NChannels();
   }
   if (!hasNoise)
      return false;
   profile.rate = rate;
   values->profile = profile;
   values->learnedInput = key;
   return true;
}
