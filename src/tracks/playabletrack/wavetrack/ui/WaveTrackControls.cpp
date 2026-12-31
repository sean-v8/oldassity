/**********************************************************************

Audacity: A Digital Audio Editor

WaveTrackControls.cpp

Paul Licameli split from TrackPanel.cpp

**********************************************************************/


#include "WaveTrackControls.h"
#include "AudioIO.h"

#include "../../ui/PlayableTrackButtonHandles.h"
#include "WaveTrackSliderHandles.h"

#include "WaveChannelView.h"
#include "WaveChannelViewConstants.h"
#include "AudioIOBase.h"
#include <algorithm>
#include <array>
#include <iterator>

#include "../../../../CellularPanel.h"
#include "../../../../HitTestResult.h"
#include <cmath>
#include "MemoryX.h"
#include "Project.h"
#include "ProjectAudioIO.h"
#include "ProjectHistory.h"
#include "../../../../ProjectWindows.h"
#include "../../../../RefreshCode.h"
#include "ShuttleGui.h"
#include "SyncLock.h"
#include "Theme.h"
#include "AllThemeResources.h"
#include "../../../../TrackInfo.h"
#include "../../../../TrackArtist.h"
#include "../../../../TrackPanel.h"
#include "../../../../TrackPanelAx.h"
#include "../../../../TrackPanelMouseEvent.h"
#include "../../../../widgets/ASlider.h"
#include "WaveTrack.h"
#include "RealtimeEffectManager.h"
#include "../../../../prefs/PrefsDialog.h"
#include "../../../../prefs/ThemePrefs.h"
#include "OldassityMessageBox.h"
#include "ProgressDialog.h"
#include "UserException.h"
#include "Identifier.h"

#include <wx/app.h>
#include <wx/combobox.h>
#include <wx/checkbox.h>
#include <wx/spinctrl.h>
#include <wx/stattext.h>
#include <wx/frame.h>
#include <wx/msgdlg.h>
#include <wx/sizer.h>

#include "MixAndRender.h"

namespace {
int StereoPanX(const wxRect &rect, float position)
{
   const auto travel = std::max(1, rect.width - 20);
   return rect.x + 10 + std::lround((1.0f + std::clamp(position, -1.0f, 1.0f)) * travel / 2);
}

bool StereoIsBalanced(const WaveTrack::StereoPan &pan)
{
   constexpr float tolerance = 0.001f;
   return std::abs(pan.left + pan.width) < tolerance &&
      std::abs(pan.right - pan.width) < tolerance;
}

TranslatableString StereoPanValue(const WaveTrack &track, bool right)
{
   const auto pan = track.GetStereoPan().value_or(WaveTrack::StereoPan{});
   if (StereoIsBalanced(pan))
      return XO("Width: %ld%%").Format(std::lround(100 * pan.width));

   const auto position = std::clamp(track.GetPan() + (right ? pan.right : pan.left),
      -1.0f, 1.0f);
   return (right ? XO("Right: %+ld%%") : XO("Left: %+ld%%"))
      .Format(std::lround(100 * position));
}

void CommitStereoPan(AudacityProject &project, const WaveTrack &track,
   const std::optional<WaveTrack::StereoPan> &before)
{
   const auto after = track.GetStereoPan();
   if (before.has_value() != after.has_value() ||
       (after && (after->width != before->width ||
          after->left != before->left || after->right != before->right)))
      ProjectHistory::Get(project).PushState(XO("Changed stereo pan and width"), XO("Stereo Pan"));
}

void EditStereoPan(AudacityProject &project, WaveTrack &track, bool right)
{
   const auto before = track.GetStereoPan();
   const auto original = before.value_or(WaveTrack::StereoPan{});
   const auto center = track.GetPan();
   const auto sideLabel = right ? XO("Right (%)") : XO("Left (%)");
   wxDialog dialog(&GetProjectFrame(project), wxID_ANY, XO("Stereo Pan").Translation());
   auto *layout = new wxBoxSizer(wxVERTICAL);
   auto *fields = new wxFlexGridSizer(2, 6, 10);
   const auto addField = [&](const TranslatableString &name, int min, int max, int value) {
      fields->Add(new wxStaticText(&dialog, wxID_ANY, name.Translation()),
         0, wxALIGN_CENTER_VERTICAL);
      auto *field = new wxSpinCtrl(&dialog, wxID_ANY, {}, wxDefaultPosition,
         wxDefaultSize, wxSP_ARROW_KEYS, min, max, std::clamp(value, min, max));
      field->SetName(name.Translation());
      fields->Add(field, 1, wxEXPAND);
      return field;
   };
   auto *width = addField(XO("Width (%)"), 0,
      std::lround(100 * (1.0f - std::abs(center))), std::lround(100 * original.width));
   auto *balanced = new wxCheckBox(&dialog, wxID_ANY, XO("Balanced").Translation());
   balanced->SetValue(StereoIsBalanced(original));
   fields->Add(balanced, 0, wxALIGN_CENTER_VERTICAL);
   fields->AddSpacer(1);
   auto *side = addField(sideLabel, -100, 100,
      std::lround(100 * (center + (right ? original.right : original.left))));
   const auto updateSide = [&] {
      side->Enable(!balanced->GetValue());
      if (balanced->GetValue())
         side->SetValue(std::lround(center * 100) + (right ? 1 : -1) * width->GetValue());
   };
   balanced->Bind(wxEVT_CHECKBOX, [&](wxCommandEvent &) { updateSide(); });
   width->Bind(wxEVT_SPINCTRL, [&](wxSpinEvent &) { updateSide(); });
   updateSide();
   layout->Add(fields, 0, wxEXPAND | wxALL, 10);
   layout->Add(dialog.CreateSeparatedButtonSizer(wxOK | wxCANCEL),
      0, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, 10);
   dialog.SetSizerAndFit(layout);
   width->SetFocus();
   if (dialog.ShowModal() != wxID_OK)
      return;

   auto pan = original;
   pan.width = std::min(width->GetValue() / 100.0f, 1.0f - std::abs(center));
   if (balanced->GetValue() || std::abs(original.left + original.width) < 0.001f)
      pan.left = -pan.width;
   if (balanced->GetValue() || std::abs(original.right - original.width) < 0.001f)
      pan.right = pan.width;
   if (!balanced->GetValue())
      (right ? pan.right : pan.left) = side->GetValue() / 100.0f - center;
   if (pan.width != original.width || pan.left != original.left || pan.right != original.right) {
      track.SetStereoPan(pan);
      CommitStereoPan(project, track, before);
      TrackPanel::Get(project).Refresh(false);
   }
}

class RecordingArmHandle final : public UIHandle
{
public:
   RecordingArmHandle(const std::shared_ptr<WaveTrack> &track, wxRect bounds)
      : mTrack(track), mBounds(bounds) {}

   HitTestPreview Preview(const TrackPanelMouseState &, AudacityProject *) override
   {
      return {XO("Arm or disarm this recording input"), nullptr};
   }

   Result Click(const TrackPanelMouseEvent &event, AudacityProject *) override
   {
      return event.event.LeftDown() && !AudioIO::Get()->IsBusy()
         ? RefreshCode::RefreshNone : RefreshCode::Cancelled;
   }

   Result Drag(const TrackPanelMouseEvent &, AudacityProject *) override
   { return RefreshCode::RefreshNone; }

   Result Cancel(AudacityProject *) override
   { return RefreshCode::RefreshNone; }

   Result Release(const TrackPanelMouseEvent &event, AudacityProject *project, wxWindow *) override
   {
      if (auto track = mTrack.lock(); track && track->GetOwner() &&
          mBounds.Contains(event.event.GetPosition()) && !AudioIO::Get()->IsBusy()) {
         track->SetRecordingInput(-track->GetRecordingInput());
         auto &panel = TrackPanel::Get(*project);
         panel.RefreshTrack(track.get());
         panel.Update();
         ProjectHistory::Get(*project).PushState(XO("Changed recording arm"),
            XO("Recording Inputs"), UndoPush::NOAUTOSAVE);
      }
      return RefreshCode::RefreshCell;
   }

private:
   std::weak_ptr<WaveTrack> mTrack;
   wxRect mBounds;
};

class StereoPanHandle final : public UIHandle
{
public:
   StereoPanHandle(std::shared_ptr<WaveTrack> track, wxRect bounds, bool right)
      : mTrack(std::move(track)), mBounds(bounds), mRight(right)
   {}

