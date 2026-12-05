/*!********************************************************************
*
 Audacity: A Digital Audio Editor

 WaveTrackAffordanceControls.cpp

 Vitaly Sverchinsky

 **********************************************************************/

#include "WaveTrackAffordanceControls.h"

#include <wx/dc.h>
#include <wx/frame.h>
#include <wx/checkbox.h>
#include <wx/spinctrl.h>
#include <wx/sizer.h>
#include <wx/stattext.h>
#include "../../../../CommonCommandFlags.h"
#include "../../../../effects/EBUR128.h"
#include "AudacityMessageBox.h"

#include "AllThemeResources.h"
#include "../../../../commands/CommandContext.h"
#include "../../../../commands/CommandFlag.h"
#include "../../../../commands/CommandFunctors.h"
#include "../../../../commands/CommandManager.h"
#include "../../../../TrackPanelMouseEvent.h"
#include "../../../../TrackArt.h"
#include "../../../../TrackArtist.h"
#include "../../../../TrackPanelDrawingContext.h"
#include "ViewInfo.h"
#include "WaveTrack.h"
#include "WaveClip.h"
#include "WaveTrackUtilities.h"
#include "UndoManager.h"
#include "ShuttleGui.h"
#include "../../../../ProjectWindows.h"
#include "../../../../commands/AudacityCommand.h"

#include "../../../ui/TextEditHelper.h"
#include "../../../ui/SelectHandle.h"
#include "WaveChannelView.h"//need only ClipParameters
#include "WaveTrackAffordanceHandle.h"

#include "ProjectHistory.h"
#include "../../../../ProjectSettings.h"
#include "SelectionState.h"
#include "../../../../RefreshCode.h"
#include "Theme.h"
#include "../../../../../images/Cursors.h"
#include "../../../../HitTestResult.h"
#include "../../../../TrackPanel.h"
#include "../../../../TrackPanelAx.h"

#include "../WaveTrackUtils.h"

#include "WaveClipAdjustBorderHandle.h"
#include "WaveClipUtilities.h"

#include "ChangeClipSpeedDialog.h"

#include "BasicUI.h"
#include "../../../../toolbars/OperationsToolBar.h"
#include "UserException.h"


class SetWaveClipNameCommand : public AudacityCommand
{
public:
    static const ComponentInterfaceSymbol Symbol;

    ComponentInterfaceSymbol GetSymbol() const override
    {
        return Symbol;
    }
    void PopulateOrExchange(ShuttleGui& S) override
    {
        S.AddSpace(0, 5);

        S.StartMultiColumn(2, wxALIGN_CENTER);
        {
            S.TieTextBox(XXO("Name:"), mName, 60);
        }
        S.EndMultiColumn();
    }
public:
    wxString mName;
};

const ComponentInterfaceSymbol SetWaveClipNameCommand::Symbol
{ XO("Set Wave Clip Name") };

//Handle which is used to send mouse events to TextEditHelper
class WaveClipTitleEditHandle final : public UIHandle
{
    std::shared_ptr<TextEditHelper> mHelper;
public:

    WaveClipTitleEditHandle(const std::shared_ptr<TextEditHelper>& helper)
        : mHelper(helper)
    { }

   ~WaveClipTitleEditHandle()
   {
   }

    Result Click(const TrackPanelMouseEvent& event, AudacityProject* project) override
    {
        if (mHelper->OnClick(event.event, project))
            return RefreshCode::RefreshCell;
        return RefreshCode::RefreshNone;
    }

    Result Drag(const TrackPanelMouseEvent& event, AudacityProject* project) override
    {
        if (mHelper->OnDrag(event.event, project))
            return RefreshCode::RefreshCell;
        return RefreshCode::RefreshNone;
    }

