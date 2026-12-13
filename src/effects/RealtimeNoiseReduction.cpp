// SPDX-License-Identifier: GPL-2.0-or-later
#include "RealtimeNoiseReduction.h"
#include "RealtimeNoiseReductionDSP.h"

#include "BasicUI.h"
#include "EffectAutomationParameters.h"
#include "EffectEditor.h"
#include "LoadEffects.h"
#include "MixAndRender.h"
#include "ShuttleAutomation.h"
#include "ShuttleGui.h"
#include "StatelessPerTrackEffect.h"
#include "StretchingSequence.h"
#include "WaveTrack.h"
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
   double reduction{12.0};
   bool noiseOnly{};
   Profile profile;
};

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

   bool SaveSettings(const EffectSettings &settings, CommandParameters &parms) const override
   {
      if (!NoiseEffectBase::SaveSettings(settings, parms))
         return false;
      const auto &profile = GetSettings(settings).profile;
      if (!(profile.rate > 0))
         return true;
      return parms.Write("NoiseProfileRate", profile.rate) &&
         parms.Write("NoiseProfileByteOrder", static_cast<long>(wxBYTE_ORDER)) &&
         parms.Write("NoiseProfile", wxBase64Encode(profile.power.data(), sizeof(profile.power)));
   }

   bool LoadSettings(const CommandParameters &parms, EffectSettings &settings) const override
   {
      if (!NoiseEffectBase::LoadSettings(parms, settings))
         return false;
      auto &profile = GetSettings(settings).profile;
      profile = {};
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
      &NoiseSettings::reduction, L"Reduction", 12.0, 0.0, 48.0, 1 };
   static constexpr EffectParameter NoiseOnly{
      &NoiseSettings::noiseOnly, L"NoiseOnly", false, false, true, 1 };

   const EffectParameterMethods &Parameters() const override
   {
      static CapturedParameters<EffectRealtimeNoiseReduction, Reduction, NoiseOnly> parameters;
      return parameters;
   }
};

const ComponentInterfaceSymbol EffectRealtimeNoiseReduction::Symbol{
   wxT("Noise Reduction (Realtime)"), XO("Noise Reduction (Realtime)") };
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
      offline->Process(data.profile, data.reduction, data.noiseOnly, in[0], out[0], count);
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
   size_t GetRealtimeLookahead(double) const override { return fftSize; }
   SampleCount GetLatency(const EffectSettings &, double) const override { return fftSize; }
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
         !bypass && data.noiseOnly, in[0], out[0], count);
      return count;
   }

   std::optional<Channel> offline;
   std::vector<Channel> channels;
   bool bypass{};
};

struct EffectRealtimeNoiseReduction::Editor final : EffectEditor
{
   Editor(const EffectRealtimeNoiseReduction &effect, EffectSettingsAccess &access, ShuttleGui &gui)
      : EffectEditor{effect, access}, parent{gui.GetParent()}
   {
      gui.StartVerticalLay();
      gui.AddVariableText(XO("Select noise only, then right-click this effect in the stack to learn the profile."));
      gui.StartMultiColumn(2, wxEXPAND);
      auto *amount = gui.Validator<FloatingPointValidator<double>>(
         1, &reduction, NumValidatorStyle::DEFAULT, Reduction.min, Reduction.max)
         .AddTextBox(XXO("Reduction (dB)"), wxString{}, 8);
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
      reduction = settings.reduction;
      noiseOnly = settings.noiseOnly;
      return parent->TransferDataToWindow();
   }

   void OnChange(wxCommandEvent &)
   {
      if (!updating && ValidateUI())
         Publish(EffectSettingChanged{});
   }

   wxWindow *parent;
   double reduction{12.0};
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
   return true;
}