   void Enter(bool, AudacityProject *project) override
   {
      if (const auto track = mTrack.lock(); project && track)
         ShowTip(*project, *track);
   }

   ~StereoPanHandle() override { mTip.Hide(); }

   static UIHandlePtr HitTest(std::weak_ptr<UIHandle> &holder,
      const wxMouseState &state, const wxRect &cell,
      const std::shared_ptr<Track> &source)
   {
      const auto track = std::dynamic_pointer_cast<WaveTrack>(source);
      if (!track || track->NChannels() != 2)
         return {};
      wxRect bounds;
      WaveTrackControls::GetPanRect(cell.GetTopLeft(), bounds);
      if (TrackInfo::HideTopItem(cell, bounds) || !bounds.Contains(state.GetPosition()))
         return {};

      const auto stereo = track->GetStereoPan().value_or(WaveTrack::StereoPan{});
      const auto center = track->GetPan();
      const bool right = state.GetY() >= bounds.y + bounds.height / 2;
      const int x = StereoPanX(bounds, center + (right ? stereo.right : stereo.left));
      const int centerX = StereoPanX(bounds, center);
      const int edgeY = right ? bounds.GetBottom() - 4 : bounds.y + 4;
      if (std::abs(state.GetX() - x) <= 7 && std::abs(state.GetY() - edgeY) <= 4 &&
          (std::abs(x - centerX) > 6 ||
           std::abs(state.GetY() - (bounds.y + bounds.height / 2)) > 3)) {
         if (auto handle = std::static_pointer_cast<StereoPanHandle>(holder.lock());
             handle && handle->mTrack.lock() == track &&
             handle->mBounds == bounds && handle->mRight == right)
            return handle;
         auto handle = std::make_shared<StereoPanHandle>(track, bounds, right);
         holder = handle;
         return handle;
      }
      return {};
   }

   Result Click(const TrackPanelMouseEvent &event, AudacityProject *project) override
   {
      const auto track = mTrack.lock();
      if (!track || !event.event.LeftDown())
         return RefreshCode::Cancelled;
      mBefore = track->GetStereoPan();
      mPress = event.event.GetPosition();
      mIndependent = event.event.ControlDown() ||
         !StereoIsBalanced(mBefore.value_or(WaveTrack::StereoPan{}));
      ShowTip(*project, *track);
      return RefreshCode::RefreshCell;
   }

   Result Drag(const TrackPanelMouseEvent &event, AudacityProject *project) override
   {
      const auto track = mTrack.lock();
      if (!track)
         return RefreshCode::Cancelled;
      if (!mDragged && std::abs(event.event.GetX() - mPress.x) < 3)
         return RefreshCode::RefreshNone;
      mDragged = true;
      auto pan = track->GetStereoPan().value_or(WaveTrack::StereoPan{});
      const auto center = track->GetPan();
      const auto position = std::clamp(2.0f * (event.event.GetX() - mBounds.x - 10) /
         std::max(1, mBounds.width - 20) - 1.0f, -1.0f, 1.0f);
      const auto snapped = std::round(position * 20.0f) / 20.0f;
      if (mIndependent || event.event.ControlDown()) {
         const auto paired = mRight ? pan.width : -pan.width;
         const auto nearTick = std::abs(event.event.GetX() -
            StereoPanX(mBounds, center + paired)) <= 4;
         (mRight ? pan.right : pan.left) = nearTick ? paired : snapped - center;
      }
      else {
         pan.width = std::min(std::round(std::abs(position - center) * 20.0f) / 20.0f,
            1.0f - std::abs(center));
         pan.left = -pan.width;
         pan.right = pan.width;
      }
      track->SetStereoPan(pan);
      ShowTip(*project, *track);
      return RefreshCode::RefreshCell;
   }

   HitTestPreview Preview(const TrackPanelMouseState &, AudacityProject *) override
   {
      const auto track = mTrack.lock();
      if (!track || mDragged)
         return {};
      return {StereoPanValue(*track, mRight), nullptr};
   }

   Result Release(const TrackPanelMouseEvent &, AudacityProject *project, wxWindow *) override
   {
      mTip.Hide();
      if (const auto track = mTrack.lock()) {
         if (mDragged)
            CommitStereoPan(*project, *track, mBefore);
         else {
            // Release the track panel's mouse capture before showing the dialog.
            GetProjectFrame(*project).CallAfter([project, weak = mTrack, right = mRight] {
               if (const auto current = TrackList::Get(*project).Lock(weak))
                  if (current->NChannels() == 2)
                     EditStereoPan(*project, *current, right);
            });
         }
      }
      return RefreshCode::RefreshCell;
   }

   Result Cancel(AudacityProject *) override
   {
      mTip.Hide();
      if (const auto track = mTrack.lock())
         if (mDragged)
            track->SetStereoPan(mBefore);
      return RefreshCode::RefreshCell;
   }

   bool StopsOnKeystroke() override { return true; }

private:
   void ShowTip(AudacityProject &project, const WaveTrack &track)
   {
      static const TranslatableStrings labels{
         XO("Width: %ld%%").Format(100L), XO("Left: %+ld%%").Format(-100L),
         XO("Left: %+ld%%").Format(100L), XO("Right: %+ld%%").Format(-100L),
         XO("Right: %+ld%%").Format(100L)};
      mTip.Show(TrackPanel::Get(project), mBounds, StereoPanValue(track, mRight), labels);
   }

   SliderDragTip mTip;
   wxPoint mPress;
   std::weak_ptr<WaveTrack> mTrack;
   wxRect mBounds;
   std::optional<WaveTrack::StereoPan> mBefore;
   bool mRight{}, mDragged{}, mIndependent{};
};
}

WaveTrackControls::~WaveTrackControls() = default;

std::vector<UIHandlePtr> WaveTrackControls::HitTest
(const TrackPanelMouseState & st,
 const AudacityProject *pProject)
{
   // Hits are mutually exclusive, results single
   const wxMouseState &state = st.state;
   const wxRect &rect = st.rect;
   auto track = FindTrack();
   if (const auto wave = std::dynamic_pointer_cast<WaveTrack>(track);
       wave && wave->GetRecordingInput() && !state.RightIsDown() && !state.MiddleIsDown()) {
      wxRect row;
      GetMuteSoloRect(rect, row, false, TrackInfo::HasSoloButton(), wave.get());
      const wxRect arm{rect.x, row.y, 16, row.height};
      if (!TrackInfo::HideTopItem(rect, arm) && arm.Contains(state.GetPosition()))
         return {std::make_shared<RecordingArmHandle>(wave, arm)};
   }
   if (!state.RightIsDown() && !state.MiddleIsDown())
      if (auto width = StereoPanHandle::HitTest(mStereoPanHandle, state, rect, track))
         return {std::move(width)};
   if (state.ButtonIsDown(wxMOUSE_BTN_LEFT)) {
      std::vector<UIHandlePtr> results;
      auto result = [&]{
         UIHandlePtr result;
         if (NULL != (result = MuteButtonHandle::HitTest(
            mMuteHandle, state, rect, pProject, track)))
            return result;

         if (NULL != (result = SoloButtonHandle::HitTest(
            mSoloHandle, state, rect, pProject, track)))
            return result;

         if (NULL != (result = EffectsButtonHandle::HitTest(
            mEffectsHandle, state, rect, pProject, track)))
            return result;

         if (NULL != (result = GainSliderHandle::HitTest(
            mGainHandle, state, rect, track)))
            return result;

         if (NULL != (result = PanSliderHandle::HitTest(
            mPanHandle, state, rect, track)))
            return result;

         return result;
      }();
      if (result) {
         results.push_back(result);
         return results;
      }
   }

   return PlayableTrackControls::HitTest(st, pProject);
}

