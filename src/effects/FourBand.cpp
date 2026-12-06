/**********************************************************************

   Audacity: A Digital Audio Editor
   Audacity(R) is copyright (c) 1999-2016 Audacity Team.
   License: GPL v2 or later.  See License.txt.

   FourBand.cpp
   Based on BassTreble by Steve Daulton.

**********************************************************************/

#include "FourBand.h"

#include "AllThemeResources.h"
#include "EffectEditor.h"
#include "Internat.h"
#include "LoadEffects.h"
#include "ShuttleGui.h"
#include "Theme.h"
#include "WaveTrack.h"
#include "wxPanelWrapper.h"
#include "../widgets/AButton.h"
#include "../widgets/valnum.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <complex>
#include <optional>
#include <vector>

#include <wx/checkbox.h>
#include <wx/panel.h>
#include <wx/slider.h>
#include <wx/textctrl.h>
#include <wx/weakref.h>

const EffectParameterMethods& EffectFourBand::Parameters() const
{
   static CapturedParameters<EffectFourBand,
      Bass, LowMid, HighMid, Treble, Gain, Link,
      BassHz, LowMidHz, HighMidHz, TrebleHz,
      BassSlope, LowMidQ, HighMidQ, TrebleSlope,
      BassEnabled, LowMidEnabled, HighMidEnabled, TrebleEnabled, GainEnabled
   > parameters;
   return parameters;
}

const ComponentInterfaceSymbol EffectFourBand::Symbol{ XO("Four Band") };

namespace
{
BuiltinEffectsModule::Registration<EffectFourBand> reg;

enum class FilterType { LowShelf, Bell, HighShelf };

struct Band
{
   double hz;
   double shape;
   double gain;
};

constexpr double twoPi = 6.28318530717958647693;

struct Biquad
{
   void Configure(FilterType type, const Band& next, double sampleRate)
   {
      if (next.hz == band.hz && next.shape == band.shape &&
          next.gain == band.gain)
         return;

      band = next;
      active = band.gain != 0.0 && band.hz < sampleRate / 2.0;
      if (!active)
      {
         x1 = x2 = y1 = y2 = 0.0;
         return;
      }

      const auto w = twoPi * band.hz / sampleRate;
      const auto c = std::cos(w);
      const auto s = std::sin(w);
      const auto a = std::pow(10.0, band.gain / 40.0);
      double a0;

      if (type == FilterType::Bell)
      {
         const auto alpha = s / (2.0 * band.shape);
         b0 = 1.0 + alpha * a;
         b1 = -2.0 * c;
         b2 = 1.0 - alpha * a;
         a0 = 1.0 + alpha / a;
         a1 = b1;
         a2 = 1.0 - alpha / a;
      }
      else
      {
         // Shelf slope S, with the same response as Bass and Treble.
         const auto b = s * std::sqrt(
            (a * a + 1.0) / band.shape - (a - 1.0) * (a - 1.0));
         const auto sum = a + 1.0;
         const auto diff = a - 1.0;
         if (type == FilterType::LowShelf)
         {
            b0 = a * (sum - diff * c + b);
            b1 = 2.0 * a * (diff - sum * c);
            b2 = a * (sum - diff * c - b);
            a0 = sum + diff * c + b;
            a1 = -2.0 * (diff + sum * c);
            a2 = sum + diff * c - b;
         }
         else
         {
            b0 = a * (sum + diff * c + b);
            b1 = -2.0 * a * (diff + sum * c);
            b2 = a * (sum + diff * c - b);
            a0 = sum - diff * c + b;
            a1 = 2.0 * (diff - sum * c);
            a2 = sum - diff * c - b;
         }
      }

      b0 /= a0;
      b1 /= a0;
      b2 /= a0;
      a1 /= a0;
      a2 /= a0;
   }

   double PowerAt(std::complex<double> z, std::complex<double> zSquared) const
   {
      if (!active)
         return 1.0;

      return std::norm(b0 + b1 * z + b2 * zSquared) /
         std::norm(1.0 + a1 * z + a2 * zSquared);
   }

