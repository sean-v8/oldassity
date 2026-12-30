// SPDX-License-Identifier: GPL-2.0-or-later
#include "LegacyLimiterDSP.h"

#include "EffectEditor.h"
#include "EffectAutomationParameters.h"
#include "LoadEffects.h"
#include "Prefs.h"
#include "ShuttleAutomation.h"
#include "ShuttleGui.h"
#include "StatelessPerTrackEffect.h"
#include "../widgets/valnum.h"

#include <numeric>
#include <optional>
#include <wx/checkbox.h>
#include <wx/choice.h>
#include <wx/textctrl.h>
#include <wx/valgen.h>

namespace {

using LegacyLimiter::Channel;
using LegacyLimiter::Mode;
using LegacyLimiter::Shape;

constexpr auto limiterModePreference = "/Effects/RealtimeLimiter/LastMode";

const EnumValueSymbol modes[] = {
   { wxT("SoftLimit"), XO("Soft Limit") },
   { wxT("HardLimit"), XO("Hard Limit") },
   { wxT("SoftClip"), XO("Soft Clip") },
   { wxT("HardClip"), XO("Hard Clip") },
};

struct LimiterSettings
{
   int mode{};
   double leftGain{}, rightGain{}, threshold{-3}, hold{10};
   bool makeup{};