WaveTrack &WaveTrackPopupMenuTable::FindWaveTrack() const
{
   return *static_cast< WaveTrack* >( mpData->pTrack );
};

enum {
   reserveDisplays = 100,

   OnRate8ID = 30000,      // <---
   OnRate11ID,             //    |
   OnRate16ID,             //    |
   OnRate22ID,             //    |
   OnRate44ID,             //    |
   OnRate48ID,             //    | Leave these in order
   OnRate88ID,             //    |
   OnRate96ID,             //    |
   OnRate176ID,            //    |
   OnRate192ID,            //    |
   OnRate352ID,            //    |
   OnRate384ID,            //    |
   OnRateOtherID,          //    |
   //    |
   On16BitID,              //    |
   On24BitID,              //    |
   OnFloatID,              // <---

   OnMultiViewID,

   OnSetDisplayId, lastDisplayId = (OnSetDisplayId + reserveDisplays - 1),

   OnChannelLeftID,
   OnChannelRightID,
   OnChannelMonoID,

   OnMergeStereoID,

   OnSwapChannelsID,
   OnSplitStereoID,
   OnSplitStereoMonoID,

   ChannelMenuID,

   // Range of ids for registered items -- keep this last!
   FirstAttachedItemId,
};


namespace {
using ValueFinder = std::function< int( WaveTrack& ) >;

// A function that makes functions that check and enable sub-menu items,
// parametrized by how you get the relevant value from a track's settings
template< typename Table >
PopupMenuTableEntry::InitFunction initFn( const ValueFinder &findValue )
{
   return [findValue]( PopupMenuHandler &handler, wxMenu &menu, int id ){
      auto pData = static_cast<Table&>( handler ).mpData;
      const auto pTrack = static_cast<WaveTrack*>(pData->pTrack);
      auto &project = pData->project;
      bool unsafe = ProjectAudioIO::Get( project ).IsAudioActive();

      menu.Check( id, id == findValue( *pTrack ) );
      menu.Enable( id, !unsafe );
   };
};
}


//=============================================================================
// Table class for a sub-menu
struct FormatMenuTable :  PopupMenuTable
{
   FormatMenuTable()
      : PopupMenuTable{ "SampleFormat", XO("&Format") }
   {}
   DECLARE_POPUP_MENU(FormatMenuTable);

   static FormatMenuTable &Instance();

   void InitUserData(void *pUserData) override;

   PlayableTrackControls::InitMenuData *mpData{};

   static int IdOfFormat(sampleFormat format);

   void OnFormatChange(wxCommandEvent & event);
};

FormatMenuTable &FormatMenuTable::Instance()
{
   static FormatMenuTable instance;
   return instance;
}

void FormatMenuTable::InitUserData(void *pUserData)
{
   mpData = static_cast<PlayableTrackControls::InitMenuData*>(pUserData);
}


BEGIN_POPUP_MENU(FormatMenuTable)
   static const auto fn = initFn< FormatMenuTable >(
      []( WaveTrack &track ){
         return IdOfFormat( track.GetSampleFormat() );
      }
   );

   AppendRadioItem( "16Bit", On16BitID,
      GetSampleFormatStr(int16Sample), POPUP_MENU_FN( OnFormatChange ), fn );
   AppendRadioItem("24Bit", On24BitID,
      GetSampleFormatStr( int24Sample), POPUP_MENU_FN( OnFormatChange ), fn );
   AppendRadioItem( "Float", OnFloatID,
      GetSampleFormatStr(floatSample), POPUP_MENU_FN( OnFormatChange ), fn );

END_POPUP_MENU()

/// Converts a format enumeration to a wxWidgets menu item Id.
int FormatMenuTable::IdOfFormat(sampleFormat format)
{
   switch (format) {
   case int16Sample:
      return On16BitID;
   case int24Sample:
      return On24BitID;
   case floatSample:
      return OnFloatID;
   default:
      // ERROR -- should not happen
      wxASSERT(false);
      break;
   }
   return OnFloatID;// Compiler food.
}

/// Handles the selection from the Format submenu of the
/// track menu.
void FormatMenuTable::OnFormatChange(wxCommandEvent & event)
{
   int id = event.GetId();
   wxASSERT(id >= On16BitID && id <= OnFloatID);
   const auto pTrack = static_cast<WaveTrack*>(mpData->pTrack);

   sampleFormat newFormat = int16Sample;

   switch (id) {
   case On16BitID:
      newFormat = int16Sample;
      break;
   case On24BitID:
      newFormat = int24Sample;
      break;
   case OnFloatID:
      newFormat = floatSample;
      break;
   default:
      // ERROR -- should not happen
      wxASSERT(false);
      break;
   }
   if (newFormat == pTrack->GetSampleFormat())
      return; // Nothing to do.

   AudacityProject *const project = &mpData->project;

   ProgressDialog progress{ XO("Changing sample format"),
                            XO("Processing...   0%%"),
                            pdlgHideStopButton };

   // Safe assumption for tracks associated with the context menu
   assert(pTrack->IsLeader());

   // Simply finding a denominator for the progress dialog
   // Hidden samples are processed too, they should be counted as well
   // (Correctly counting all samples of all channels)
   sampleCount totalSamples = pTrack->GetSequenceSamplesCount();
   sampleCount processedSamples{ 0 };

   // Below is the lambda function that is passed along the call chain to
   // the Sequence::ConvertToSampleFormat. This callback function is used
   // to report the conversion progress and update the progress dialog.
   auto progressUpdate = [&progress, &totalSamples, &processedSamples]
   (size_t newlyProcessedCount)->void
   {
      processedSamples += newlyProcessedCount;
      double d_processed = processedSamples.as_double();
      double d_total = totalSamples.as_double();
      int percentage{ static_cast<int>((d_processed / d_total) * 100) };

      auto progressStatus = progress.Update(d_processed, d_total,
         XO("Processing...   %i%%").Format(percentage));

      if (progressStatus != ProgressResult::Success)
         throw UserException{};
   };

   // We get here from the context menu only in the TrackControlPanel cell
   // which is always associated with a leader track
   assert(pTrack->IsLeader());
   pTrack->ConvertToSampleFormat(newFormat, progressUpdate);
         
   ProjectHistory::Get( *project )
   /* i18n-hint: The strings name a track and a format */
      .PushState(XO("Changed '%s' to %s")
         .Format( pTrack->GetName(), GetSampleFormatStr(newFormat) ),
      XO("Format Change"));

   using namespace RefreshCode;
   mpData->result = RefreshAll | FixScrollbars;
}


//=============================================================================
// Table class for a sub-menu
struct RateMenuTable : PopupMenuTable
{
   RateMenuTable()
      : PopupMenuTable{ "SampleRate", XO("Rat&e") }
   {}
   DECLARE_POPUP_MENU(RateMenuTable);

   static RateMenuTable &Instance();

   void InitUserData(void *pUserData) override;

   PlayableTrackControls::InitMenuData *mpData{};

   static int IdOfRate(int rate);
   /// Sets the sample rate for a track
   void SetRate(WaveTrack * pTrack, double rate);

   void OnRateChange(wxCommandEvent & event);
   void OnRateOther(wxCommandEvent & event);
};

RateMenuTable &RateMenuTable::Instance()
{
   static RateMenuTable instance;
   return instance;
}

void RateMenuTable::InitUserData(void *pUserData)
{
   mpData = static_cast<PlayableTrackControls::InitMenuData*>(pUserData);
}

