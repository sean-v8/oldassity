// SPDX-License-Identifier: GPL-2.0-or-later
#include "LegacyCompressorDSP.h"
#include "EffectEditor.h"
#include "LoadEffects.h"
#include "ShuttleAutomation.h"
#include "ShuttleGui.h"
#include "StatelessPerTrackEffect.h"
#include "../widgets/valnum.h"

#include <optional>
#include <wx/checkbox.h>
#include <wx/textctrl.h>
#include <wx/valgen.h>

namespace {

using LegacyCompressor::Channel;
using LegacyCompressor::CompressorSettings;

class EffectLegacyCompressor final
   : public EffectWithSettings<CompressorSettings, StatelessPerTrackEffect>
{
public:
   static const ComponentInterfaceSymbol Symbol;
   ComponentInterfaceSymbol GetSymbol() const override { return Symbol; }
   TranslatableString GetDescription() const override
   {
      return XO("Legacy-style peak or RMS compression with realtime lookahead");
   }
   EffectType GetType() const override { return EffectTypeProcess; }
   RealtimeSince RealtimeSupport() const override { return RealtimeSince::After_3_1; }

   std::shared_ptr<EffectInstance> MakeInstance() const override;
   std::unique_ptr<EffectEditor> MakeEditor(ShuttleGui &, EffectInstance &,
      EffectSettingsAccess &, const EffectOutputs *) const override;

private:
   struct Editor;
   struct Instance;

   static constexpr EffectParameter Threshold{
      &CompressorSettings::threshold, L"Threshold", -12.0, -60.0, -1.0, 1 };
   static constexpr EffectParameter NoiseFloor{
      &CompressorSettings::noiseFloor, L"NoiseFloor", -40.0, -80.0, -20.0, 1 };
   static constexpr EffectParameter Ratio{
      &CompressorSettings::ratio, L"Ratio", 2.0, 1.1, 10.0, 1 };
   static constexpr EffectParameter Attack{
      &CompressorSettings::attack, L"AttackTime", 0.2, 0.1, 5.0, 1 };
   static constexpr EffectParameter Release{
      &CompressorSettings::release, L"ReleaseTime", 1.0, 1.0, 30.0, 1 };
   static constexpr EffectParameter Makeup{
      &CompressorSettings::makeup, L"MakeupGain", 0.0, 0.0, 60.0, 1 };
   static constexpr EffectParameter Peak{
      &CompressorSettings::peak, L"UsePeak", false, false, true, 1 };

   const EffectParameterMethods &Parameters() const override
   {
      static CapturedParameters<EffectLegacyCompressor,
         Threshold, NoiseFloor, Ratio, Attack, Release, Makeup, Peak> parameters;
      return parameters;
   }
};

const ComponentInterfaceSymbol EffectLegacyCompressor::Symbol{
   wxT("Compressor (Realtime)"), XO("Compressor (Realtime)") };
BuiltinEffectsModule::Registration<EffectLegacyCompressor> registration;

struct EffectLegacyCompressor::Instance final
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

   size_t ProcessBlock(EffectSettings &settings, const float *const *input,
      float *const *output, size_t length) override
   {
      offline->Process(GetSettings(settings), input[0], output[0], length);
      return length;
   }

   bool RealtimeInitialize(EffectSettings &settings, double) override
   {
      SetBlockSize(512);
      bypassed = !settings.extra.GetActive();
      realtime.clear();
      return true;
   }

   bool RealtimeAddProcessor(EffectSettings &, EffectOutputs *, unsigned, float rate) override
   {
      realtime.emplace_back(rate).Reset(bypassed);
      return true;
   }

   bool RealtimeFinalize(EffectSettings &) noexcept override
   {
      realtime.clear();
      return true;
   }

   size_t GetRealtimeLookahead(double rate) const override
   {
      return Channel::Lookahead(rate);
   }

   SampleCount GetLatency(const EffectSettings &, double rate) const override
   {
      return Channel::Lookahead(rate);
   }

   void RealtimeReset(const EffectSettings &settings) noexcept override
   {
      bypassed = !settings.extra.GetActive();
      for (auto &channel : realtime)
         channel.Reset(bypassed);
   }

   bool RealtimeSuspend() override { bypassed = true; return true; }
   bool RealtimeResume() override { bypassed = false; return true; }

   size_t RealtimeProcess(size_t group, EffectSettings &settings,
      const float *const *input, float *const *output, size_t length) override
   {
      if (group >= realtime.size())
         return 0;
      realtime[group].Process(GetSettings(settings), input[0], output[0], length, bypassed);
      return length;
   }

   std::optional<Channel> offline;
   std::vector<Channel> realtime;
   bool bypassed{};
};

struct EffectLegacyCompressor::Editor final : EffectEditor
{
   Editor(const EffectLegacyCompressor &effect, EffectSettingsAccess &access, ShuttleGui &gui)
      : EffectEditor{effect, access}, parent{gui.GetParent()}, settings{GetSettings(access.Get())}
   {
      gui.StartMultiColumn(2, wxEXPAND);
      AddNumber(gui, XXO("Threshold (dB)"), settings.threshold, Threshold);
      AddNumber(gui, XXO("Noise floor (dB)"), settings.noiseFloor, NoiseFloor);
      AddNumber(gui, XXO("Ratio"), settings.ratio, Ratio);
      AddNumber(gui, XXO("Attack (seconds)"), settings.attack, Attack);
      AddNumber(gui, XXO("Release (seconds)"), settings.release, Release);
      AddNumber(gui, XXO("Make-up gain (dB)"), settings.makeup, Makeup);
      auto *peak = gui.Validator<wxGenericValidator>(&settings.peak)
         .AddCheckBox(XXO("Compress based on peaks"), settings.peak);
      BindTo(*peak, wxEVT_CHECKBOX, &Editor::OnChange);
      gui.EndMultiColumn();
   }

   bool ValidateUI() override
   {
      if (!parent->TransferDataFromWindow())
         return false;
      mAccess.ModifySettings([this](EffectSettings &target) {
         GetSettings(target) = settings;
         return nullptr;
      });
      return true;
   }

   bool UpdateUI() override
   {
      const auto guard = valueRestorer(updating, true);
      settings = GetSettings(mAccess.Get());
      return parent->TransferDataToWindow();
   }

   void OnChange(wxCommandEvent &)
   {
      if (!updating && ValidateUI())
         Publish(EffectSettingChanged{});
   }

   template<typename Parameter>
   void AddNumber(ShuttleGui &gui, const TranslatableString &name, double &value,
      const Parameter &parameter)
   {
      auto *text = gui.Validator<FloatingPointValidator<double>>(
         3, &value, NumValidatorStyle::DEFAULT, parameter.min, parameter.max)
         .AddTextBox(name, wxString{}, 8);
      BindTo(*text, wxEVT_TEXT, &Editor::OnChange);
   }

   wxWindow *parent;
   CompressorSettings settings;
   bool updating{};
};

std::shared_ptr<EffectInstance> EffectLegacyCompressor::MakeInstance() const
{
   return std::make_shared<Instance>(*this);
}

std::unique_ptr<EffectEditor> EffectLegacyCompressor::MakeEditor(ShuttleGui &gui,
   EffectInstance &, EffectSettingsAccess &access, const EffectOutputs *) const
{
   return std::make_unique<Editor>(*this, access, gui);
}

} // namespace
