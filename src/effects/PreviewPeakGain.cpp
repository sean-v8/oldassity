// SPDX-License-Identifier: GPL-2.0-or-later
#include "PreviewPeakGain.h"

#include "EffectEditor.h"
#include "LoadEffects.h"
#include "ShuttleAutomation.h"
#include "ShuttleGui.h"
#include "StatelessPerTrackEffect.h"

#include <cmath>
#include <wx/stattext.h>

namespace {
struct PeakGainSettings {
   double decibels{};
   int mode{};
   double peakTarget{-0.02};
   double loudnessTarget{-22.0};
};

class EffectPreviewPeakGain final
   : public EffectWithSettings<PeakGainSettings, StatelessPerTrackEffect>
{
public:
   static const ComponentInterfaceSymbol Symbol;
   ComponentInterfaceSymbol GetSymbol() const override { return Symbol; }
   TranslatableString GetDescription() const override
   {
      return XO("Applies fixed gain calculated from a waveform preview.");
   }
   EffectType GetType() const override { return EffectTypeProcess; }
   RealtimeSince RealtimeSupport() const override { return RealtimeSince::After_3_1; }

   std::shared_ptr<EffectInstance> MakeInstance() const override
   {
      return std::make_shared<Instance>(*this);
   }

   std::unique_ptr<EffectEditor> MakeEditor(ShuttleGui &gui, EffectInstance &,
      EffectSettingsAccess &access, const EffectOutputs *) const override
   {
      return std::make_unique<Editor>(*this, gui, access);
   }

private:
   static constexpr EffectParameter Gain{
      &PeakGainSettings::decibels, L"Gain", 0.0, -300.0, 300.0, 1.0 };

   static constexpr EffectParameter Mode{
      &PeakGainSettings::mode, L"Mode", 0, 0, 2, 1 };
   static constexpr EffectParameter PeakTarget{
      &PeakGainSettings::peakTarget, L"PeakTarget", -0.02, -300.0, 0.0, 1.0 };
   static constexpr EffectParameter LoudnessTarget{
      &PeakGainSettings::loudnessTarget, L"LoudnessTarget", -22.0, -70.0, 0.0, 1.0 };

   const EffectParameterMethods &Parameters() const override
   {
      static CapturedParameters<EffectPreviewPeakGain, Gain, Mode, PeakTarget, LoudnessTarget> parameters;
      return parameters;
   }

   struct Instance final : PerTrackEffect::Instance, EffectInstanceWithBlockSize {
      using PerTrackEffect::Instance::Instance;

      unsigned GetAudioInCount() const override { return 1; }
      unsigned GetAudioOutCount() const override { return 1; }

      bool ProcessInitialize(EffectSettings &, double, ChannelNames) override { return true; }

      size_t ProcessBlock(EffectSettings &settings, const float *const *input,
         float *const *output, size_t count) override
      {
         const auto gain = static_cast<float>(
            std::pow(10.0, GetSettings(settings).decibels / 20.0));
         for (size_t index = 0; index < count; ++index)
            output[0][index] = input[0][index] * gain;
         return count;
      }

      bool RealtimeInitialize(EffectSettings &, double) override
      {
         SetBlockSize(512);
         return true;
      }

      bool RealtimeAddProcessor(EffectSettings &, EffectOutputs *, unsigned, float) override
      {
         return true;
      }

      size_t RealtimeProcess(size_t, EffectSettings &settings, const float *const *input,
         float *const *output, size_t count) override
      {
         return ProcessBlock(settings, input, output, count);
      }
   };

   struct Editor final : EffectEditor {
      Editor(const EffectUIServices &services, ShuttleGui &gui, EffectSettingsAccess &access)
         : EffectEditor{services, access}
      {
         gui.StartVerticalLay();
         label = gui.AddVariableText({});
         gui.AddVariableText(XO("This gain applies to the whole track at this point in the stack."));
         gui.EndVerticalLay();
         UpdateUI();
      }

      bool ValidateUI() override { return true; }
      bool UpdateUI() override
      {
         label->SetLabel(XO("Gain: %+.2f dB")
            .Format(GetSettings(mAccess.Get()).decibels).Translation());
         return true;
      }

      wxStaticText *label{};
   };
};

const ComponentInterfaceSymbol EffectPreviewPeakGain::Symbol{ XO("Preview Peak Gain") };

BuiltinEffectsModule::Registration<EffectPreviewPeakGain> registration;
}

std::optional<PreviewPeakGain::Normalization>
PreviewPeakGain::ReadNormalization(const EffectSettings &settings)
{
   if (const auto *gain = settings.cast<PeakGainSettings>(); gain && gain->mode)
      return Normalization{gain->mode, gain->peakTarget, gain->loudnessTarget};
   return {};
}

void PreviewPeakGain::SetNormalization(EffectSettings &settings, const Normalization &value)
{
   auto &gain = EffectPreviewPeakGain::GetSettings(settings);
   gain.mode = value.mode;
   gain.peakTarget = value.peakTarget;
   gain.loudnessTarget = value.loudnessTarget;
}

void PreviewPeakGain::SetGain(EffectSettings &settings, double decibels)
{
   EffectPreviewPeakGain::GetSettings(settings).decibels = decibels;
}

std::optional<double> PreviewPeakGain::Read(const EffectSettings &settings)
{
   if (const auto *gain = settings.cast<PeakGainSettings>())
      return gain->decibels;
   return {};
}

void PreviewPeakGain::InitializeBypassed(EffectSettingsAccess &access, double decibels)
{
   access.ModifySettings([decibels](EffectSettings &settings) {
      EffectPreviewPeakGain::GetSettings(settings).decibels = decibels;
      settings.extra.SetActive(false);
      return nullptr;
   });
   access.Flush();
}