// Because of Bug 1780 we can't use AppendRadioItem
// If we did, we'd get no message when clicking on Other...
// when it is already selected.
BEGIN_POPUP_MENU(RateMenuTable)
   static const auto fn = initFn< RateMenuTable >(
      []( WaveTrack &track ){
         return IdOfRate( (int)track.GetRate() );
      }
   );

   AppendCheckItem( "8000", OnRate8ID, XXO("8000 Hz"), POPUP_MENU_FN( OnRateChange ), fn );
   AppendCheckItem( "11025", OnRate11ID, XXO("11025 Hz"), POPUP_MENU_FN( OnRateChange ), fn );
   AppendCheckItem( "16000", OnRate16ID, XXO("16000 Hz"), POPUP_MENU_FN( OnRateChange ), fn );
   AppendCheckItem( "22050", OnRate22ID, XXO("22050 Hz"), POPUP_MENU_FN( OnRateChange ), fn );
   AppendCheckItem( "44100", OnRate44ID, XXO("44100 Hz"), POPUP_MENU_FN( OnRateChange ), fn );
   AppendCheckItem( "48000", OnRate48ID, XXO("48000 Hz"), POPUP_MENU_FN( OnRateChange ), fn );
   AppendCheckItem( "88200", OnRate88ID, XXO("88200 Hz"), POPUP_MENU_FN( OnRateChange ), fn );
   AppendCheckItem( "96000", OnRate96ID, XXO("96000 Hz"), POPUP_MENU_FN( OnRateChange ), fn );
   AppendCheckItem( "176400", OnRate176ID, XXO("176400 Hz"), POPUP_MENU_FN( OnRateChange ), fn );
   AppendCheckItem( "192000", OnRate192ID, XXO("192000 Hz"), POPUP_MENU_FN( OnRateChange ), fn );
   AppendCheckItem( "352800", OnRate352ID, XXO("352800 Hz"), POPUP_MENU_FN( OnRateChange ), fn );
   AppendCheckItem( "384000", OnRate384ID, XXO("384000 Hz"), POPUP_MENU_FN( OnRateChange ), fn );
   AppendCheckItem( "Other", OnRateOtherID, XXO("&Other..."), POPUP_MENU_FN( OnRateOther ), fn );

END_POPUP_MENU()

const int nRates = 12;

///  gRates MUST CORRESPOND DIRECTLY TO THE RATES AS LISTED IN THE MENU!!
///  IN THE SAME ORDER!!
static int gRates[nRates] = { 8000, 11025, 16000, 22050, 44100, 48000, 88200, 96000,
176400, 192000, 352800, 384000 };

/// Converts a sampling rate to a wxWidgets menu item id
int RateMenuTable::IdOfRate(int rate)
{
   for (int i = 0; i<nRates; i++) {
      if (gRates[i] == rate)
         return i + OnRate8ID;
   }
   return OnRateOtherID;
}

void RateMenuTable::SetRate(WaveTrack * pTrack, double rate)
{
   AudacityProject *const project = &mpData->project;
   auto end1 = pTrack->GetEndTime();
   pTrack->SetRate(rate);
   if (SyncLockState::Get(*project).IsSyncLocked()) {
      auto end2 = pTrack->GetEndTime();
      for (auto pLocked : SyncLock::Group(pTrack)) {
         if (pLocked != pTrack)
            pLocked->SyncLockAdjust(end1, end2);
      }
   }

   // Separate conversion of "rate" enables changing the decimals without affecting i18n
   wxString rateString = wxString::Format(wxT("%.3f"), rate);
   ProjectHistory::Get( *project )
   /* i18n-hint: The string names a track */
      .PushState(XO("Changed '%s' to %s Hz")
         .Format( pTrack->GetName(), rateString),
      XO("Rate Change"));
}

/// This method handles the selection from the Rate
/// submenu of the track menu, except for "Other" (/see OnRateOther).
void RateMenuTable::OnRateChange(wxCommandEvent & event)
{
   int id = event.GetId();
   wxASSERT(id >= OnRate8ID && id <= OnRate384ID);
   const auto pTrack = static_cast<WaveTrack*>(mpData->pTrack);

   SetRate(pTrack, gRates[id - OnRate8ID]);

   using namespace RefreshCode;
   mpData->result = RefreshAll | FixScrollbars;
}

void RateMenuTable::OnRateOther(wxCommandEvent &)
{
   const auto pTrack = static_cast<WaveTrack*>(mpData->pTrack);

   int newRate;

   /// \todo Remove artificial constants!!
   /// \todo Make a real dialog box out of this!!
   while (true)
   {
      wxDialogWrapper dlg(mpData->pParent, wxID_ANY, XO("Set Rate"));
      dlg.SetName();
      ShuttleGui S(&dlg, eIsCreating);
      wxString rate;
      wxComboBox *cb;

      rate.Printf(wxT("%ld"), lrint(pTrack->GetRate()));

      wxArrayStringEx rates{
         wxT("8000") ,
         wxT("11025") ,
         wxT("16000") ,
         wxT("22050") ,
         wxT("44100") ,
         wxT("48000") ,
         wxT("88200") ,
         wxT("96000") ,
         wxT("176400") ,
         wxT("192000") ,
         wxT("352800") ,
         wxT("384000") ,
      };

      S.StartVerticalLay(true);
      {
         S.SetBorder(10);
         S.StartHorizontalLay(wxEXPAND, false);
         {
            cb = S.AddCombo(XXO("New sample rate (Hz):"),
               rate,
               rates);
#if defined(__WXMAC__)
            // As of wxMac-2.8.12, setting manually is required
            // to handle rates not in the list.  See: Bug #427
            cb->SetValue(rate);
#endif
         }
         S.EndHorizontalLay();
         S.AddStandardButtons();
      }
      S.EndVerticalLay();

      dlg.SetClientSize(dlg.GetSizer()->CalcMin());
      dlg.Center();

      if (dlg.ShowModal() != wxID_OK)
      {
         return;  // user cancelled dialog
      }

      long lrate;
      if (cb->GetValue().ToLong(&lrate) && lrate >= 1 && lrate <= 1000000)
      {
         newRate = (int)lrate;
         break;
      }

      AudacityMessageBox(
         XO("The entered value is invalid"),
         XO("Error"),
         wxICON_ERROR,
         mpData->pParent);
   }

   SetRate(pTrack, newRate);

   using namespace RefreshCode;
   mpData->result = RefreshAll | FixScrollbars;
}

static const auto MenuPathStart = wxT("WaveTrackMenu");

//=============================================================================
// Class defining common command handlers for mono and stereo tracks
struct WaveTrackMenuTable : WaveTrackPopupMenuTable
{
   static WaveTrackMenuTable &Instance();

   WaveTrackMenuTable()
      : WaveTrackPopupMenuTable{ MenuPathStart }
   {
      mNextId = FirstAttachedItemId;
   }

   void InitUserData(void *pUserData) override;

   DECLARE_POPUP_MENU(WaveTrackMenuTable);

   void OnMultiView(wxCommandEvent & event);
   void OnSetDisplay(wxCommandEvent & event);

   void OnMergeStereo(wxCommandEvent & event);

   // TODO: more-than-two-channels
   // How should we define generalized channel manipulation operations?
   /// @brief Splits stereo track into two mono tracks, preserving
   /// panning if \p stereo is set
   void SplitStereo(bool stereo);

   void OnSwapChannels(wxCommandEvent & event);
   void OnSplitStereo(wxCommandEvent & event);
   void OnSplitStereoMono(wxCommandEvent & event);
};

WaveTrackMenuTable &WaveTrackMenuTable::Instance()
{
   static WaveTrackMenuTable instance;
   return instance;
}

void WaveTrackMenuTable::InitUserData(void *pUserData)
{
   mpData = static_cast<PlayableTrackControls::InitMenuData*>(pUserData);
}

static std::vector<WaveChannelSubViewType> AllTypes()
{
   auto result = WaveChannelSubViewType::All();
   if (result.size() > reserveDisplays) {
      wxASSERT( false );
      result.resize(reserveDisplays);
   }
   return result;
}

