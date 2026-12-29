// SPDX-License-Identifier: GPL-2.0-or-later
// Based on Audacity Compressor by Dominic Mazzoni, Martyn Shaw and Steve Jolly.
#include "CompressorDSP.h"
#include "../widgets/Ruler.h"
#include "../widgets/LinearUpdater.h"
#include "../widgets/LinearDBFormat.h"
#include "AColor.h"
#include "Theme.h"
#include "wxPanelWrapper.h"
#include "AllThemeResources.h"
#include "EffectEditor.h"
#include "LoadEffects.h"
#include "ShuttleAutomation.h"
#include "ShuttleGui.h"
#include "StatelessPerTrackEffect.h"
#include "../widgets/valnum.h"

#include <optional>
#include <wx/checkbox.h>
#include <wx/brush.h>
#include <wx/dcclient.h>
#include <wx/textctrl.h>
#include <wx/slider.h>
#include <wx/valgen.h>

namespace {

using CompressorDSP::Channel;
using CompressorDSP::CompressorSettings;

class EffectCompressor final
   : public EffectWithSettings<CompressorSettings, StatelessPerTrackEffect>
{
public:
   static const ComponentInterfaceSymbol Symbol;
   ComponentInterfaceSymbol GetSymbol() const override { return Symbol; }
   TranslatableString GetDescription() const override
   {
      return XO("Peak or RMS compression with realtime lookahead");
   }
   EffectType GetType() const override { return EffectTypeProcess; }
   RealtimeSince RealtimeSupport() const override { return RealtimeSince::After_3_1; }

   RegistryPaths GetFactoryPresets() const override
   {
      return { wxT("C2"), wxT("C3"), wxT("jcable"), wxT("vox_C5") };
   }

   OptionalMessage LoadFactoryPreset(int id, EffectSettings &settings) const override
   {
      // Legacy RMS settings. Apply any peak normalization after compression.
      static constexpr CompressorSettings presets[] = {
         { -40, -25, 2.0, 0.2, 1.0, 0.0, false },
         { -40, -25, 3.0, 0.2, 1.0, 0.0, false },
         { -40, -25, 1.7, 0.2, 1.0, 0.0, false },
         { -20, -40, 5.0, 0.2, 1.0, 0.0, false },
      };
      if (id < 0 || id >= static_cast<int>(WXSIZEOF(presets)))
         return {};
      GetSettings(settings) = presets[id];
      return { nullptr };
   }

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
      static CapturedParameters<EffectCompressor,
         Threshold, NoiseFloor, Ratio, Attack, Release, Makeup, Peak> parameters;
      return parameters;
   }
};

const ComponentInterfaceSymbol EffectCompressor::Symbol{
   wxT("Compressor (Realtime)"), XO("Compressor") };
BuiltinEffectsModule::Registration<EffectCompressor> registration;

struct EffectCompressor::Instance final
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