   Shape GetShape(double rate) const
   {
      return Shape::From(static_cast<Mode>(mode), rate, hold);
   }
};

class EffectLegacyLimiter final
   : public EffectWithSettings<LimiterSettings, StatelessPerTrackEffect>
{
public:
   static const ComponentInterfaceSymbol Symbol;
   ComponentInterfaceSymbol GetSymbol() const override { return Symbol; }
   TranslatableString GetDescription() const override
   {
      return XO("Legacy peak limiting and soft or hard clipping");
   }
   ManualPageID ManualPage() const override { return L"Limiter"; }
   EffectType GetType() const override { return EffectTypeProcess; }
   RealtimeSince RealtimeSupport() const override { return RealtimeSince::After_3_1; }

   bool VisitSettings(SettingsVisitor &, EffectSettings &) override { return false; }

   bool LoadSettings(const CommandParameters &input, EffectSettings &settings) const override
   {
      if (!input.HasEntry("THRESH"))
         return Effect::LoadSettings(input, settings);
      CommandParameters converted;
      converted.Write("Type", input.Read("TYPE", wxEmptyString));
      converted.Write("Input Gain Left", input.Read("GAIN-L", wxEmptyString));
      converted.Write("Input Gain Right", input.Read("GAIN-R", wxEmptyString));
      converted.Write("Limit to", input.Read("THRESH", wxEmptyString));
      converted.Write("Hold", input.Read("HOLD", wxEmptyString));
      const auto makeup = input.Read("MAKEUP", wxEmptyString);
      converted.Write("Apply Make-up Gain", makeup == "Yes" || makeup == "1");
      return Effect::LoadSettings(converted, settings);
   }

   EffectSettings MakeSettings() const override
   {
      auto settings = EffectWithSettings<LimiterSettings, StatelessPerTrackEffect>::MakeSettings();
      const auto mode = gPrefs->Read(limiterModePreference, 0L);
      if (mode >= 0 && mode < 4)
         GetSettings(settings).mode = static_cast<int>(mode);
      return settings;
   }

   std::shared_ptr<EffectInstance> MakeInstance() const override;
   std::unique_ptr<EffectEditor> MakeEditor(ShuttleGui &gui, EffectInstance &,
      EffectSettingsAccess &access, const EffectOutputs *) const override;

private:
   struct Editor;
   struct Instance;

   static constexpr EnumParameter Type{
      &LimiterSettings::mode, L"Type", 0, 0, 3, 1, modes, 4 };
   static constexpr EffectParameter LeftGain{
      &LimiterSettings::leftGain, L"Input Gain Left", 0.0, 0.0, 10.0, 1 };
   static constexpr EffectParameter RightGain{
      &LimiterSettings::rightGain, L"Input Gain Right", 0.0, 0.0, 10.0, 1 };
   static constexpr EffectParameter Threshold{
      &LimiterSettings::threshold, L"Limit to", -3.0, -60.0, 0.0, 1 };
   static constexpr EffectParameter Hold{
      &LimiterSettings::hold, L"Hold", 10.0, 1.0, 50.0, 1 };
   static constexpr EffectParameter Makeup{
      &LimiterSettings::makeup, L"Apply Make-up Gain", false, false, true, 1 };

   const EffectParameterMethods &Parameters() const override
   {
      static CapturedParameters<EffectLegacyLimiter,
         Type, LeftGain, RightGain, Threshold, Hold, Makeup> parameters;
      return parameters;
   }
};

const ComponentInterfaceSymbol EffectLegacyLimiter::Symbol{ wxT("Limiter"), XO("Limiter") };
BuiltinEffectsModule::Registration<EffectLegacyLimiter> reg;

struct EffectLegacyLimiter::Instance final
   : PerTrackEffect::Instance, EffectInstanceWithBlockSize
{
   explicit Instance(const EffectLegacyLimiter &effect) : PerTrackEffect::Instance{effect} {}

   struct StereoProcessor {
      StereoProcessor(const LimiterSettings &settings, double rate, bool realtime)
         : rate{rate}, channels{Channel{rate, settings.GetShape(rate), realtime},
                                Channel{rate, settings.GetShape(rate), realtime}} {}

      void Process(const LimiterSettings &settings, const float *const *in,
         float *const *out, size_t length, bool bypass = false)
      {
         const auto shape = settings.GetShape(rate);
         const auto threshold = LegacyLimiter::LinearGain(settings.threshold);
         const auto left = LegacyLimiter::LinearGain(settings.leftGain);
         const auto right = LegacyLimiter::LinearGain(settings.rightGain);
         channels[0].Process(shape, in[0], out[0], length, left, threshold, settings.makeup, bypass);
         channels[1].Process(shape, in[1], out[1], length, right, threshold, settings.makeup, bypass);
      }

      double rate;
      std::array<Channel, 2> channels;
   };

   unsigned GetAudioInCount() const override { return 2; }
   unsigned GetAudioOutCount() const override { return 2; }

   bool ProcessInitialize(EffectSettings &settings, double rate, ChannelNames) override
   {
      offline.emplace(GetSettings(settings), rate, false);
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
      liveHold = GetSettings(settings).hold;
      SetBlockSize(512);
      realtime.clear();
      bypassed = !settings.extra.GetActive();
      return true;
   }

   bool RealtimeAddProcessor(EffectSettings &settings, EffectOutputs *, unsigned,
      float rate) override
   {
      auto initial = GetSettings(settings);
      initial.hold = liveHold;
      realtime.emplace_back(initial, rate, true);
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
      realtime[group].Process(LiveSettings(settings), in, out, length, bypassed);
      return length;
   }

   LimiterSettings LiveSettings(const EffectSettings &settings) const
   {
      auto result = GetSettings(settings);
      result.hold = std::min(result.hold, liveHold);
      return result;
   }

   size_t GetRealtimeLookahead(double rate) const override
   {
      return Channel::LiveLatency(Shape::From(Mode::SoftLimit, rate, liveHold));
   }

   void RealtimeReset(const EffectSettings &settings) noexcept override
   {
      for (auto &group : realtime)
         for (auto &channel : group.channels)
            channel.Reset(LiveSettings(settings).GetShape(group.rate));
   }

   bool RealtimeSuspend() override { bypassed = true; return true; }
   bool RealtimeResume() override { bypassed = false; return true; }

   SampleCount GetLatency(const EffectSettings &settings, double rate) const override
   {
      return realtime.empty() ? GetSettings(settings).GetShape(rate).Latency()
                              : GetRealtimeLookahead(rate);
   }

   std::optional<StereoProcessor> offline;
   std::vector<StereoProcessor> realtime;
   double liveHold{10};
   bool bypassed{};
};

struct EffectLegacyLimiter::Editor final : EffectEditor
{
   Editor(const EffectLegacyLimiter &effect, EffectSettingsAccess &access, ShuttleGui &gui)
      : EffectEditor{effect, access}, parent{gui.GetParent()}, settings{GetSettings(access.Get())}
   {
      gui.StartMultiColumn(2, wxEXPAND);
      auto *type = gui.Validator<wxGenericValidator>(&settings.mode)
         .AddChoice(XXO("Type"), Msgids(modes, 4));
      BindTo(*type, wxEVT_CHOICE, &Editor::OnModeChange);
      AddNumber(gui, XXO("Input Gain (dB) mono/Left"), settings.leftGain, LeftGain);
      AddNumber(gui, XXO("Input Gain (dB) Right channel"), settings.rightGain, RightGain);
      AddNumber(gui, XXO("Limit to (dB)"), settings.threshold, Threshold);
      AddNumber(gui, XXO("Hold (ms)"), settings.hold, Hold);
      auto *makeup = gui.Validator<wxGenericValidator>(&settings.makeup)
         .AddCheckBox(XXO("Apply Make-up Gain"), settings.makeup);
      BindTo(*makeup, wxEVT_CHECKBOX, &Editor::OnChange);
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

   void OnModeChange(wxCommandEvent &)
   {
      if (updating || !ValidateUI())
         return;
      gPrefs->Write(limiterModePreference, settings.mode);
      gPrefs->Flush();
      Publish(EffectSettingChanged{});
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
   LimiterSettings settings;
   bool updating{};
};

std::shared_ptr<EffectInstance> EffectLegacyLimiter::MakeInstance() const
{
   return std::make_shared<Instance>(*this);
}

std::unique_ptr<EffectEditor> EffectLegacyLimiter::MakeEditor(ShuttleGui &gui,
   EffectInstance &, EffectSettingsAccess &access, const EffectOutputs *) const
{
   return std::make_unique<Editor>(*this, access, gui);
}

} // namespace

bool LegacyLimiter::UsesHardLimit(const EffectSettings &settings)
{
   const auto *limiter = settings.cast<LimiterSettings>();
   return limiter && static_cast<Mode>(limiter->mode) == Mode::HardLimit;
}

std::size_t LegacyLimiter::PreviewSilencePeriod(const EffectSettings &settings, double rate)
{
   const auto *limiter = settings.cast<LimiterSettings>();
   if (!limiter)
      return 0;
   const auto shape = limiter->GetShape(rate);
   switch (shape.mode) {
   case Mode::SoftLimit: return std::lcm(shape.hardHop, shape.softHop);
   case Mode::HardLimit: return shape.hardHop;
   default: return 1;
   }
}