BEGIN_POPUP_MENU(WaveTrackMenuTable)
   // Functions usable in callbacks to check and disable items
   static const auto isMono =
   []( PopupMenuHandler &handler ) -> bool {
      auto &track =
         static_cast< WaveTrackMenuTable& >( handler ).FindWaveTrack();
      return 1 == TrackList::NChannels(track);
   };

   static const auto isUnsafe =
   []( PopupMenuHandler &handler ) -> bool {
      auto &project =
         static_cast< WaveTrackMenuTable& >( handler ).mpData->project;
      return RealtimeEffectManager::Get(project).IsActive() &&
         ProjectAudioIO::Get( project ).IsAudioActive();
   };


   BeginSection( "SubViews" );
      // Multi-view check mark item, if more than one track sub-view type is
      // known
      Append(Adapt<My>([](My &table) {
         return (WaveChannelSubViews::numFactories() > 1)
            ? std::make_unique<Entry>(
               "MultiView", Entry::CheckItem, OnMultiViewID, XXO("&Multi-view"),
               POPUP_MENU_FN( OnMultiView ),
               table,
               [](PopupMenuHandler &handler, wxMenu &menu, int id){
                  auto &table = static_cast<WaveTrackMenuTable&>(handler);
                  auto &track = table.FindWaveTrack();
                  const auto &view = WaveChannelView::Get(track);
                  menu.Check(id, view.GetMultiView());
               })
            : nullptr;
      }));

      // Append either a checkbox or radio item for each sub-view.
      // Radio buttons if in single-view mode, else checkboxes
      int id = OnSetDisplayId;
      for ( const auto &type : AllTypes() ) {
         static const auto initFn = []( bool radio ){ return
            [radio]( PopupMenuHandler &handler, wxMenu &menu, int id ){
               // Find all known sub-view types
               const auto allTypes = AllTypes();

               // How to convert a type to a menu item id
               const auto IdForType =
               [&allTypes](const WaveChannelSubViewType &type) -> int {
                  const auto begin = allTypes.begin();
                  return OnSetDisplayId +
                     (std::find(begin, allTypes.end(), type) - begin);
               };

               auto &table = static_cast< WaveTrackMenuTable& >( handler );
               auto &track = table.FindWaveTrack();

               const auto &view = WaveChannelView::Get(track);

               const auto displays = view.GetDisplays();
               const auto end = displays.end();
               bool check = (end !=
                  std::find_if(displays.begin(), end,
                     [&](const WaveChannelSubViewType &type){
                        return id == IdForType(type); }));
               menu.Check( id, check );

               // Bug2275 residual
               // Disable the checking-off of the only sub-view
               if ( !radio && displays.size() == 1 && check )
                  menu.Enable( id, false );
            };
         };
         Append(Adapt<My>([type, id](My &table) {
            const auto pTrack = &table.FindWaveTrack();
            const auto &view = WaveChannelView::Get(*pTrack);
            const auto itemType =
               view.GetMultiView() ? Entry::CheckItem : Entry::RadioItem;
            return std::make_unique<Entry>( type.name.Internal(), itemType,
               id, type.name.Msgid(),
               POPUP_MENU_FN( OnSetDisplay ), table,
               initFn( !view.GetMultiView() ) );
         }));
         ++id;
      }
      BeginSection( "Extra" );
      EndSection();
   EndSection();

   BeginSection( "Channels" );
      AppendItem( "MakeStereo", OnMergeStereoID, XXO("Ma&ke Stereo Track"),
         POPUP_MENU_FN( OnMergeStereo ),
         []( PopupMenuHandler &handler, wxMenu &menu, int id ){
            bool canMakeStereo = !isUnsafe( handler ) && isMono( handler );
            if ( canMakeStereo ) {
               AudacityProject &project =
                  static_cast< WaveTrackMenuTable& >( handler ).mpData->project;
               auto &tracks = TrackList::Get( project );
               auto &table = static_cast< WaveTrackMenuTable& >( handler );
               auto &track = table.FindWaveTrack();
               auto next = * ++ tracks.Find(&track);
               canMakeStereo =
                  (next &&
                   TrackList::NChannels(*next) == 1 &&
                   track_cast<WaveTrack*>(next));
            }
            menu.Enable( id, canMakeStereo );
         }
      );

      AppendItem( "Swap", OnSwapChannelsID, XXO("Swap Stereo &Channels"),
         POPUP_MENU_FN( OnSwapChannels ),
         []( PopupMenuHandler &handler, wxMenu &menu, int id ){
            auto &track =
               static_cast< WaveTrackMenuTable& >( handler ).FindWaveTrack();
            bool isStereo =
               2 == TrackList::NChannels(track);
            menu.Enable( id, isStereo && !isUnsafe( handler ) );
         }
      );

      static const auto enableSplitStereo =
      []( PopupMenuHandler &handler, wxMenu &menu, int id ){
         menu.Enable( id, !isMono( handler ) && !isUnsafe( handler ) );
      };

      AppendItem( "Split", OnSplitStereoID, XXO("Spl&it Stereo Track"),
         POPUP_MENU_FN( OnSplitStereo ), enableSplitStereo );
   // DA: Uses split stereo track and then drag pan sliders for split-stereo-to-mono
   #ifndef EXPERIMENTAL_DA
      AppendItem( "SplitToMono", OnSplitStereoMonoID,
         XXO("Split Stereo to Mo&no"), POPUP_MENU_FN( OnSplitStereoMono ),
         enableSplitStereo );
   #endif
   EndSection();

   BeginSection( "Format" );
      POPUP_MENU_SUB_MENU( "Format", FormatMenuTable, mpData )
   EndSection();

   BeginSection( "Rate" );
      POPUP_MENU_SUB_MENU( "Rate", RateMenuTable, mpData )
   EndSection();
END_POPUP_MENU()


void WaveTrackMenuTable::OnMultiView(wxCommandEvent & event)
{
   const auto pTrack = static_cast<WaveTrack*>(mpData->pTrack);
   auto &view = WaveChannelView::Get(*pTrack);
   bool multi = !view.GetMultiView();
   const auto &displays = view.GetDisplays();
   const auto display = displays.empty()
      ? WaveChannelViewConstants::Waveform : displays.begin()->id;
   view.SetMultiView(multi);

   // Whichever sub-view was on top stays on top
   // If going into Multi-view, it will be 1/nth the height.
   // If exiting multi-view, it will be full height.
   view.SetDisplay(display, !multi);
}

///  Set the Display mode based on the menu choice in the Track Menu.
void WaveTrackMenuTable::OnSetDisplay(wxCommandEvent & event)
{
   int idInt = event.GetId();
   wxASSERT(idInt >= OnSetDisplayId &&
            idInt <= lastDisplayId);
   const auto pTrack = static_cast<WaveTrack*>(mpData->pTrack);

   auto id = AllTypes()[ idInt - OnSetDisplayId ].id;

   auto &view = WaveChannelView::Get(*pTrack);
   if (view.GetMultiView()) {
      if (!WaveChannelView::Get(*pTrack)
            .ToggleSubView(WaveChannelView::Display{ id } )) {
         // Trying to toggle off the last sub-view.  It was refused.
         // Decide what to do here.  Turn off multi-view instead?
         // PRL:  I don't agree that it makes sense
      }
      else
         ProjectHistory::Get(mpData->project).ModifyState(true);
   }
   else {
      const auto displays = view.GetDisplays();
      const bool wrongType =
         !(displays.size() == 1 && displays[0].id == id);
      if (wrongType) {
         WaveChannelView::Get(*pTrack).SetDisplay(WaveChannelView::Display{ id });

         AudacityProject *const project = &mpData->project;
         ProjectHistory::Get( *project ).ModifyState(true);

         using namespace RefreshCode;
         mpData->result = RefreshAll | UpdateVRuler;
      }
   }
}