struct EffectCompressor::Editor final : EffectEditor
{
   // Restore the original Audacity compressor diagram, including its
   // normalized reference curve and theme envelope pen. This is a static
   // reference diagram, not a plot of the current manual makeup gain.
   class Curve final : public wxPanelWrapper
   {
   public:
      Curve(wxWindow *parent, const CompressorSettings &s)
         : wxPanelWrapper(parent, wxID_ANY), threshold(s.threshold), ratio(s.ratio)
      {
         Bind(wxEVT_SIZE, [this](wxSizeEvent &) { Refresh(false); });
         Bind(wxEVT_PAINT, &Curve::Paint, this);
      }
   private:
      void Paint(wxPaintEvent &)
      {
         wxPaintDC dc(this);

         int width, height;
         GetSize(&width, &height);

         double rangeDB = 60;

         // Ruler
         int w = 0;
         int h = 0;

         Ruler vRuler{ LinearUpdater::Instance(), LinearDBFormat::Instance() };
         vRuler.SetBounds(0, 0, width, height);
         vRuler.SetOrientation(wxVERTICAL);
         vRuler.SetRange(0, -rangeDB);
         vRuler.SetUnits(XO("dB"));
         vRuler.GetMaxSize(&w, NULL);

         Ruler hRuler{ LinearUpdater::Instance(), LinearDBFormat::Instance() };
         hRuler.SetBounds(0, 0, width, height);
         hRuler.SetOrientation(wxHORIZONTAL);
         hRuler.SetRange(-rangeDB, 0);
         hRuler.SetUnits(XO("dB"));
         hRuler.SetFlip(true);
         hRuler.GetMaxSize(NULL, &h);

         vRuler.SetBounds(0, 0, w, height - h);
         hRuler.SetBounds(w, height - h, width, height);

         vRuler.SetTickColour( theTheme.Colour( clrGraphLabels ));
         hRuler.SetTickColour( theTheme.Colour( clrGraphLabels ));

#if defined(__WXMSW__)
         dc.Clear();
#endif

         wxRect border;
         border.x = w;
         border.y = 0;
         border.width = width - w;
         border.height = height - h + 1;

         dc.SetBrush(*wxWHITE_BRUSH);
         dc.SetPen(*wxBLACK_PEN);
         dc.DrawRectangle(border);

         wxRect envRect = border;
         envRect.Deflate( 2, 2 );

         int kneeX = lrint((rangeDB+threshold)*envRect.width/rangeDB);
         int kneeY = lrint((rangeDB+threshold/ratio)*envRect.height/rangeDB);

         int finalY = envRect.height;
         int startY = lrint((threshold*(1.0/ratio-1.0))*envRect.height/rangeDB);

         // Original waveform envelope pen (theme colour, three pixels wide).
         dc.SetPen( AColor::WideEnvelopePen) ;

         AColor::Line(dc,
                      envRect.x,
                      envRect.y + envRect.height - startY,
                      envRect.x + kneeX - 1,
                      envRect.y + envRect.height - kneeY);

         AColor::Line(dc,
                      envRect.x + kneeX,
                      envRect.y + envRect.height - kneeY,
                      envRect.x + envRect.width - 1,
                      envRect.y + envRect.height - finalY);

         // Paint border again
         dc.SetBrush(*wxTRANSPARENT_BRUSH);
         dc.SetPen(*wxBLACK_PEN);
         dc.DrawRectangle(border);

         vRuler.Draw(dc);
         hRuler.Draw(dc);
      }
      const double &threshold;
      const double &ratio;
   };

   Editor(const EffectCompressor &effect, EffectSettingsAccess &access, ShuttleGui &gui)
      : EffectEditor{effect, access}, parent{gui.GetParent()}, settings{GetSettings(access.Get())}
   {
      gui.SetBorder(5);
      gui.StartHorizontalLay(wxEXPAND, true);
      {
         gui.SetBorder(10);
         curve = new Curve(gui.GetParent(), settings);
         gui.Prop(true)
            .Position(wxEXPAND | wxALL)
            .MinSize({400, 200})
            .AddWindow(curve);
         gui.SetBorder(5);
      }
      gui.EndHorizontalLay();
      gui.StartMultiColumn(3, wxEXPAND);
      gui.SetStretchyCol(2);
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
      SyncSliders();
      curve->Refresh(false);
      return true;
   }

   bool UpdateUI() override
   {
      const auto guard = valueRestorer(updating, true);
      settings = GetSettings(mAccess.Get());
      curve->Refresh(false);
      const auto ok = parent->TransferDataToWindow();
      SyncSliders();
      return ok;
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
      const double scale = parameter.min == Attack.min && parameter.max == Attack.max
         ? 100.0 : 10.0;
      auto *slider = gui.Name(name).Style(wxSL_HORIZONTAL).AddSlider({},
         std::lround(value * scale), std::lround(parameter.max * scale),
         std::lround(parameter.min * scale));
      sliders.push_back({slider, &value, scale});
      slider->Bind(wxEVT_SLIDER, [this, slider, &value, scale](wxCommandEvent &) {
         if (updating) return;
         {
            const auto guard = valueRestorer(updating, true);
            value = slider->GetValue() / scale;
            parent->TransferDataToWindow();
         }
         if (ValidateUI()) Publish(EffectSettingChanged{});
      });
   }

   void SyncSliders()
   {
      for (const auto &entry : sliders)
         entry.slider->SetValue(std::lround(*entry.value * entry.scale));
   }
   struct SliderEntry { wxSlider *slider; double *value; double scale; };
   std::vector<SliderEntry> sliders;
   Curve *curve{};
   wxWindow *parent;
   CompressorSettings settings;
   bool updating{};
};

std::shared_ptr<EffectInstance> EffectCompressor::MakeInstance() const
{
   return std::make_shared<Instance>(*this);
}

std::unique_ptr<EffectEditor> EffectCompressor::MakeEditor(ShuttleGui &gui,
   EffectInstance &, EffectSettingsAccess &access, const EffectOutputs *) const
{
   return std::make_unique<Editor>(*this, access, gui);
}

} // namespace