   double Process(double input)
   {
      if (!active)
         return input;

      const auto output = b0 * input + b1 * x1 + b2 * x2 - a1 * y1 - a2 * y2;
      x2 = x1;
      x1 = input;
      y2 = y1;
      y1 = output;
      return output;
   }

   Band band{};
   bool active = false;
   double b0{}, b1{}, b2{}, a1{}, a2{};
   double x1{}, x2{}, y1{}, y2{};
};

struct FilterState
{
   double sampleRate{};
   std::array<Biquad, 4> filters{};
};

void ConfigureFilters(const EffectFourBandSettings& settings, FilterState& state)
{
   auto& filters = state.filters;
   filters[0].Configure(FilterType::LowShelf,
      { settings.mBassHz, settings.mBassSlope,
        settings.mBassEnabled ? settings.mBass : 0.0 }, state.sampleRate);
   filters[1].Configure(FilterType::Bell,
      { settings.mLowMidHz, settings.mLowMidQ,
        settings.mLowMidEnabled ? settings.mLowMid : 0.0 }, state.sampleRate);
   filters[2].Configure(FilterType::Bell,
      { settings.mHighMidHz, settings.mHighMidQ,
        settings.mHighMidEnabled ? settings.mHighMid : 0.0 }, state.sampleRate);
   filters[3].Configure(FilterType::HighShelf,
      { settings.mTrebleHz, settings.mTrebleSlope,
        settings.mTrebleEnabled ? settings.mTreble : 0.0 }, state.sampleRate);
}

// Estimate relative power for pink noise using equally spaced log frequencies.
// Fixed reference keeps the correction independent of track length and playback.
double ReferenceLevel(const EffectFourBandSettings& settings)
{
   constexpr double referenceRate = 48000.0;
   constexpr size_t count = 512;
   static const auto frequencies = [] {
      std::array<std::complex<double>, count> result{};
      for (size_t i = 0; i < result.size(); ++i)
      {
         const auto hz = 20.0 * std::pow(1000.0, (i + 0.5) / count);
         result[i] = std::polar(1.0, -twoPi * hz / referenceRate);
      }
      return result;
   }();

   FilterState state{ referenceRate };
   ConfigureFilters(settings, state);

   double total = 0.0;
   for (const auto z : frequencies)
   {
      const auto zSquared = z * z;
      double power = 1.0;
      for (const auto& filter : state.filters)
         power *= filter.PowerAt(z, zSquared);
      total += power;
   }
   return 10.0 * std::log10(total / count);
}

size_t ProcessFilters(const EffectFourBandSettings& settings, FilterState& state,
   const float* input, float* output, size_t length)
{
   ConfigureFilters(settings, state);
   auto& filters = state.filters;
   const auto volume = DB_TO_LINEAR(settings.mGainEnabled ? settings.mGain : 0.0);
   for (size_t i = 0; i < length; ++i)
   {
      double sample = input[i];
      for (auto& filter : filters)
         sample = filter.Process(sample);
      output[i] = static_cast<float>(sample * volume);
   }
   return length;
}
}

struct EffectFourBand::Instance final
   : PerTrackEffect::Instance, EffectInstanceWithBlockSize
{
   explicit Instance(const PerTrackEffect& effect)
      : PerTrackEffect::Instance{ effect }
   {}

   bool ProcessInitialize(EffectSettings&, double sampleRate, ChannelNames) override
   {
      mOffline = FilterState{ sampleRate };
      return true;
   }

   size_t ProcessBlock(EffectSettings& settings, const float* const* input,
      float* const* output, size_t length) override
   {
      return ProcessFilters(GetSettings(settings), mOffline, input[0], output[0], length);
   }

   bool RealtimeInitialize(EffectSettings&, double) override
   {
      SetBlockSize(512);
      mRealtime.clear();
      return true;
   }

   bool RealtimeAddProcessor(EffectSettings&, EffectOutputs*, unsigned,
      float sampleRate) override
   {
      mRealtime.push_back(FilterState{ sampleRate });
      return true;
   }

   bool RealtimeFinalize(EffectSettings&) noexcept override
   {
      mRealtime.clear();
      return true;
   }

   size_t RealtimeProcess(size_t group, EffectSettings& settings,
      const float* const* input, float* const* output, size_t length) override
   {
      if (group >= mRealtime.size())
         return 0;

      return ProcessFilters(
         GetSettings(settings), mRealtime[group], input[0], output[0], length);
   }

   unsigned GetAudioInCount() const override { return 1; }
   unsigned GetAudioOutCount() const override { return 1; }

   FilterState mOffline;
   std::vector<FilterState> mRealtime;
};