/// Merge two tracks into one stereo track ??
void WaveTrackMenuTable::OnMergeStereo(wxCommandEvent &)
{
   AudacityProject *const project = &mpData->project;
   auto &tracks = TrackList::Get( *project );

   const auto first = tracks.Any<WaveTrack>().find(mpData->pTrack);
   const auto left = *first;
   const auto right = *std::next(first);

   const auto checkAligned = [](const WaveTrack& left, const WaveTrack& right)
   {
      auto eqTrims = [](double a, double b)
      {
         return std::abs(a - b) <=
            std::numeric_limits<double>::epsilon() * std::max(a, b);
      };
      const auto eps = 0.5 / left.GetRate();
      const auto rightIntervals = right.Intervals();
      for(const auto& a : left.Intervals())
      {
         auto it = std::find_if(
            rightIntervals.begin(),
            rightIntervals.end(),
            [&](const auto& b)
            {
               //Start() and End() are always snapped to a sample grid
               return std::abs(a->Start() - b->Start()) < eps &&
                  std::abs(a->End() - b->End()) < eps &&
                  eqTrims(a->GetTrimLeft(), b->GetTrimLeft()) &&
                  eqTrims(a->GetTrimRight(), b->GetTrimRight()) &&
                  a->StretchRatioEquals(b->GetStretchRatio());
            });
         if(it == rightIntervals.end())
            return false;
      }
      return true;
   };

   const bool sameRate = left->GetRate() == right->GetRate();
   const bool sameFormat = left->GetSampleFormat() == right->GetSampleFormat();
   const bool aligned = sameRate && checkAligned(*left, *right) && checkAligned(*right, *left);
   bool keepReferences = sameRate && sameFormat && aligned;

   if (keepReferences) {
      const bool differentControls =
         left->GetGain() != right->GetGain() ||
         left->GetMute() != right->GetMute() ||
         left->GetSolo() != right->GetSolo() ||
         RealtimeEffectList::Get(*left).GetStatesCount() != 0 ||
         RealtimeEffectList::Get(*right).GetStatesCount() != 0;
      if (differentControls) {
         wxMessageDialog dialog(&GetProjectFrame(*project),
            XO("Keep References uses the upper track’s effect stack, gain, mute and solo settings for both channels. Render Both Channels applies each track’s effects and gain to new audio.").Translation(),
            XO("Combine Mono to Stereo").Translation(),
            wxYES_NO | wxCANCEL | wxYES_DEFAULT | wxICON_QUESTION);
         dialog.SetYesNoCancelLabels(XO("Keep References").Translation(),
            XO("Render Both Channels").Translation(), XO("Cancel").Translation());
         const auto choice = dialog.ShowModal();
         if (choice != wxID_YES && choice != wxID_NO)
            return;
         keepReferences = choice == wxID_YES;
      }
   }
   else {
      const auto reason = !sameRate ? XO("The tracks have different sample rates.")
         : !sameFormat ? XO("The tracks have different sample formats.")
         : XO("The clips differ in position, length, hidden trims or stretch ratio.");
      const auto answer = BasicUI::ShowMessageBox(
         XO("%s Combining these tracks requires rendering them into one new stereo clip. Realtime effects will be applied and hidden clip audio will be removed.\n\nRender both channels?")
            .Format(reason),
         BasicUI::MessageBoxOptions{}
            .ButtonStyle(BasicUI::Button::YesNo)
            .Caption(XO("Combine Mono to Stereo")));
      if (answer != BasicUI::MessageBoxResult::Yes)
         return;
   }

   const auto viewMinimized =
      ChannelView::Get(*left->GetChannel(0)).GetMinimized() &&
      ChannelView::Get(*right->GetChannel(0)).GetMinimized();
   const auto averageViewHeight =
      (WaveChannelView::Get(*left).GetHeight() +
      WaveChannelView::Get(*right).GetHeight()) / 2;

   Track *newTrack = left;
   if (keepReferences) {
      if (!tracks.MakeMultiChannelTrack(*left, 2))
         return;
      left->SetPan(0.0f);
      left->SetStereoPan({});
   }
   else {
      auto mix = [&] {
         const auto leftPan = left->GetPan();
         const auto rightPan = right->GetPan();
         const auto restorePan = finally([&] {
            left->SetPan(leftPan);
            right->SetPan(rightPan);
         });
         left->SetPan(-1.0f);
         right->SetPan(1.0f);
         return MixAndRender(
            TrackIterRange {
               tracks.Any<const WaveTrack>().find(left),
               ++tracks.Any<const WaveTrack>().find(right)
            },
            Mixer::WarpOptions{ tracks.GetOwner() },
            (*first)->GetName(),
            &WaveTrackFactory::Get(*project),
            //use highest sample rate
            std::max(left->GetRate(), right->GetRate()),
            //use widest sample format
            std::max(left->GetSampleFormat(), right->GetSampleFormat()),
            0.0, 0.0);
      }();
      if (!mix || mix->empty())
         return;

      newTrack = *mix->begin();

      tracks.Insert(*first, std::move(*mix));
      tracks.Remove(*left);
      tracks.Remove(*right);
   }

   for(const auto& channel : newTrack->Channels())
   {
      // Set NEW track heights and minimized state
      auto& view = ChannelView::Get(*channel);
      view.SetMinimized(viewMinimized);
      view.SetExpandedHeight(averageViewHeight);
   }
   ProjectHistory::Get( *project ).PushState(
      /* i18n-hint: The string names a track */
      XO("Made '%s' a stereo track").Format( newTrack->GetName() ),
      XO("Make Stereo"));

   using namespace RefreshCode;
   mpData->result = RefreshAll | FixScrollbars;
}

/// Split a stereo track (or more-than-stereo?) into two (or more) tracks...
void WaveTrackMenuTable::SplitStereo(bool stereo)
{
   AudacityProject *const project = &mpData->project;

   int totalHeight = 0;
   int nChannels = 0;

   auto *pTrack = static_cast<WaveTrack *>(mpData->pTrack);
   const auto pan = pTrack->GetStereoPan();
   const auto center = pTrack->GetPan();
   pTrack->CopyClipEnvelopes();
   auto unlinkedTracks = TrackList::Get(*project).UnlinkChannels(*pTrack);
   assert(unlinkedTracks.size() == 2);
   for (size_t channel = 0; channel < unlinkedTracks.size(); ++channel) {
      auto *track = static_cast<WaveTrack *>(unlinkedTracks[channel]);
      track->SetStereoPan({});
      if (stereo)
         track->SetPan(pan ? center + (channel == 0 ? pan->left : pan->right)
            : (channel == 0 ? -1.0f : 1.0f));
   }

   for (const auto track : unlinkedTracks) {
      auto &view = ChannelView::Get(*track->GetChannel(0));
      
      //make sure no channel is smaller than its minimum height
      if (view.GetHeight() < view.GetMinimizedHeight())
         view.SetExpandedHeight(view.GetMinimizedHeight());
      totalHeight += view.GetHeight();
      ++nChannels;
   }

   int averageHeight = totalHeight / nChannels;

   for (const auto track : unlinkedTracks)
      // Make tracks the same height
      ChannelView::Get(*track->GetChannel(0)).SetExpandedHeight(averageHeight);
}

/// Swap the left and right channels of a stero track...
void WaveTrackMenuTable::OnSwapChannels(wxCommandEvent &)
{
   // Fix assertion violation in `TrackPanel::OnEnsureVisible` by
   // dispatching any queued event
   // TODO wide wave tracks -- remove this when there is no "leader" distinction
   // any more
   wxTheApp->Yield();

   AudacityProject *const project = &mpData->project;

   auto &trackFocus = TrackFocus::Get( *project );
   const auto pTrack = mpData->pTrack;
   const bool hasFocus = trackFocus.Get() == pTrack;
   static_cast<WaveTrack*>(pTrack)->CopyClipEnvelopes();
   if (auto track = TrackList::SwapChannels(*pTrack))
   {
      if (hasFocus)
         trackFocus.Set(track);

      ProjectHistory::Get( *project ).PushState(
         /* i18n-hint: The string names a track  */
         XO("Swapped Channels in '%s'").Format( track->GetName() ),
         XO("Swap Channels"));
   }

   mpData->result = RefreshCode::RefreshAll;
}

/// Split a stereo track into two tracks...
void WaveTrackMenuTable::OnSplitStereo(wxCommandEvent &)
{
   SplitStereo(true);
   WaveTrack *const pTrack = static_cast<WaveTrack*>(mpData->pTrack);
   AudacityProject *const project = &mpData->project;
   ProjectHistory::Get( *project ).PushState(
   /* i18n-hint: The string names a track  */
      XO("Split stereo track '%s'").Format( pTrack->GetName() ),
      XO("Split"));

   using namespace RefreshCode;
   mpData->result = RefreshAll | FixScrollbars;
}

