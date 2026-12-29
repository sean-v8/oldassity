// SPDX-License-Identifier: GPL-2.0-or-later
#include "NoiseGateDSP.h"

#include "EffectEditor.h"
#include "LoadEffects.h"
#include "ActiveProject.h"
#include "BasicUI.h"
#include "ViewInfo.h"
#include "WaveTrack.h"
#include <wx/button.h>
#include "ShuttleAutomation.h"
#include "ShuttleGui.h"
#include "StatelessPerTrackEffect.h"
#include "../widgets/valnum.h"

#include <optional>
#include <wx/choice.h>
#include <wx/textctrl.h>
#include <wx/valgen.h>

namespace {

using NoiseGate::Settings;
using NoiseGate::Processor;
const EnumValueSymbol modes[] = {
   { wxT("Gate"), XO("Gate") }, { wxT("Analyze"), XO("Analyze Noise Level") }
};
const EnumValueSymbol links[] = {
   { wxT("LinkStereo"), XO("Link Stereo Tracks") },
   { wxT("DoNotLink"), XO("Don't Link Stereo") }
};

class EffectNoiseGate final
   : public EffectWithSettings<Settings, StatelessPerTrackEffect>
{
public:
   static const ComponentInterfaceSymbol Symbol;
   ComponentInterfaceSymbol GetSymbol() const override { return Symbol; }
   TranslatableString GetDescription() const override
   {
      return XO("Attenuates audio below a peak threshold");
   }
   ManualPageID ManualPage() const override { return L"Noise Gate"; }
   EffectType GetType() const override { return EffectTypeProcess; }
   RealtimeSince RealtimeSupport() const override { return RealtimeSince::After_3_1; }

   static void Analyze()
   {
      auto project = GetActiveProject().lock();
      if (!project)
         return;
      const auto &region = ViewInfo::Get(*project).selectedRegion;
      double peak{};
      for (auto track : TrackList::Get(*project).Selected<const WaveTrack>())
         for (auto channel : track->Channels()) {
            auto range = channel->GetMinMax(region.t0(), std::min(region.t1(), region.t0() + .5));
            peak = std::max<double>(peak, std::max(-range.first, range.second));
         }
      const double db = 20 * std::log10(peak);
      BasicUI::ShowMessageBox(peak > 0 ?
         XO("Peak %.2f dB. Suggested threshold %.0f dB.").Format(db, db + 1) :
         XO("Select a region containing noise."));
   }

   bool CheckWhetherSkipEffect(const EffectSettings &settings) const override
   {
      if (!GetSettings(settings).mode)
         return false;
      Analyze();
      return true;
   }

   std::shared_ptr<EffectInstance> MakeInstance() const override;
   std::unique_ptr<EffectEditor> MakeEditor(ShuttleGui &gui, EffectInstance &,
      EffectSettingsAccess &access, const EffectOutputs *) const override;

private:
   struct Editor;
   struct Instance;

   static constexpr EnumParameter Mode{
      &Settings::mode, L"MODE", 0, 0, 1, 1, modes, 2 };
   static constexpr EnumParameter Link{
      &Settings::unlink, L"STEREO-LINK", 0, 0, 1, 1, links, 2 };
   static constexpr EffectParameter Threshold{
      &Settings::threshold, L"THRESHOLD", -40.0, -96.0, -6.0, 1 };
   static constexpr EffectParameter Frequency{
      &Settings::frequency, L"GATE-FREQ", 0.0, 0.0, 10.0, 1 };
   static constexpr EffectParameter Reduction{
      &Settings::reduction, L"LEVEL-REDUCTION", -24.0, -100.0, 0.0, 1 };
   static constexpr EffectParameter Attack{
      &Settings::attack, L"ATTACK", 10.0, 1.0, 1000.0, 1 };
   static constexpr EffectParameter Hold{
      &Settings::hold, L"HOLD", 50.0, 0.0, 2000.0, 1 };
   static constexpr EffectParameter Decay{
      &Settings::decay, L"DECAY", 100.0, 10.0, 4000.0, 1 };

   const EffectParameterMethods &Parameters() const override
   {
      static CapturedParameters<EffectNoiseGate,
         Mode, Link, Threshold, Frequency, Reduction, Attack, Hold, Decay> parameters;
      return parameters;
   }
};

const ComponentInterfaceSymbol EffectNoiseGate::Symbol{ wxT("Noise Gate"), XO("Noise Gate") };
BuiltinEffectsModule::Registration<EffectNoiseGate> reg;

struct EffectNoiseGate::Instance final
   : PerTrackEffect::Instance, EffectInstanceWithBlockSize
{
   explicit Instance(const EffectNoiseGate &effect) : PerTrackEffect::Instance{effect} {}

   unsigned GetAudioInCount() const override { return 2; }
   unsigned GetAudioOutCount() const override { return 2; }

   bool ProcessInitialize(EffectSettings &settings, double rate, ChannelNames) override
   {
      if (GetSettings(settings).frequency * 1000 >= .45 * rate)
         return false;
      offline.emplace(rate, GetSettings(settings).attack);
      return true;
   }

   bool ProcessFinalize() noexcept override
   {
      offline.reset();
      return true;
   }

   size_t ProcessBlock(EffectSettings &settings, const float *const *in,
      float *const *out, size_t length) override
   {
      offline->Process(GetSettings(settings), in, out, length);
      return length;
   }

   bool RealtimeInitialize(EffectSettings &settings, double) override
   {
      // The mixer discards latency once per stream. Keep every processor
      // and the transport on the same delay until playback restarts.
      liveAttack = GetSettings(settings).attack;
      SetBlockSize(512);
      realtime.clear();
      bypassed = !settings.extra.GetActive();
      return true;
   }

   bool RealtimeAddProcessor(EffectSettings &, EffectOutputs *, unsigned,
      float rate) override
   {
      realtime.emplace_back(rate, liveAttack);
      return true;
   }

   bool RealtimeFinalize(EffectSettings &) noexcept override
   {
      realtime.clear();
      return true;
   }

   size_t RealtimeProcess(size_t group, EffectSettings &settings,
      const float *const *in, float *const *out, size_t length) override
   {
      if (group >= realtime.size())
         return 0;
      realtime[group].Process(GetSettings(settings), in, out, length, bypassed);
      return length;
   }

   size_t GetRealtimeLookahead(double rate) const override
   {
      return NoiseGate::Samples(rate, liveAttack);
   }

   void RealtimeReset(const EffectSettings &settings) noexcept override
   {
      bypassed = !settings.extra.GetActive();
      for (auto &group : realtime)
         group.Reset();
   }

   bool RealtimeSuspend() override { bypassed = true; return true; }
   bool RealtimeResume() override { bypassed = false; return true; }

   SampleCount GetLatency(const EffectSettings &settings, double rate) const override
   {
      return realtime.empty() ? NoiseGate::Samples(rate, GetSettings(settings).attack)
                              : NoiseGate::Samples(rate, liveAttack);
   }

   std::optional<Processor> offline;
   std::vector<Processor> realtime;
   double liveAttack{};
   bool bypassed{};
};

struct EffectNoiseGate::Editor final : EffectEditor
{
   Editor(const EffectNoiseGate &effect, EffectSettingsAccess &access, ShuttleGui &gui)
      : EffectEditor{effect, access}, parent{gui.GetParent()}, settings{GetSettings(access.Get())}
   {
      gui.StartMultiColumn(2, wxEXPAND);
      auto *link = gui.Validator<wxGenericValidator>(&settings.unlink)
         .AddChoice(XXO("Stereo Linking"), Msgids(links, 2));
      BindTo(*link, wxEVT_CHOICE, &Editor::OnChange);
      AddNumber(gui, XXO("Gate threshold (dB)"), settings.threshold, Threshold);
      AddNumber(gui, XXO("Gate frequencies above (kHz)"), settings.frequency, Frequency);
      AddNumber(gui, XXO("Level reduction (dB)"), settings.reduction, Reduction);
      AddNumber(gui, XXO("Attack (ms)"), settings.attack, Attack);
      AddNumber(gui, XXO("Hold (ms)"), settings.hold, Hold);
      AddNumber(gui, XXO("Decay (ms)"), settings.decay, Decay);
      gui.EndMultiColumn();
      auto *analyze = gui.AddButton(XXO("Analyze Noise Level"));
      BindTo(*analyze, wxEVT_BUTTON, &Editor::OnAnalyze);
   }

   bool ValidateUI() override
   {
      if (!parent->TransferDataFromWindow())
         return false;
      mAccess.ModifySettings([this](EffectSettings &target) {
         // Analyze is a separate action in the editor. MODE remains
         // readable for saved Nyquist macros.
         settings.mode = 0;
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

   void OnAnalyze(wxCommandEvent &) { EffectNoiseGate::Analyze(); }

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
   Settings settings;
   bool updating{};
};

std::shared_ptr<EffectInstance> EffectNoiseGate::MakeInstance() const
{
   return std::make_shared<Instance>(*this);
}

std::unique_ptr<EffectEditor> EffectNoiseGate::MakeEditor(ShuttleGui &gui,
   EffectInstance &, EffectSettingsAccess &access, const EffectOutputs *) const
{
   return std::make_unique<Editor>(*this, access, gui);
}

} // namespace