struct EffectFourBand::Editor final : EffectEditor
{
   using Setting = double EffectFourBandSettings::*;

   Editor(const EffectUIServices& services, EffectSettingsAccess& access)
      : EffectEditor{ services, access }, mSettings{ GetSettings(access.Get()) }
   { ResetLinkedReference(); }

   bool ValidateUI() override
   {
      if (!mParent->Validate() || !mParent->TransferDataFromWindow())
         return false;

      mAccess.ModifySettings([this](EffectSettings& settings) {
         GetSettings(settings) = mSettings;
         return nullptr;
      });
      return true;
   }

   bool UpdateUI() override
   {
      mSettings = GetSettings(mAccess.Get());
      ResetLinkedReference();
      for (auto& control : mControls)
      {
         UpdateText(control);
         UpdateSlider(control);
         UpdatePower(control);
      }
      mLink->SetValue(mSettings.mLink);
      EnableApply(mParent, true);
      return true;
   }

   bool HasOptions() const override { return true; }

   void ShowOptions() override
   {
      if (!mParent->Validate() || !mParent->TransferDataFromWindow())
         return;

      auto options = mSettings;
      std::vector<wxWindow*> tabOrder;
      size_t focusedIndex = 0;
      wxDialogWrapper dialog{ mParent, wxID_ANY, XO("Four Band Options") };
      ShuttleGui S{ &dialog, eIsCreating };

      const auto addField = [&S, &options, &tabOrder](const auto& parameter,
                             const TranslatableString& label, int precision) {
         tabOrder.push_back(S.Validator<FloatingPointValidator<double>>(
            precision, &(options.*parameter.mem), NumValidatorStyle::DEFAULT,
            parameter.min, parameter.max).AddTextBox(label, L"", 10));
      };

      S.SetBorder(5);
      S.StartStatic(XO("Bass shelf"));
      S.StartMultiColumn(2, wxEXPAND);
      addField(BassHz, XO("Frequency (Hz):"), 2);
      addField(BassSlope, XO("Shelf slope (S):"), 3);
      S.EndMultiColumn();
      S.EndStatic();

      S.StartStatic(XO("Low mid bell"));
      S.StartMultiColumn(2, wxEXPAND);
      addField(LowMidHz, XO("Frequency (Hz):"), 2);
      addField(LowMidQ, XO("Width (Q):"), 3);
      S.EndMultiColumn();
      S.EndStatic();

      S.StartStatic(XO("High mid bell"));
      S.StartMultiColumn(2, wxEXPAND);
      addField(HighMidHz, XO("Frequency (Hz):"), 2);
      addField(HighMidQ, XO("Width (Q):"), 3);
      S.EndMultiColumn();
      S.EndStatic();

      S.StartStatic(XO("Treble shelf"));
      S.StartMultiColumn(2, wxEXPAND);
      addField(TrebleHz, XO("Frequency (Hz):"), 2);
      addField(TrebleSlope, XO("Shelf slope (S):"), 3);
      S.EndMultiColumn();
      S.EndStatic();

      S.AddStandardButtons(eOkButton | eCancelButton);
      for (const auto id : { wxID_OK, wxID_CANCEL })
         if (auto* button = dialog.FindWindow(id))
            tabOrder.push_back(button);

      // Track the focused field before GTK dispatches the Tab key.
      for (size_t index = 0; index < tabOrder.size(); ++index)
         tabOrder[index]->Bind(wxEVT_SET_FOCUS, [&focusedIndex, index](wxFocusEvent& event) {
            focusedIndex = index;
            event.Skip();
         });

      dialog.Bind(wxEVT_CHAR_HOOK, [&tabOrder, &focusedIndex](wxKeyEvent& event) {
         if (event.GetKeyCode() != WXK_TAB ||
             (event.GetModifiers() & ~wxMOD_SHIFT) != 0)
         {
            event.Skip();
            return;
         }

         const auto count = tabOrder.size();
         const auto step = event.ShiftDown() ? count - 1 : 1;
         focusedIndex = (focusedIndex + step) % count;
         tabOrder[focusedIndex]->SetFocus();
      });
      dialog.Fit();
      dialog.CentreOnParent();

      if (dialog.ShowModal() == wxID_OK)
      {
         mSettings = options;
         LinkVolume();
         Commit();
      }
   }