    HitTestPreview Preview(const TrackPanelMouseState& state, AudacityProject* pProject) override
    {
        static auto ibeamCursor =
            ::MakeCursor(wxCURSOR_IBEAM, IBeamCursorXpm, 17, 16);
        return {
           XO("Click and drag to select text"),
           ibeamCursor.get()
        };
    }

    Result Release(const TrackPanelMouseEvent& event, AudacityProject* project, wxWindow*) override
    {
        if (mHelper->OnRelease(event.event, project))
            return RefreshCode::RefreshCell;
        return RefreshCode::RefreshNone;
    }

    Result Cancel(AudacityProject* project) override
    {
        if (mHelper)
        {
            mHelper->Cancel(project);
            mHelper.reset();
        }
        return RefreshCode::RefreshAll;
    }
};

WaveTrackAffordanceControls::WaveTrackAffordanceControls(const std::shared_ptr<Track>& pTrack)
    : CommonTrackCell{ pTrack, 0 }
    , mClipNameFont{ wxFontInfo{} }
{
    if (auto trackList = pTrack->GetOwner())
    {
        mTrackListEventSubscription = trackList->Subscribe(
            *this, &WaveTrackAffordanceControls::OnTrackListEvent);
        if(auto project = trackList->GetOwner())
        {
            auto& viewInfo = ViewInfo::Get(*project);
            mSelectionChangeSubscription =
                viewInfo.selectedRegion.Subscribe(
                    *this,
                    &WaveTrackAffordanceControls::OnSelectionChange);
        }
    }
}

std::vector<UIHandlePtr> WaveTrackAffordanceControls::HitTest(const TrackPanelMouseState& state, const AudacityProject* pProject)
{
    std::vector<UIHandlePtr> results;

    auto px = state.state.m_x;
    auto py = state.state.m_y;

    const auto rect = state.rect;

    auto track = std::static_pointer_cast<WaveTrack>(FindTrack());
    // Assume only leader channels have affordance areas
    assert(track->IsLeader());

    {
        auto handle = WaveClipAdjustBorderHandle::HitAnywhere(
            mClipBorderAdjustHandle,
            track,
            pProject,
            state);

        if (handle)
            results.push_back(handle);
    }

    if (mTextEditHelper && mTextEditHelper->GetBBox().Contains(px, py))
    {
        results.push_back(
            AssignUIHandlePtr(
                mTitleEditHandle,
                std::make_shared<WaveClipTitleEditHandle>(mTextEditHelper)
            )
        );
    }

    const auto waveTrack = std::static_pointer_cast<WaveTrack>(track->SubstitutePendingChangedTrack());
    auto& zoomInfo = ViewInfo::Get(*pProject);
    const auto intervals = waveTrack->Intervals();
    for(auto it = intervals.begin(); it != intervals.end(); ++it)
    {
        if (it == mEditedInterval)
            continue;

        auto interval = *it;
        if (WaveChannelView::HitTest(*interval->GetClip(0), zoomInfo, state.rect, {px, py}))
        {
            results.push_back(
                AssignUIHandlePtr(
                    mAffordanceHandle,
                    std::make_shared<WaveTrackAffordanceHandle>(track, interval->GetClip(0))
                )
            );
            mFocusInterval = it;
            break;
        }
    }

    const auto& settings = ProjectSettings::Get(*pProject);
    const auto currentTool = settings.GetTool();
    if (currentTool == ToolCodes::multiTool || currentTool == ToolCodes::selectTool)
    {
        results.push_back(
            SelectHandle::HitTest(
                mSelectHandle, state, pProject,
                ChannelView::Get(*track).shared_from_this()
            )
        );
    }

    return results;
}