/// Split a stereo track into two mono tracks...
void WaveTrackMenuTable::OnSplitStereoMono(wxCommandEvent &)
{
   SplitStereo(false);
   WaveTrack *const pTrack = static_cast<WaveTrack*>(mpData->pTrack);
   AudacityProject *const project = &mpData->project;
   ProjectHistory::Get( *project ).PushState(
   /* i18n-hint: The string names a track  */
      XO("Split Stereo to Mono '%s'").Format( pTrack->GetName() ),
      XO("Split to Mono"));

   using namespace RefreshCode;
   mpData->result = RefreshAll | FixScrollbars;
}

PopupMenuTable *WaveTrackControls::GetMenuExtension(Track * pTrack)
{
   static Registry::OrderingPreferenceInitializer init{
      MenuPathStart,
      {
         {wxT("/SubViews/Extra"), wxT("WaveColor,SpectrogramSettings")},
      }
   };

   WaveTrackMenuTable & result = WaveTrackMenuTable::Instance();
   return &result;
}

WaveTrackPopupMenuTable &GetWaveTrackMenuTable()
{
   return WaveTrackMenuTable::Instance();
}

// drawing related
#include "../../../../widgets/ASlider.h"
#include "../../../../TrackPanelDrawingContext.h"
#include "ViewInfo.h"

namespace {

void SliderDrawFunction
( LWSlider *(*Selector)
    (const wxRect &sliderRect, const WaveTrack *t, bool captured, wxWindow*),
  wxDC *dc, const wxRect &rect, const Track *pTrack,
  wxWindow *pParent,
  bool captured, bool highlight )
{
   wxRect sliderRect = rect;
   TrackInfo::GetSliderHorizontalBounds( rect.GetTopLeft(), sliderRect );
   auto wt = static_cast<const WaveTrack*>( pTrack );
   Selector( sliderRect, wt, captured, pParent )->OnPaint(*dc, highlight);
}

void PanSliderDrawFunction
( TrackPanelDrawingContext &context,
  const wxRect &rect, const Track *pTrack )
{
   auto target = dynamic_cast<PanSliderHandle*>( context.target.get() );
   auto dc = &context.dc;
   bool hit = target && target->GetTrack().get() == pTrack;
   bool captured = hit && target->IsClicked();

   const auto artist = TrackArtist::Get( context );
   auto pParent = FindProjectFrame( artist->parent->GetProject() );

   SliderDrawFunction(
      &WaveTrackControls::PanSlider, dc, rect, pTrack,
      pParent, captured, hit);

   const auto &track = static_cast<const WaveTrack &>(*pTrack);
   if (track.NChannels() == 2) {
      auto bounds = rect;
      TrackInfo::GetSliderHorizontalBounds(rect.GetTopLeft(), bounds);
      const auto stereo = track.GetStereoPan().value_or(WaveTrack::StereoPan{});
      const auto center = track.GetPan();
      dc->SetPen(wxPen(theTheme.Colour(clrTrackPanelText)));
      for (bool right : {false, true}) {
         const int y = right ? bounds.GetBottom() - 4 : bounds.y + 4;
         const auto tick = StereoPanX(bounds, center + (right ? stereo.width : -stereo.width));
         const auto handle = StereoPanX(bounds, center + (right ? stereo.right : stereo.left));
         const int direction = right ? -1 : 1;
         const int base = y - 3 * direction;
         const wxPoint marker[]{{tick - 3, base}, {tick + 3, base},
            {tick, base + 5 * direction}};
         dc->SetBrush(wxBrush(theTheme.Colour(clrTrackPanelText)));
         dc->DrawPolygon(3, marker);
         dc->SetBrush(wxBrush(wxColour(135, 135, 135)));
         dc->DrawRoundedRectangle(handle - 6, y - 3, 13, 7, 2);
      }
   }
}

void GainSliderDrawFunction
( TrackPanelDrawingContext &context,
  const wxRect &rect, const Track *pTrack )
{
   auto target = dynamic_cast<GainSliderHandle*>( context.target.get() );
   auto dc = &context.dc;
   bool hit = target && target->GetTrack().get() == pTrack;
   if( hit )
      hit=hit;
   bool captured = hit && target->IsClicked();

   const auto artist = TrackArtist::Get( context );
   auto pParent = FindProjectFrame( artist->parent->GetProject() );

   SliderDrawFunction(
      &WaveTrackControls::GainSlider, dc, rect, pTrack,
      pParent, captured, hit);
}

void StatusDrawFunction
   ( const TranslatableString &string, wxDC *dc, const wxRect &rect )
{
   static const int offset = 3;
   dc->DrawText(string.Translation(), rect.x + offset, rect.y);
}

void Status1DrawFunction
( TrackPanelDrawingContext &context,
  const wxRect &rect, const Track *pTrack )
{
   auto dc = &context.dc;
   auto wt = static_cast<const WaveTrack*>(pTrack);

   /// Returns the string to be displayed in the track label
   /// indicating whether the track is mono, left, right, or
   /// stereo and what sample rate it's using.
   auto rate = wt ? wt->GetRate() : 44100.0;
   TranslatableString s;
   if (!pTrack || TrackList::NChannels(*pTrack) > 1)
      // TODO: more-than-two-channels-message
      // more appropriate strings
      s = XO("Stereo, %dHz");
   else
      s = XO("Mono, %dHz");
   s.Format( (int) (rate + 0.5) );

   StatusDrawFunction( s, dc, rect );
}

void Status2DrawFunction
( TrackPanelDrawingContext &context,
  const wxRect &rect, const Track *pTrack )
{
   auto dc = &context.dc;
   auto wt = static_cast<const WaveTrack*>(pTrack);
   auto format = wt ? wt->GetSampleFormat() : floatSample;
   auto s = GetSampleFormatStr(format);
   StatusDrawFunction( s, dc, rect );
}

}

using TCPLine = TrackInfo::TCPLine;

static const struct WaveTrackTCPLines
   : TCPLines { WaveTrackTCPLines() {
   (TCPLines&)*this =
      PlayableTrackControls::StaticWaveTCPLines();
   insert( end(), {

      { TCPLine::kItemGain, kTrackInfoSliderHeight, kTrackInfoSliderExtra,
        GainSliderDrawFunction },
      { TCPLine::kItemPan, kTrackInfoSliderHeight, kTrackInfoSliderExtra,
        PanSliderDrawFunction },

#ifdef EXPERIMENTAL_DA
      // DA: Does not have status information for a track.
#else
      { TCPLine::kItemStatusInfo1, 12, 0,
        Status1DrawFunction },
      { TCPLine::kItemStatusInfo2, 12, 0,
        Status2DrawFunction },
#endif

   } );
} } waveTrackTCPLines;

namespace {
const TCPLines &MeterTrackTCPLines()
{
   static const auto lines = [] {
      TCPLines result = waveTrackTCPLines;
      const auto pan = std::find_if(result.begin(), result.end(),
         [](const auto &line) { return line.items == TCPLine::kItemPan; });
      result.insert(std::next(pan), {TCPLine::kItemPlaybackMeter, 12, 2, nullptr});
      return result;
   }();
   return lines;
}
}

wxRect WaveTrackControls::PlaybackMeterRect(const wxRect &controls)
{
   const auto [y, height] = CalcItemY(MeterTrackTCPLines(), TCPLine::kItemPlaybackMeter);
   wxRect row{controls.x, controls.y + y, controls.width, height};
   if (TrackInfo::HideTopItem(controls, row))
      return {};
   return row.Deflate(6, 1);
}

void WaveTrackControls::GetGainRect(const wxPoint &topleft, wxRect & dest)
{
   TrackInfo::GetSliderHorizontalBounds( topleft, dest );
   auto results = CalcItemY( waveTrackTCPLines, TCPLine::kItemGain );
   dest.y = topleft.y + results.first;
   dest.height = results.second;
}

void WaveTrackControls::GetPanRect(const wxPoint &topleft, wxRect & dest)
{
   GetGainRect( topleft, dest );
   auto results = CalcItemY( waveTrackTCPLines, TCPLine::kItemPan );
   dest.y = topleft.y + results.first;
}