   void PopulateOrExchange(ShuttleGui& S)
   {
      mParent = S.GetParent();
      S.SetBorder(5);
      S.AddSpace(0, 5);

      S.StartStatic(XO("Tone controls (dB)"));
      S.StartMultiColumn(4, wxEXPAND);
      S.SetStretchyCol(3);
      AddControl(S, 0, Bass, BassEnabled.mem, XXO("Ba&ss:"), XO("Bass"));
      AddControl(S, 1, LowMid, LowMidEnabled.mem, XXO("&Low Mid:"), XO("Low Mid"));
      AddControl(S, 2, HighMid, HighMidEnabled.mem, XXO("&High Mid:"), XO("High Mid"));
      AddControl(S, 3, Treble, TrebleEnabled.mem, XXO("&Treble:"), XO("Treble"));
      S.EndMultiColumn();
      S.EndStatic();

      S.StartStatic(XO("Output (dB)"));
      S.StartMultiColumn(4, wxEXPAND);
      S.SetStretchyCol(3);
      AddControl(S, 4, Gain, GainEnabled.mem, XXO("&Volume:"), XO("Volume"));
      S.EndMultiColumn();

      mLink = S.AddCheckBox(XXO("L&ink Volume control to Tone controls"), mSettings.mLink);
      mLink->Bind(wxEVT_CHECKBOX, [this](wxCommandEvent&) { LinkChanged(); });
      mParent->Bind(wxEVT_CHAR_HOOK, [this](wxKeyEvent& event) {
         if (event.GetKeyCode() != WXK_SPACE || event.GetModifiers() != wxMOD_NONE ||
             wxWindow::FindFocus() != mLink)
         {
            event.Skip();
            return;
         }
         mLink->SetValue(!mLink->GetValue());
         LinkChanged();
      });
      S.EndStatic();
   }

private:
   struct Control
   {
      Setting setting{};
      double minimum{}, maximum{};
      bool EffectFourBandSettings::*enabled{};
      AButton* power{};
      wxTextCtrl* text{};
      wxSlider* slider{};
   };

   void AddControl(ShuttleGui& S, size_t index, const decltype(Gain)& parameter,
      bool EffectFourBandSettings::*enabled, const TranslatableString& label,
      const TranslatableString& name)
   {
      auto& control = mControls[index];
      control.setting = parameter.mem;
      control.minimum = parameter.min;
      control.maximum = parameter.max;
      control.enabled = enabled;
      control.power = safenew AButton(S.GetParent(), wxID_ANY,
         wxDefaultPosition, wxDefaultSize, true);
      const auto& on = theTheme.Image(bmpEffectOn);
      const auto& off = theTheme.Image(bmpEffectOff);
      control.power->SetImages(off, off, on, on, off);
      S.Name(XO("%s power").Format(name)).AddWindow(control.power);

      control.text = S.AddTextBox(label, Internat::ToDisplayString(mSettings.*control.setting, 1), 10);
      control.slider = S.Name(name).Style(wxSL_HORIZONTAL)
         .Size({ 180, -1 })
         .AddSlider({}, 0, parameter.max, parameter.min);

      control.power->Bind(wxEVT_BUTTON, [this, index](wxCommandEvent&) {
         auto& changed = mControls[index];
         mSettings.*changed.enabled = changed.power->IsDown();
         if (changed.setting != &EffectFourBandSettings::mGain)
            LinkVolume();
         Commit();
      });

      control.text->Bind(wxEVT_TEXT, [this, index](wxCommandEvent&) {
         auto& changed = mControls[index];
         const auto value = ReadValue(changed);
         if (!value || *value == mSettings.*changed.setting)
            return;

         mSettings.*changed.setting = *value;
         UpdateSlider(changed);
         UpdateLinkedVolume(changed);
         Commit();
      });

      control.text->Bind(wxEVT_KILL_FOCUS, [this, index](wxFocusEvent& event) {
         const auto& changed = mControls[index];
         if (!changed.text->GetValue().empty() && !ReadValue(changed))
            UpdateText(changed);
         event.Skip();
      });

      control.slider->Bind(wxEVT_SLIDER, [this, index](wxCommandEvent& event) {
         auto& changed = mControls[index];
         mSettings.*changed.setting = event.GetInt();
         UpdateText(changed);
         UpdateLinkedVolume(changed);
         Commit();
      });
   }