void WaveTrackAffordanceControls::Draw(TrackPanelDrawingContext& context, const wxRect& rect, unsigned iPass)
{
    if (iPass == TrackArtist::PassBackground) {
        auto track = FindTrack();
        const auto artist = TrackArtist::Get(context);

        TrackArt::DrawBackgroundWithSelection(context, rect, track.get(), artist->blankSelectedBrush, artist->blankBrush);

        mVisibleIntervals.clear();

        const auto waveTrack = std::static_pointer_cast<WaveTrack>(track->SubstitutePendingChangedTrack());
        const auto& zoomInfo = *artist->pZoomInfo;
        {
            wxDCClipper dcClipper(context.dc, rect);

            context.dc.SetTextBackground(wxTransparentColor);
            context.dc.SetTextForeground(theTheme.Colour(clrClipNameText));
            context.dc.SetFont(mClipNameFont);

            auto px = context.lastState.m_x;
            auto py = context.lastState.m_y;

            const auto intervals = waveTrack->Intervals();
            for(auto it = intervals.begin(); it != intervals.end(); ++it)
            {
                auto interval = *it;
                auto affordanceRect
                   = ClipParameters::GetClipRect(*interval->GetClip(0), zoomInfo, rect);
                if (!affordanceRect.Intersects(rect))
                   continue;

                if(!WaveChannelView::ClipDetailsVisible(*interval->GetClip(0), zoomInfo, rect))
                {
                   TrackArt::DrawClipFolded(context.dc, affordanceRect);
                   continue;
                }

                const auto selected = GetSelectedInterval() == it;
                const auto highlight = selected || affordanceRect.Contains(px, py);
                const auto titleRect = TrackArt::DrawClipAffordance(context.dc, affordanceRect, highlight, selected);
                auto displayName = interval->GetName();
                const auto leftGain = interval->GetClip(0)->GetClipGainLabel();
                const auto rightClip = waveTrack->NChannels() > 1 ? interval->GetClip(1) : nullptr;
                const auto rightGain = rightClip ? rightClip->GetClipGainLabel() : leftGain;
                if (leftGain != rightGain)
                   displayName += wxString::Format(" (L %s / R %s)",
                      leftGain.empty() ? wxString{"0 dB"} : leftGain,
                      rightGain.empty() ? wxString{"0 dB"} : rightGain);
                else if (!leftGain.empty())
                   displayName += " (" + leftGain + ")";
                if (mTextEditHelper && mEditedInterval == it)
                {
                    if(!mTextEditHelper->Draw(context.dc, titleRect))
                    {
                        mTextEditHelper->Cancel(nullptr);
                        TrackArt::DrawAudioClipTitle(
                           context.dc, titleRect, displayName,
                           interval->GetStretchRatio());
                    }
                }
                else if (TrackArt::DrawAudioClipTitle(
                            context.dc, titleRect, displayName,
                            interval->GetStretchRatio()))
                {
                   mVisibleIntervals.push_back(it);
                }
            }
        }

    }
}

bool WaveTrackAffordanceControls::IsIntervalVisible(const IntervalIterator& it) const noexcept
{
    return std::find(mVisibleIntervals.begin(),
                     mVisibleIntervals.end(),
                     it) != mVisibleIntervals.end();
}

bool WaveTrackAffordanceControls::StartEditClipName(AudacityProject& project, IntervalIterator it)
{
    bool useDialog{ false };
    gPrefs->Read(wxT("/GUI/DialogForNameNewLabel"), &useDialog, false);

    auto interval = *it;
    if(!interval)
        return false;

    if (useDialog)
    {
        SetWaveClipNameCommand Command;
        auto oldName = interval->GetName();
        Command.mName = oldName;
        auto result = Command.PromptUser(&GetProjectFrame(project));
        if (result && Command.mName != oldName)
        {
            interval->SetName(Command.mName);
            ProjectHistory::Get(project).PushState(XO("Modified Clip Name"),
                XO("Clip Name Edit"));
        }
    }
    else if(it != mEditedInterval)
    {
        if(!IsIntervalVisible(it))
           return false;

        if (mTextEditHelper)
            mTextEditHelper->Finish(&project);

        mEditedInterval = it;
        mTextEditHelper = MakeTextEditHelper(interval->GetName());
    }

    return true;
}

