/*!********************************************************************

   Audacity: A Digital Audio Editor

   @file RealtimeEffectPanel.cpp

   @author Vitaly Sverchinsky
   
**********************************************************************/

#pragma once

#include <memory>
#include <wx/scrolwin.h>
#include <wx/weakref.h>
#include <wx/timer.h>
#include <utility>
#include <vector>

#include "ThemedWrappers.h"
#include <optional>
#include "Observer.h"

class SampleTrack;
class WaveTrack;

class wxButton;
class wxStaticText;
class wxBitmapButton;

class RealtimeEffectListWindow;
class AudacityProject;

/**
 * \brief UI Panel that displays realtime effects from the effect stack of
 * an individual track, provides controls for accessing effect settings,
 * stack manipulation (reorder, add, remove)
 */
class RealtimeEffectPanel : public wxPanel
{
   AButton* mToggleEffects{nullptr};
   wxStaticText* mTrackTitle {nullptr};
   RealtimeEffectListWindow* mEffectList{nullptr};
   wxWindow* mHeader{nullptr};
   AButton *mMasterPower{}, *mTrackPower{};
   RealtimeEffectListWindow *mMasterList{};
   AudacityProject& mProject;

   std::weak_ptr<SampleTrack> mCurrentTrack;
   wxButton *mPreviewButton{};
   wxPanel *mPreviewStage{};
   wxPanel *mSourceNormalization{};
   AButton *mSourcePeak{}, *mSourceLoudness{};
   wxStaticText *mSourcePeakTarget{}, *mSourceLoudnessTarget{};
   wxStaticText *mSourcePeakResult{}, *mSourceLoudnessResult{};
   wxTimer mPreviewTimer{this};
   wxStaticText *mPreviewDetails{};
   WaveTrack *PreviewTrack() const;
   void UpdatePreviewStage();
   void ChangeSourceNormalization(bool loudness, bool editTarget);
   void InsertPreviewPeakGain();
   std::vector<std::pair<size_t, int>> PreviewStops() const;
   void SelectPreviewAt(int y, bool renderMissing = false);
   std::optional<size_t> mPreviewDragStop;
   std::optional<size_t> mBypassedPreviewRow;
   size_t mPreviewResolution{256};

   Observer::Subscription mTrackListChanged;
   Observer::Subscription mUndoSubscription;
   Observer::Subscription mFocusChangeSubscription;

   std::vector<std::shared_ptr<SampleTrack>> mPotentiallyRemovedTracks;

   // RealtimeEffectPanel is wrapped using ThemedWindowWrapper,
   // so we cannot subscribe to Prefs directly
   struct PrefsListenerHelper;
   std::unique_ptr<PrefsListenerHelper> mPrefsListenerHelper;

public:
   static void ManageFavorites(wxWindow &parent);
   static RealtimeEffectPanel &Get(AudacityProject &project);
   static const RealtimeEffectPanel &Get(const AudacityProject &project);

   RealtimeEffectPanel(
      AudacityProject& project, wxWindow* parent,
                wxWindowID id,
                const wxPoint& pos = wxDefaultPosition,
                const wxSize& size = wxDefaultSize,
                long style = 0,
                const wxString& name = wxPanelNameStr);

   ~RealtimeEffectPanel() override;

   void ShowPanel(SampleTrack* track, bool focus);
   void HidePanel();
   void ShowMaster(bool focus = true);

   /**
    * \brief Shows effects from the effect stack of the track
    * \param track Pointer to the existing track, or null
    */
   void SetTrack(const std::shared_ptr<SampleTrack>& track);
   void ResetTrack();

   bool IsTopNavigationDomain(NavigationKind) const override { return true; }
   
   void SetFocus() override;
   
private:
   void OnCharHook(wxKeyEvent& evt);
   void ShowChainPresetMenu(wxWindow &anchor, bool master);
   void ShowPanelWindow(bool focus);
   void UpdatePowerButtons();
   void SavePowerSettings();
};