   static std::optional<double> ReadValue(const Control& control)
   {
      double value{};
      if (!Internat::CompatibleToDouble(control.text->GetValue(), &value) ||
          !std::isfinite(value) || value < control.minimum || value > control.maximum)
         return std::nullopt;
      return value;
   }

   void UpdateText(const Control& control)
   {
      control.text->ChangeValue(Internat::ToDisplayString(mSettings.*control.setting, 1));
   }

   void UpdateSlider(const Control& control)
   {
      control.slider->SetValue(static_cast<int>(mSettings.*control.setting));
   }

   void UpdatePower(const Control& control)
   {
      if (mSettings.*control.enabled)
         control.power->PushDown();
      else
         control.power->PopUp();
   }

   void ResetLinkedReference()
   {
      mLinkedReference = mSettings.mGain + ReferenceLevel(mSettings);
   }

   void UpdateLinkedVolume(const Control& control)
   {
      if (control.setting == &EffectFourBandSettings::mGain)
         ResetLinkedReference();
      else
         LinkVolume();
   }

   void LinkVolume()
   {
      if (!mLink->GetValue())
         return;

      // Keep the reference independent of the displayed, rounded gain so
      // bypassing and restoring a band cannot accumulate rounding or clipping.
      const auto gain = mLinkedReference - ReferenceLevel(mSettings);
      mSettings.mGain = std::clamp(std::round(gain * 10.0) / 10.0,
         Gain.min, Gain.max);
      UpdateText(mControls.back());
      UpdateSlider(mControls.back());
   }

   void LinkChanged()
   {
      ResetLinkedReference();
      Commit();
   }

   void Commit()
   {
      mSettings.mLink = mLink->GetValue();
      if (EnableApply(mParent, ValidateUI()))
         Publish(EffectSettingChanged{});
   }

   wxWeakRef<wxWindow> mParent;
   EffectFourBandSettings mSettings;
   double mLinkedReference{};
   std::array<Control, 5> mControls;
   wxCheckBox* mLink{};
};

EffectFourBand::EffectFourBand()
{
   SetLinearEffectFlag(true);
}

ComponentInterfaceSymbol EffectFourBand::GetSymbol() const
{
   return Symbol;
}

TranslatableString EffectFourBand::GetDescription() const
{
   return XO("Four-band equalizer with two shelves and two bells");
}

EffectType EffectFourBand::GetType() const
{
   return EffectTypeProcess;
}

auto EffectFourBand::RealtimeSupport() const -> RealtimeSince
{
   return RealtimeSince::After_3_1;
}

bool EffectFourBand::CheckWhetherSkipEffect(const EffectSettings& settings) const
{
   const auto& values = GetSettings(settings);
   return (!values.mBassEnabled || values.mBass == 0.0) &&
      (!values.mLowMidEnabled || values.mLowMid == 0.0) &&
      (!values.mHighMidEnabled || values.mHighMid == 0.0) &&
      (!values.mTrebleEnabled || values.mTreble == 0.0) &&
      (!values.mGainEnabled || values.mGain == 0.0);
}

std::shared_ptr<EffectInstance> EffectFourBand::MakeInstance() const
{
   return std::make_shared<Instance>(*this);
}

std::unique_ptr<EffectEditor> EffectFourBand::MakeEditor(
   ShuttleGui& S, EffectInstance&, EffectSettingsAccess& access,
   const EffectOutputs*) const
{
   auto result = std::make_unique<Editor>(*this, access);
   result->PopulateOrExchange(S);
   return result;
}