auto WaveTrackAffordanceControls::GetSelectedInterval() const -> IntervalIterator
{
    if (auto handle = mAffordanceHandle.lock())
    {
        return handle->Clicked() ? mFocusInterval : IntervalIterator{};
    }
    return {};
}

namespace {

auto FindAffordance(WaveTrack &track)
{
   auto &view = ChannelView::Get(track);
   auto pAffordance = view.GetAffordanceControls();
   return std::dynamic_pointer_cast<WaveTrackAffordanceControls>(
      pAffordance );
}

std::pair<WaveTrack*, ChannelGroup::IntervalIterator<WaveTrack::Interval>>
SelectedIntervalOfFocusedTrack(AudacityProject &project)
{
   // Note that TrackFocus may change its state as a side effect, defining
   // a track focus if there was none
   if (auto pWaveTrack =
      dynamic_cast<WaveTrack *>(TrackFocus::Get(project).Get())) {
      if (FindAffordance(*pWaveTrack)) {
         auto &viewInfo = ViewInfo::Get(project);
         auto intervals = pWaveTrack->Intervals();

         auto it = std::find_if(intervals.begin(), intervals.end(), [&](const auto& interval)
         {
            return interval->Start() == viewInfo.selectedRegion.t0() &&
               interval->End() == viewInfo.selectedRegion.t1();
         });

         if(it != intervals.end())
            return { pWaveTrack, it };
      }
   }
   return {};
}

// condition for enabling the command
const ReservedCommandFlag &SomeClipIsSelectedFlag()
{
   static ReservedCommandFlag flag{
      [](const AudacityProject &project){
         // const_cast isn't pretty but not harmful in this case
         return SelectedIntervalOfFocusedTrack(const_cast<AudacityProject&>(project)).first != nullptr;
      }
   };
   return flag;
}

const ReservedCommandFlag &StretchedClipIsSelectedFlag()
{
   static ReservedCommandFlag flag{
      [](const AudacityProject &project){
         // const_cast isn't pretty but not harmful in this case
         auto result = SelectedIntervalOfFocusedTrack(
            const_cast<AudacityProject&>(project));

         auto interval = *result.second;
         return interval != nullptr && !interval->StretchRatioEquals(1.0);
      }
   };
   return flag;
}

}

unsigned WaveTrackAffordanceControls::CaptureKey(wxKeyEvent& event, ViewInfo& viewInfo, wxWindow* pParent, AudacityProject* project)
{
    if (!mTextEditHelper
       || !mTextEditHelper->CaptureKey(event.GetKeyCode(), event.GetModifiers()))
       // Handle the event if it can be processed by the text editor (if any)
       event.Skip();
    return RefreshCode::RefreshNone;
}


unsigned WaveTrackAffordanceControls::KeyDown(wxKeyEvent& event, ViewInfo& viewInfo, wxWindow*, AudacityProject* project)
{
    auto keyCode = event.GetKeyCode();

    if (mTextEditHelper)
    {
       if (!mTextEditHelper->OnKeyDown(keyCode, event.GetModifiers(), project)
          && !TextEditHelper::IsGoodEditKeyCode(keyCode))
          event.Skip();

       return RefreshCode::RefreshCell;
    }
    return RefreshCode::RefreshNone;
}

unsigned WaveTrackAffordanceControls::Char(wxKeyEvent& event, ViewInfo& viewInfo, wxWindow* pParent, AudacityProject* project)
{
    if (mTextEditHelper && mTextEditHelper->OnChar(event.GetUnicodeKey(), project))
        return RefreshCode::RefreshCell;
    return RefreshCode::RefreshNone;
}

unsigned WaveTrackAffordanceControls::LoseFocus(AudacityProject *)
{
   return ExitTextEditing();
}