namespace {
std::array<int, 5> TrackHeightPresets()
{
   const int pan = TrackInfo::TrackHeightForItem(waveTrackTCPLines, TCPLine::kItemPan);
   return {
      TrackInfo::TrackHeightForItem(waveTrackTCPLines, TCPLine::kItemMute),
      TrackInfo::TrackHeightForItem(waveTrackTCPLines, TCPLine::kItemEffects),
      TrackInfo::TrackHeightForItem(waveTrackTCPLines, TCPLine::kItemGain),
      pan, 2 * pan
   };
}

int CurrentWaveTrackHeight(const WaveTrack &track)
{
   return track.Channels().sum([](const auto &channel) {
      return ChannelView::Get(*channel).GetHeight();
   });
}

int NextTrackHeight(int current)
{
   const auto heights = TrackHeightPresets();
   const auto preset = std::find(heights.begin(), heights.end(), current);
   return preset == heights.end() || preset == heights.end() - 1
      ? heights.front() : *std::next(preset);
}

void ApplyTrackHeight(WaveTrack &track, int height)
{
   const auto channels = track.Channels();
   int remainingHeight = height;
   int remainingChannels = static_cast<int>(channels.size());
   for (const auto &channel : channels) {
      auto &view = ChannelView::Get(*channel);
      const int channelHeight = std::max(view.GetMinimizedHeight(),
         remainingHeight / remainingChannels);
      view.SetExpandedHeight(channelHeight);
      view.SetMinimized(false);
      remainingHeight -= channelHeight;
      --remainingChannels;
   }
}
}

void WaveTrackControls::SetRecordingHeight(WaveTrack &track)
{
   ApplyTrackHeight(track, TrackHeightPresets().front());
}

void WaveTrackControls::CycleHeight(WaveTrack &track)
{
   ApplyTrackHeight(track, NextTrackHeight(CurrentWaveTrackHeight(track)));
}

bool WaveTrackControls::CycleAllHeights(TrackList &tracks)
{
   const auto waveTracks = tracks.Any<WaveTrack>();
   if (waveTracks.empty())
      return false;
   const int firstHeight = CurrentWaveTrackHeight(**waveTracks.begin());
   const bool uniform = std::all_of(waveTracks.begin(), waveTracks.end(),
      [firstHeight](const WaveTrack *track) {
         return CurrentWaveTrackHeight(*track) == firstHeight;
      });
   const int next = NextTrackHeight(uniform ? firstHeight : 0);
   for (auto *track : waveTracks)
      ApplyTrackHeight(*track, next);
   return true;
}

void WaveTrackControls::SetHeightsByPan(TrackList &tracks)
{
   const auto heights = TrackHeightPresets();
   for (auto *track : tracks.Any<WaveTrack>())
      ApplyTrackHeight(*track, track->GetPan() == 0.0f ? heights[2] : heights[3]);
}

unsigned WaveTrackControls::DefaultWaveTrackHeight()
{
   return TrackInfo::DefaultTrackHeight( waveTrackTCPLines );
}

const TCPLines &WaveTrackControls::GetTCPLines() const
{
   return gPrefs->Read(AudioIO::TrackMetersPreference, false)
      ? MeterTrackTCPLines() : waveTrackTCPLines;
}

namespace
{
std::unique_ptr<LWSlider>
   gGainCaptured
   , gPanCaptured
   , gGain
   , gPan;
}

LWSlider *WaveTrackControls::GainSlider(
   CellularPanel &panel, const WaveTrack &wt )
{
   auto &controls = TrackControls::Get( wt );
   auto rect = panel.FindRect( controls );
   wxRect sliderRect;
   GetGainRect( rect.GetTopLeft(), sliderRect );
   return GainSlider( sliderRect, &wt, false, &panel );
}

LWSlider * WaveTrackControls::GainSlider
(const wxRect &sliderRect, const WaveTrack *t, bool captured, wxWindow *pParent)
{
   static std::once_flag flag;
   std::call_once( flag, []{ ReCreateGainSlider({}); });
   static auto subscription = theTheme.Subscribe(ReCreateGainSlider);

   wxPoint pos = sliderRect.GetPosition();
   float gain = t ? t->GetGain() : 1.0;

   gGain->Move(pos);
   gGain->Set(gain);
   gGainCaptured->Move(pos);
   gGainCaptured->Set(gain);

   auto slider = (captured ? gGainCaptured : gGain).get();
   slider->SetParent( pParent );
   return slider;
}

void WaveTrackControls::ReCreateGainSlider(ThemeChangeMessage message)
{
   if (message.appearance)
      return;
   const wxPoint point{ 0, 0 };
   wxRect sliderRect;
   GetGainRect(point, sliderRect);

   float defPos = 1.0;
   /* i18n-hint: Title of the Gain slider, used to adjust the volume */
   gGain = std::make_unique<LWSlider>(nullptr, XO("Gain"),
                        wxPoint(sliderRect.x, sliderRect.y),
                        wxSize(sliderRect.width, sliderRect.height),
                        DB_SLIDER);
   gGain->SetDefaultValue(defPos);

   gGainCaptured = std::make_unique<LWSlider>(nullptr, XO("Gain"),
                                wxPoint(sliderRect.x, sliderRect.y),
                                wxSize(sliderRect.width, sliderRect.height),
                                DB_SLIDER);
   gGainCaptured->SetDefaultValue(defPos);
}

LWSlider *WaveTrackControls::PanSlider(
   CellularPanel &panel, const WaveTrack &wt )
{
   auto &controls = TrackControls::Get( wt );
   auto rect = panel.FindRect( controls );
   wxRect sliderRect;
   GetPanRect( rect.GetTopLeft(), sliderRect );
   return PanSlider( sliderRect, &wt, false,  &panel );
}

LWSlider * WaveTrackControls::PanSlider
(const wxRect &sliderRect, const WaveTrack *t, bool captured, wxWindow *pParent)
{
   static std::once_flag flag;
   std::call_once( flag, []{ ReCreatePanSlider({}); });
   static auto subscription = theTheme.Subscribe(ReCreatePanSlider);

   wxPoint pos = sliderRect.GetPosition();
   float pan = t ? t->GetPan() : 0.0;

   gPan->Move(pos);
   gPan->Set(pan);
   gPanCaptured->Move(pos);
   gPanCaptured->Set(pan);

   auto slider = (captured ? gPanCaptured : gPan).get();
   slider->SetParent( pParent );
   return slider;
}

void WaveTrackControls::ReCreatePanSlider(ThemeChangeMessage message)
{
   if (message.appearance)
      return;
   const wxPoint point{ 0, 0 };
   wxRect sliderRect;
   GetPanRect(point, sliderRect);

   float defPos = 0.0;
   /* i18n-hint: Title of the Pan slider, used to move the sound left or right */
   gPan = std::make_unique<LWSlider>(nullptr, XO("Pan"),
                       wxPoint(sliderRect.x, sliderRect.y),
                       wxSize(sliderRect.width, sliderRect.height),
                       PAN_SLIDER);
   gPan->SetDefaultValue(defPos);

   gPanCaptured = std::make_unique<LWSlider>(nullptr, XO("Pan"),
                               wxPoint(sliderRect.x, sliderRect.y),
                               wxSize(sliderRect.width, sliderRect.height),
                               PAN_SLIDER);
   gPanCaptured->SetDefaultValue(defPos);
}

using DoGetWaveTrackControls = DoGetControls::Override< WaveTrack >;
DEFINE_ATTACHED_VIRTUAL_OVERRIDE(DoGetWaveTrackControls) {
   return [](WaveTrack &track) {
      return std::make_shared<WaveTrackControls>( track.SharedPointer() );
   };
}

using GetDefaultWaveTrackHeight = GetDefaultTrackHeight::Override< WaveTrack >;
DEFINE_ATTACHED_VIRTUAL_OVERRIDE(GetDefaultWaveTrackHeight) {
   return [](WaveTrack &) {
      return WaveTrackControls::DefaultWaveTrackHeight();
   };
}