void WaveTrackAffordanceControls::OnTextEditFinished(AudacityProject* project, const wxString& text)
{
    if (auto interval = *mEditedInterval)
    {
        if (text != interval->GetName()) {
            interval->SetName(text);

            ProjectHistory::Get(*project).PushState(XO("Modified Clip Name"),
                XO("Clip Name Edit"));
        }
    }
    ResetClipNameEdit();
}

void WaveTrackAffordanceControls::OnTextEditCancelled(AudacityProject* project)
{
    ResetClipNameEdit();
}

void WaveTrackAffordanceControls::OnTextModified(AudacityProject* project, const wxString& text)
{
    //Nothing to do
}

void WaveTrackAffordanceControls::OnTextContextMenu(AudacityProject* project, const wxPoint& position)
{
}

void WaveTrackAffordanceControls::ResetClipNameEdit()
{
    mTextEditHelper.reset();
    mEditedInterval = {};
}

void WaveTrackAffordanceControls::OnTrackListEvent(const TrackListEvent& evt)
{
    if (evt.mType == TrackListEvent::SELECTION_CHANGE)
       ExitTextEditing();
}

void WaveTrackAffordanceControls::OnSelectionChange(NotifyingSelectedRegionMessage)
{
    ExitTextEditing();
}

unsigned WaveTrackAffordanceControls::ExitTextEditing()
{
    using namespace RefreshCode;
    if (mTextEditHelper)
    {
        if (auto trackList = FindTrack()->GetOwner())
        {
            mTextEditHelper->Finish(trackList->GetOwner());
        }
        ResetClipNameEdit();
        return RefreshCell;
    }
    return RefreshNone;
}

bool WaveTrackAffordanceControls::OnTextCopy(AudacityProject& project)
{
   if (mTextEditHelper)
   {
      mTextEditHelper->CopySelectedText(project);
      return true;
   }
   return false;
}

bool WaveTrackAffordanceControls::OnTextCut(AudacityProject& project)
{
   if (mTextEditHelper)
   {
      mTextEditHelper->CutSelectedText(project);
      return true;
   }
   return false;
}

bool WaveTrackAffordanceControls::OnTextPaste(AudacityProject& project)
{
   if (mTextEditHelper)
   {
      mTextEditHelper->PasteSelectedText(project);
      return true;
   }
   return false;
}

bool WaveTrackAffordanceControls::OnTextSelect(AudacityProject& project)
{
   if (mTextEditHelper)
   {
      mTextEditHelper->SelectAll();
      return true;
   }
   return false;
}

unsigned WaveTrackAffordanceControls::OnAffordanceClick(const TrackPanelMouseEvent& event, AudacityProject* project)
{
    auto& viewInfo = ViewInfo::Get(*project);
    if (mTextEditHelper)
    {
        if (auto interval = *mEditedInterval)
        {
            auto affordanceRect = ClipParameters::GetClipRect(*interval->GetClip(0), viewInfo, event.rect);
            if (!affordanceRect.Contains(event.event.GetPosition()))
               return ExitTextEditing();
        }
    }
    else if (auto interval = *mFocusInterval)
    {
        if (event.event.LeftDClick())
        {
            auto affordanceRect = ClipParameters::GetClipRect(*interval->GetClip(0), viewInfo, event.rect);
            if (affordanceRect.Contains(event.event.GetPosition()) &&
                StartEditClipName(*project, mFocusInterval))
            {
                event.event.Skip(false);
                return RefreshCode::RefreshCell;
            }
        }
    }
    return RefreshCode::RefreshNone;
}

void WaveTrackAffordanceControls::StartEditSelectedClipName(AudacityProject& project)
{
   auto [track, it] = SelectedIntervalOfFocusedTrack(project);
   if(track != FindTrack().get())
      return;
   StartEditClipName(project, it);
}

namespace
{
void SelectInterval(AudacityProject& project, const WaveTrack::Interval& interval)
{
   auto& viewInfo = ViewInfo::Get(project);
   viewInfo.selectedRegion.setTimes(interval.GetPlayStartTime(), interval.GetPlayEndTime());
   ProjectHistory::Get(project).ModifyState(false);
}
}

void WaveTrackAffordanceControls::StartEditSelectedClipSpeed(
   AudacityProject& project)
{
   auto [track, it] = SelectedIntervalOfFocusedTrack(project);

   if (track != FindTrack().get())
      return;

   auto interval = *it;

   if (!interval)
      return;

   ChangeClipSpeedDialog dlg(*track, *interval, &GetProjectFrame(project));

   if (wxID_OK == dlg.ShowModal())
   {
      PushClipSpeedChangedUndoState(project, 100.0 / interval->GetStretchRatio());
      SelectInterval(project, *interval);
   }
}

void WaveTrackAffordanceControls::OnRenderClipStretching(
   AudacityProject& project)
{
   const auto [track, it] = SelectedIntervalOfFocusedTrack(project);

   if (track != FindTrack().get())
      return;

   auto interval = *it;

   if (!interval || interval->StretchRatioEquals(1.0))
      return;

   WaveTrackUtilities::WithStretchRenderingProgress(
      [track = track, interval = interval](const ProgressReporter& progress) {
         track->ApplyStretchRatio(
            { { interval->GetPlayStartTime(), interval->GetPlayEndTime() } },
            progress);
      },
      XO("Applying..."));

   ProjectHistory::Get(project).PushState(
      XO("Rendered time-stretched audio"), XO("Render"));

   SelectInterval(project, *interval);
}

std::shared_ptr<TextEditHelper> WaveTrackAffordanceControls::MakeTextEditHelper(const wxString& text)
{
    auto helper = std::make_shared<TextEditHelper>(shared_from_this(), text, mClipNameFont);
    helper->SetTextColor(theTheme.Colour(clrClipNameText));
    helper->SetTextSelectionColor(theTheme.Colour(clrClipNameTextSelection));
    return helper;
}

auto WaveTrackAffordanceControls::GetMenuItems(
   const wxRect &rect, const wxPoint *pPosition, AudacityProject *pProject)
      -> std::vector<MenuItem>
{
   return GetWaveClipMenuItems();
}

// Register a menu item

namespace {

// Menu handler functions

void OnEditClipName(const CommandContext &context)
{
   auto &project = context.project;

   if(auto pWaveTrack = dynamic_cast<WaveTrack *>(TrackFocus::Get(project).Get()))
   {
      if(auto pAffordance = FindAffordance(*pWaveTrack))
      {
         pAffordance->StartEditSelectedClipName(project);
         // Refresh so the cursor appears
         TrackPanel::Get(project).RefreshTrack(pWaveTrack);
      }
   }
}

void OnChangeClipSpeed(const CommandContext& context)
{
   auto& project = context.project;

   if (
      auto pWaveTrack =
         dynamic_cast<WaveTrack*>(TrackFocus::Get(project).Get()))
   {
      if (auto pAffordance = FindAffordance(*pWaveTrack))
         pAffordance->StartEditSelectedClipSpeed(project);
   }
}

void OnRenderClipStretching(const CommandContext& context)
{
   auto& project = context.project;

   if (
      auto pWaveTrack =
         dynamic_cast<WaveTrack*>(TrackFocus::Get(project).Get()))
   {
      if (auto pAffordance = FindAffordance(*pWaveTrack))
         pAffordance->OnRenderClipStretching(project);
   }
}

void NormalizeClipGain(const CommandContext &context, bool loudness)
{
   auto &project = context.project;
   auto [track, interval] = SelectedIntervalOfFocusedTrack(project);
   if (!track)
      return;

   std::vector<std::shared_ptr<WaveClip>> clips;
   for (size_t index = 0; index < track->NChannels(); ++index)
      clips.push_back((*interval)->GetClip(index));
   const auto count = clips.size();

   wxDialog dialog{&GetProjectFrame(project), wxID_ANY,
      (loudness ? XO("Normalize Clip Loudness") : XO("Normalize Clip Peak")).Translation()};
   auto *layout = new wxBoxSizer(wxVERTICAL);
   layout->Add(new wxStaticText(&dialog, wxID_ANY,
      (loudness ? XO("Target loudness (LUFS)") : XO("Target peak (dBFS)")).Translation()),
      0, wxALL, 8);
   auto *target = new wxSpinCtrlDouble(&dialog, wxID_ANY);
   target->SetRange(-145.0, 0.0);
   target->SetDigits(2);
   target->SetValue(loudness ? -23.0 : -1.0);
   layout->Add(target, 0, wxEXPAND | wxLEFT | wxRIGHT, 8);
   auto *independent = new wxCheckBox(&dialog, wxID_ANY,
      XO("Normalize stereo channels independently").Translation());
   independent->Enable(count > 1);
   layout->Add(independent, 0, wxALL, 8);
   auto *dualMono = new wxCheckBox(&dialog, wxID_ANY,
      XO("Treat mono as dual mono").Translation());
   dualMono->SetValue(true);
   if (loudness && count == 1)
      layout->Add(dualMono, 0, wxALL, 8);
   else
      dualMono->Hide();
   layout->Add(dialog.CreateSeparatedButtonSizer(wxOK | wxCANCEL), 0, wxEXPAND | wxALL, 8);
   dialog.SetSizerAndFit(layout);
   target->SetFocus();
   if (dialog.ShowModal() != wxID_OK)
      return;

   const bool perChannel = independent->GetValue();
   const auto targetDb = target->GetValue();
   const bool useDualMono = dualMono->GetValue();
   const auto trackLifetime = track->SharedPointer<WaveTrack>();
   std::vector<unsigned> revisions;
   std::vector<std::pair<double, double>> timing;
   for (const auto &clip : clips) {
      revisions.push_back(clip->GetAudioRevision());
      timing.emplace_back(clip->GetPlayStartTime(), clip->GetPlayEndTime());
   }
   const auto stillCurrent = [&] {
      if (trackLifetime->GetOwner().get() != &TrackList::Get(project))
         return false;
      for (size_t channel = 0; channel < clips.size(); ++channel) {
         const auto source = trackLifetime->GetChannel(channel);
         if (!source || clips[channel]->GetAudioRevision() != revisions[channel] ||
             timing[channel] != std::make_pair(clips[channel]->GetPlayStartTime(),
                clips[channel]->GetPlayEndTime()))
            return false;
         const auto &current = source->GetTrack().GetClips();
         if (std::none_of(current.begin(), current.end(), [&](const auto &clip) {
               return clip.get() == clips[channel].get();
            }))
            return false;
      }
      return true;
   };
   const size_t groups = perChannel ? count : 1;
   std::vector<std::unique_ptr<EBUR128>> meters;
   std::vector<double> peak(groups), gains(groups);
   const auto rate = clips.front()->GetRate();
   const auto length = clips.front()->GetVisibleSampleCount();
   if (length <= 0)
      return;
   for (const auto &clip : clips)
      if (clip->GetRate() != rate || clip->GetVisibleSampleCount() != length) {
         AudacityMessageBox(XO("Stereo clip channels must have matching lengths and sample rates."));
         return;
      }

   if (loudness)
      for (size_t group = 0; group < groups; ++group)
         meters.push_back(std::make_unique<EBUR128>(rate, perChannel ? 1 : count));

   constexpr size_t blockSize = 65536;
   std::vector<std::vector<float>> buffer(count, std::vector<float>(blockSize));
   {
      auto *toolbar = OperationsToolBar::Get(project);
      auto progress = toolbar ? toolbar->StartEffectProgress(XO("Analyzing clip"), {},
         BasicUI::ProgressShowCancel, true) : nullptr;
      if (!progress) {
         AudacityMessageBox(XO("The Operations toolbar is busy. Try again when the current operation finishes."));
         return;
      }
      for (sampleCount start = 0; start < length;) {
         const auto size = limitSampleBufferSize(blockSize, length - start);
         for (size_t channel = 0; channel < count; ++channel)
            if (!clips[channel]->GetSamples(0, reinterpret_cast<samplePtr>(buffer[channel].data()),
                  floatSample, start, size))
               return;
         for (size_t sample = 0; sample < size; ++sample) {
            for (size_t channel = 0; channel < count; ++channel) {
               const auto group = perChannel ? channel : 0;
               if (loudness)
                  meters[group]->ProcessSampleFromChannel(buffer[channel][sample],
                     perChannel ? 0 : channel);
               else
                  peak[group] = std::max(peak[group], std::abs(double(buffer[channel][sample])));
            }
            if (loudness)
               for (auto &meter : meters)
                  meter->NextSample();
         }
         start += size;
         if (progress->Poll(start.as_long_long(), length.as_long_long()) !=
               BasicUI::ProgressResult::Success)
            return;
         if (!stillCurrent()) {
            progress.reset();
            AudacityMessageBox(XO("The clip changed during analysis. No gain was applied."));
            return;
         }
      }
   }

   bool changed = false;
   for (size_t group = 0; group < groups; ++group) {
      if (loudness) {
         const auto extent = meters[group]->IntegrativeLoudness();
         const auto monoWeight = perChannel || (count == 1 && useDualMono) ? 2.0 : 1.0;
         if (extent > 0.0)
            gains[group] = std::sqrt(std::pow(10.0, targetDb / 10.0) /
               (extent * monoWeight));
      }
      else if (peak[group] > 0.0)
         gains[group] = std::pow(10.0, targetDb / 20.0) / peak[group];
   }
   for (size_t channel = 0; channel < count; ++channel) {
      const auto gain = gains[perChannel ? channel : 0];
      if (std::isfinite(gain) && gain > 0.0) {
         clips[channel]->SetClipGain(gain, targetDb, loudness);
         changed |= clips[channel]->GetAudioRevision() != revisions[channel];
      }
   }
   if (changed) {
      ProjectHistory::Get(project).PushState(XO("Normalized clip gain"), XO("Clip Gain"));
      TrackPanel::Get(project).RefreshTrack(track);
   }
}

void OnNormalizeClipPeak(const CommandContext &context) { NormalizeClipGain(context, false); }
void OnNormalizeClipLoudness(const CommandContext &context) { NormalizeClipGain(context, true); }

using namespace MenuTable;

// Register menu items

AttachedItem sAttachment{ wxT("Edit/Other/Clip"),
   Command( L"RenameClip", XXO("&Rename Clip..."),
      OnEditClipName, SomeClipIsSelectedFlag(), wxT("Ctrl+F2") )
};

AttachedItem sAttachment2{ wxT("Edit/Other/Clip"),
   Command( L"ChangeClipSpeed", XXO("Change &Speed..."),
      OnChangeClipSpeed, SomeClipIsSelectedFlag() )
};

AttachedItem sAttachment3{ wxT("Edit/Other/Clip"),
   Command( L"RenderClipStretching", XXO("Render Clip S&tretching"),
      OnRenderClipStretching, StretchedClipIsSelectedFlag())
};
AttachedItem sNormalizeClipPeak{ wxT("Edit/Other/Clip"),
   Command(L"NormalizeClipPeak", XXO("Normalize Clip Peak..."),
      OnNormalizeClipPeak, SomeClipIsSelectedFlag() | AudioIONotBusyFlag()) };

AttachedItem sNormalizeClipLoudness{ wxT("Edit/Other/Clip"),
   Command(L"NormalizeClipLoudness", XXO("Normalize Clip Loudness..."),
      OnNormalizeClipLoudness, SomeClipIsSelectedFlag() | AudioIONotBusyFlag()) };

}
