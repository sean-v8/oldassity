/*!********************************************************************
*
 Audacity: A Digital Audio Editor

 WaveTrackAffordanceControls.cpp

 Vitaly Sverchinsky

 **********************************************************************/

#include "WaveTrackAffordanceControls.h"

#include <map>
#include <set>

#include <wx/dc.h>
#include <wx/frame.h>
#include <wx/checkbox.h>
#include <wx/spinctrl.h>
#include <wx/sizer.h>
#include <wx/stattext.h>
#include "../../../../CommonCommandFlags.h"
#include "../../../../Menus.h"
#include "../../../../effects/EBUR128.h"
#include "OldassityMessageBox.h"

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
#include "Sequence.h"
#include "SampleBlock.h"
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
#include "Prefs.h"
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

namespace {
// A stereo reading belongs to the pair. Never reuse it for just one side,
// or combine separate mono readings after their loudness gates ran.
const WaveClip::ImportMeasurement *TitleMeasurement(
   const WaveClip &left, const WaveClip *right)
{
   const auto *m = left.GetImportMeasurement();
   if (!m || !right)
      return m && !m->right ? m : nullptr;
   const auto *r = right->GetImportMeasurement();
   if (!r || !m->right || r->left != m->left || r->right != m->right ||
       r->frames != m->frames || r->rate != m->rate ||
       r->peak != m->peak || r->power != m->power ||
       left.GetSequence(0)->GetBlockArray().front().sb->GetBlockID() != m->left ||
       right->GetSequence(0)->GetBlockArray().front().sb->GetBlockID() != m->right ||
       left.GetClipGain() != right->GetClipGain() ||
       left.GetClipGainTarget() != right->GetClipGainTarget() ||
       left.IsClipGainLoudness() != right->IsClipGainLoudness() ||
       left.IsSharedClipNormalization() != right->IsSharedClipNormalization())
      return nullptr;
   return m;
}

wxString ClipLevels(const WaveClip &clip, const WaveClip::ImportMeasurement &m)
{
   const auto db = 20.0 * std::log10(clip.GetClipGain());
   const bool target = clip.GetClipGainTarget() && !clip.IsSharedClipNormalization();
   const bool lufs = target && clip.IsClipGainLoudness();
   auto text = clip.GetClipGainLabel();
   if (target && text.empty()) {
      // A normalized stem may already have exactly the requested level.
      text = wxString::Format(lufs ? "%+.2fdB to %.2fLUFS" : "%+.2fdB to %.2fdB peak",
         db, *clip.GetClipGainTarget());
   }
   const auto append = [&](const wxString &level) {
      if (!text.empty())
         text += " / ";
      text += level;
   };
   if (!target || lufs)
      append(wxString::Format("%.2fdB peak", 20.0 * std::log10(m.peak) + db));
   if (!lufs && m.power > 0) {
      const double weight = !m.right && gPrefs->ReadBool(wxT("/ClipGain/DualMono"), true)
         ? 2.0 : 1.0;
      // Gain can move quiet blocks across the absolute gate.
      append(wxString::Format("~%.2fLUFS", 10.0 * std::log10(m.power * weight) + db));
   }
   return text;
}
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
                const auto &left = *interval->GetClip(0);
                if (const auto *measurement = TitleMeasurement(left, rightClip.get()))
                   displayName += " (" + ClipLevels(left, *measurement) + ")";
                else if (leftGain != rightGain)
                   displayName += wxString::Format(" (L %s / R %s)",
                      leftGain.empty() ? wxString{"0.00dB"} : leftGain,
                      rightGain.empty() ? wxString{"0.00dB"} : rightGain);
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

struct ClipGainJob
{
   std::shared_ptr<WaveTrack> track;
   std::vector<std::shared_ptr<WaveClip>> clips;
   std::vector<unsigned> revisions;
   std::vector<std::pair<double, double>> timing;
   std::vector<double> result;
   std::optional<WaveClip::ImportMeasurement> measurement;
   bool sharedNormalization{};

   bool IsCurrent(const AudacityProject &project) const
   {
      if (track->GetOwner().get() != &TrackList::Get(project))
         return false;
      for (size_t channel = 0; channel < clips.size(); ++channel) {
         const auto source = track->GetChannel(channel);
         const auto &clip = clips[channel];
         if (!source || clip->GetAudioRevision() != revisions[channel] ||
             timing[channel] != std::make_pair(clip->GetPlayStartTime(), clip->GetPlayEndTime()))
            return false;
         const auto &current = source->GetTrack().GetClips();
         if (std::find(current.begin(), current.end(), clip) == current.end())
            return false;
      }
      return true;
   }
};

std::vector<ClipGainJob> ClipGainSelection(AudacityProject &project, WaveTrack *wholeTrack = nullptr)
{
   std::vector<ClipGainJob> jobs;
   const auto append = [&](WaveTrack &track, WaveTrack::Interval &interval) {
      ClipGainJob job;
      job.track = track.SharedPointer<WaveTrack>();
      for (size_t channel = 0; channel < track.NChannels(); ++channel) {
         auto clip = interval.GetClip(channel);
         if (!clip)
            return;
         job.revisions.push_back(clip->GetAudioRevision());
         job.timing.emplace_back(clip->GetPlayStartTime(), clip->GetPlayEndTime());
         job.clips.push_back(std::move(clip));
      }
      jobs.push_back(std::move(job));
   };

   if (wholeTrack) {
      for (const auto &interval : wholeTrack->Intervals())
         append(*wholeTrack, *interval);
      return jobs;
   }

   const auto [focused, exact] = SelectedIntervalOfFocusedTrack(project);
   if (focused)
      append(*focused, **exact);

   const auto &selection = ViewInfo::Get(project).selectedRegion;
   for (auto track : TrackList::Get(project).Selected<WaveTrack>())
      for (const auto &interval : track->Intervals()) {
         if (focused == track && !jobs.empty() && interval->GetClip(0) == jobs.front().clips.front())
            continue;
         const auto start = selection.t0(), end = selection.t1();
         if ((start == end ? interval->Start() <= start : interval->Start() < end) &&
             interval->End() > start)
            append(*track, *interval);
      }
   return jobs;
}

const ReservedCommandFlag &ClipGainSelectionFlag()
{
   static ReservedCommandFlag flag{[](const AudacityProject &project) {
      return !ClipGainSelection(const_cast<AudacityProject &>(project)).empty();
   }};
   return flag;
}

void RegisterClipGainRepeat(AudacityProject &project,
   void (*action)(const CommandContext &), const TranslatableString &label)
{
   auto &menu = MenuManager::Get(project);
   menu.mRepeatClipGain = action;
   menu.mRepeatClipGainLabel = label;
   CommandManager::Get(project).Modify(wxT("RepeatLastEffect"), label);
}

bool ApplyFixedClipGain(AudacityProject &project, const std::vector<ClipGainJob> &jobs,
   double gain, const TranslatableString &description, bool relative = false)
{
   if (relative && gain == 1.0)
      return false;

   bool changed = false;
   for (const auto &job : jobs)
      for (size_t channel = 0; channel < job.clips.size(); ++channel) {
         auto &clip = *job.clips[channel];
         clip.SetClipGain(relative ? clip.GetClipGain() * gain : gain);
         changed |= clip.GetAudioRevision() != job.revisions[channel];
      }
   if (changed) {
      ProjectHistory::Get(project).PushState(description, XO("Clip Gain"));
      TrackPanel::Get(project).Refresh(false);
   }
   return changed;
}

void OnClearClipGain(const CommandContext &context)
{
   auto &project = context.project;
   if (ApplyFixedClipGain(project, ClipGainSelection(project), 1.0, XO("Cleared clip gain")))
      RegisterClipGainRepeat(project, OnClearClipGain, XO("Repeat Clear Clip Gain"));
}

void SetFixedClipGain(const CommandContext &context, bool repeat)
{
   auto &project = context.project;
   const auto jobs = ClipGainSelection(project);
   if (jobs.empty())
      return;
   constexpr auto key = wxT("/ClipGain/ManualDb");
   constexpr auto adjustmentKey = wxT("/ClipGain/AdjustmentDb");
   constexpr auto relativeKey = wxT("/ClipGain/Relative");
   const bool multiple = jobs.size() > 1;
   bool relative = multiple && gPrefs->ReadBool(relativeKey, true);
   auto db = gPrefs->ReadDouble(relative ? adjustmentKey : key, 0.0);
   if (!repeat) {
      wxDialog dialog{&GetProjectFrame(project), wxID_ANY, XO("Set Clip Gain").Translation()};
      auto *layout = new wxBoxSizer(wxVERTICAL);
      auto *gain = new wxSpinCtrlDouble(&dialog, wxID_ANY, {}, wxDefaultPosition,
         wxDefaultSize, wxSP_ARROW_KEYS, -145.0, 60.0, db, 0.01);
      gain->SetDigits(2);
      gain->SetName(XO("Gain (dB)").Translation());
      layout->Add(new wxStaticText(&dialog, wxID_ANY, XO("Gain (dB)").Translation()), 0, wxALL, 8);
      layout->Add(gain, 0, wxEXPAND | wxLEFT | wxRIGHT, 8);
      if (multiple) {
         auto *adjust = new wxCheckBox(&dialog, wxID_ANY,
            XO("Adjust each clip’s existing gain by this amount").Translation());
         adjust->SetValue(relative);
         adjust->Bind(wxEVT_CHECKBOX, [&, gain](wxCommandEvent &event) {
            relative = event.IsChecked();
            gain->SetValue(gPrefs->ReadDouble(relative ? adjustmentKey : key, 0.0));
         });
         layout->Add(adjust, 0, wxALL, 8);
      }
      layout->Add(dialog.CreateSeparatedButtonSizer(wxOK | wxCANCEL), 0, wxEXPAND | wxALL, 8);
      dialog.SetSizerAndFit(layout);
      gain->SetFocus();
      if (dialog.ShowModal() != wxID_OK)
         return;
      db = gain->GetValue();
      gPrefs->Write(relative ? adjustmentKey : key, db);
      if (multiple)
         gPrefs->Write(relativeKey, relative);
      gPrefs->Flush();
   }
   ApplyFixedClipGain(project, jobs, std::pow(10.0, db / 20.0),
      relative ? XO("Adjusted selected clip gains") : XO("Set clip gain"), relative);
   RegisterClipGainRepeat(project,
      [](const CommandContext &next) { SetFixedClipGain(next, true); },
      XO("Repeat Set Clip Gain"));
}

void OnSetClipGain(const CommandContext &context) { SetFixedClipGain(context, false); }

void NormalizeClipGain(const CommandContext &context, bool loudness, bool repeat = false,
   WaveTrack *wholeTrack = nullptr, std::optional<double> targetOverride = {})
{
   auto &project = context.project;
   auto jobs = ClipGainSelection(project, wholeTrack);
   if (jobs.empty())
      return;
   const bool hasStereo = std::any_of(jobs.begin(), jobs.end(),
      [](const ClipGainJob &job) { return job.clips.size() > 1; });
   const bool hasMono = std::any_of(jobs.begin(), jobs.end(),
      [](const ClipGainJob &job) { return job.clips.size() == 1; });
   const auto key = loudness ? wxT("/ClipGain/Loudness") : wxT("/ClipGain/Peak");
   const wxString independentKey = wxString(key) + "Independent";
   const auto dualMonoKey = wxT("/ClipGain/DualMono");
   const wxString togetherKey = wxString(key) + "Together";
   const bool canGroup = [&] {
      std::set<const WaveTrack *> tracks;
      for (const auto &job : jobs)
         if (!tracks.insert(job.track.get()).second)
            return true;
      return false;
   }();
   bool together = wholeTrack || (canGroup && gPrefs->ReadBool(togetherKey, true));

   auto targetDb = targetOverride.value_or(gPrefs->ReadDouble(key, loudness ? -22.0 : -0.02));
   auto independentChannels = gPrefs->ReadBool(independentKey, false);
   auto useDualMono = gPrefs->ReadBool(dualMonoKey, true);

   if (!repeat && !targetOverride) {
      wxDialog dialog{&GetProjectFrame(project), wxID_ANY,
         (loudness ? XO("Normalize Clip Loudness") : XO("Normalize Clip Peak")).Translation()};
      auto *layout = new wxBoxSizer(wxVERTICAL);
      layout->Add(new wxStaticText(&dialog, wxID_ANY,
         (loudness ? XO("Target loudness (LUFS)") : XO("Target peak (dBFS)")).Translation()),
         0, wxALL, 8);
      auto *target = new wxSpinCtrlDouble(&dialog, wxID_ANY);
      target->SetRange(-145.0, 0.0);
      target->SetDigits(2);
      target->SetValue(targetDb);
      layout->Add(target, 0, wxEXPAND | wxLEFT | wxRIGHT, 8);
      auto *independent = new wxCheckBox(&dialog, wxID_ANY,
         XO("Normalize stereo channels independently").Translation());
      independent->Enable(hasStereo && !together);
      independent->SetValue(independentChannels);
      if (canGroup) {
         auto *group = new wxCheckBox(&dialog, wxID_ANY,
            XO("Apply one gain adjustment to selected clips on each track").Translation());
         group->SetValue(together);
         if (loudness)
            group->SetToolTip(XO("Measure the clips in timeline order without the gaps between them.").Translation());
         group->Bind(wxEVT_CHECKBOX, [&, independent](wxCommandEvent &event) {
            together = event.IsChecked();
            independent->Enable(hasStereo && !together);
         });
         layout->Add(group, 0, wxALL, 8);
      }
      layout->Add(independent, 0, wxALL, 8);
      auto *dualMono = new wxCheckBox(&dialog, wxID_ANY,
         XO("Treat mono as dual mono").Translation());
      dualMono->SetValue(useDualMono);
      if (loudness && hasMono)
         layout->Add(dualMono, 0, wxALL, 8);
      else
         dualMono->Hide();
      layout->Add(dialog.CreateSeparatedButtonSizer(wxOK | wxCANCEL), 0, wxEXPAND | wxALL, 8);
      dialog.SetSizerAndFit(layout);
      target->SetFocus();
      if (dialog.ShowModal() != wxID_OK)
         return;

      independentChannels = independent->GetValue();
      targetDb = target->GetValue();
      useDualMono = dualMono->GetValue();
      gPrefs->Write(key, targetDb);
      if (canGroup)
         gPrefs->Write(togetherKey, together);
      if (hasStereo && !together)
         gPrefs->Write(independentKey, independentChannels);
      if (loudness && hasMono)
         gPrefs->Write(dualMonoKey, useDualMono);
      gPrefs->Flush();
   }

   unsigned long long total{};
   for (const auto &job : jobs) {
      const auto length = job.clips.front()->GetVisibleSampleCount();
      const auto rate = job.clips.front()->GetRate();
      if (!job.IsCurrent(project) || length <= 0)
         return;
      for (const auto &clip : job.clips)
         if (clip->GetVisibleSampleCount() != length || clip->GetRate() != rate) {
            AudacityMessageBox(XO("Stereo clip channels must have matching lengths and sample rates."));
            return;
         }
      total += length.as_long_long();
   }

   std::vector<std::vector<ClipGainJob *>> groups;
   if (together) {
      std::map<WaveTrack *, size_t> indices;
      for (auto &job : jobs) {
         const auto [it, inserted] = indices.try_emplace(job.track.get(), groups.size());
         if (inserted)
            groups.emplace_back();
         groups[it->second].push_back(&job);
      }
      for (auto &group : groups) {
         std::stable_sort(group.begin(), group.end(), [](const auto *a, const auto *b) {
            return a->timing.front().first < b->timing.front().first;
         });
         if (loudness && std::any_of(group.begin(), group.end(), [&](const auto *job) {
               return job->clips.front()->GetRate() != group.front()->clips.front()->GetRate();
            })) {
            AudacityMessageBox(XO("Clips measured together for loudness must have the same sample rate. Uncheck the shared adjustment to normalize them individually."));
            return;
         }
      }
   }
   else
      for (auto &job : jobs)
         groups.push_back({&job});

   auto *toolbar = OperationsToolBar::Get(project);
   auto progress = toolbar ? toolbar->StartEffectProgress(XO("Analyzing clips"), {},
      BasicUI::ProgressShowCancel, true) : nullptr;
   if (!progress) {
      AudacityMessageBox(XO("The Operations toolbar is busy. Try again when the current operation finishes."));
      return;
   }
   const auto abortChanged = [&] {
      progress.reset();
      AudacityMessageBox(XO("A selected clip changed during analysis. No gain was applied."));
   };

   constexpr size_t blockSize = 65536;
   unsigned long long done{};
   for (const auto &members : groups) {
      const auto channels = members.front()->clips.size();
      const bool perChannel = !together && independentChannels && channels > 1;
      const size_t meterCount = perChannel ? channels : 1;
      const auto rate = members.front()->clips.front()->GetRate();
      std::vector<std::unique_ptr<EBUR128>> meters;
      std::vector<double> peaks(meterCount), multipliers(meterCount);
      std::vector<std::vector<float>> buffer(channels, std::vector<float>(blockSize));
      if (loudness)
         for (size_t group = 0; group < meterCount; ++group)
            meters.push_back(std::make_unique<EBUR128>(rate, perChannel ? 1 : channels));

      // Feed the meter continuously across clip boundaries without creating
      // joined audio or passing any samples for gaps between clips.
      for (auto *item : members) {
         const auto &job = *item;
         const auto &clips = job.clips;
         const auto length = clips.front()->GetVisibleSampleCount();
         std::vector<double> existing;
         for (const auto &clip : clips)
            existing.push_back(clip->GetClipGain());
         // For rendered mixes and older split stems, collect both statistics
         // during the existing source scan. Cache only whole, unmodified audio.
         const bool collect = members.size() == 1 && !perChannel && channels <= 2 &&
            rate >= 8000 && !TitleMeasurement(*clips.front(),
               channels == 2 ? clips[1].get() : nullptr) &&
            std::all_of(clips.begin(), clips.end(), [](const auto &clip) {
               return !clip->GetTrimLeft() && !clip->GetTrimRight() &&
                  clip->GetStretchRatio() == 1.0 &&
                  !clip->GetSequence(0)->GetBlockArray().empty();
            });
         const bool reuse = loudness && std::all_of(existing.begin(), existing.end(),
            [](double g) { return g == 1.0; });
         std::unique_ptr<EBUR128> raw;
         if (collect && !reuse)
            raw = std::make_unique<EBUR128>(rate, channels);
         double rawPeak{};
         for (sampleCount start = 0; start < length;) {
            if (!job.IsCurrent(project)) {
               abortChanged();
               return;
            }
            const auto size = limitSampleBufferSize(blockSize, length - start);
            for (size_t channel = 0; channel < channels; ++channel)
               if (!clips[channel]->GetSamples(0, reinterpret_cast<samplePtr>(buffer[channel].data()),
                     floatSample, start, size))
                  return;
            for (size_t sample = 0; sample < size; ++sample) {
               for (size_t channel = 0; channel < channels; ++channel) {
                  const auto group = perChannel ? channel : 0;
                  const auto input = buffer[channel][sample];
                  if (collect) {
                     rawPeak = std::max(rawPeak, std::abs(double(input)));
                     if (raw)
                        raw->ProcessSampleFromChannel(input, channel);
                  }
                  const auto value = input * existing[channel];
                  if (loudness)
                     meters[group]->ProcessSampleFromChannel(value, perChannel ? 0 : channel);
                  else
                     peaks[group] = std::max(peaks[group], std::abs(value));
               }
               if (raw)
                  raw->NextSample();
               if (loudness)
                  for (auto &meter : meters)
                     meter->NextSample();
            }
            start += size;
            done += size;
            if (progress->Poll(done, total) != BasicUI::ProgressResult::Success)
               return;
         }
         if (collect && rawPeak > 0) {
            const auto id = [&](size_t c) {
               return clips[c]->GetSequence(0)->GetBlockArray().front().sb->GetBlockID();
            };
            item->measurement = WaveClip::ImportMeasurement{
               id(0), channels == 2 ? id(1) : 0, length.as_long_long(),
               static_cast<int>(rate), rawPeak, raw ? raw->IntegrativeLoudness() : 0.0};
         }
      }

      for (size_t group = 0; group < meterCount; ++group) {
         if (loudness) {
            const auto extent = meters[group]->IntegrativeLoudness();
            if (auto &m = members.front()->measurement; m && m->power == 0.0 &&
                std::all_of(members.front()->clips.begin(), members.front()->clips.end(),
                   [](const auto &clip) { return clip->GetClipGain() == 1.0; }))
               m->power = extent;
            const auto monoWeight = perChannel || (channels == 1 && useDualMono) ? 2.0 : 1.0;
            if (extent > 0.0)
               multipliers[group] = std::sqrt(std::pow(10.0, targetDb / 10.0) /
                  (extent * monoWeight));
         }
         else if (peaks[group] > 0.0)
            multipliers[group] = std::pow(10.0, targetDb / 20.0) / peaks[group];
      }
      for (auto *job : members) {
         job->sharedNormalization = members.size() > 1;
         for (size_t channel = 0; channel < channels; ++channel)
            job->result.push_back(job->clips[channel]->GetClipGain() *
               multipliers[perChannel ? channel : 0]);
      }
   }

   if (std::any_of(jobs.begin(), jobs.end(),
         [&](const auto &job) { return !job.IsCurrent(project); })) {
      abortChanged();
      return;
   }
   progress.reset();
   bool changed = false;
   for (const auto &job : jobs)
      for (size_t channel = 0; channel < job.clips.size(); ++channel) {
         const auto gain = job.result[channel];
         auto &clip = *job.clips[channel];
         if (job.measurement)
            clip.SetImportMeasurement(*job.measurement);
         if (std::isfinite(gain) && gain > 0.0) {
            const auto base = (clip.IsSharedClipNormalization() || !job.sharedNormalization)
               ? clip.GainBeforeClipNormalization() : clip.GetClipGain();
            clip.SetClipGain(gain, targetDb, loudness, base, job.sharedNormalization);
            changed |= clip.GetAudioRevision() != job.revisions[channel];
         }
      }
   if (changed) {
      ProjectHistory::Get(project).PushState(XO("Normalized clip gain"), XO("Clip Gain"));
      TrackPanel::Get(project).Refresh(false);
   }
   if (wholeTrack)
      return;
   if (loudness)
      RegisterClipGainRepeat(project,
         [](const CommandContext &next) { NormalizeClipGain(next, true, true); },
         XO("Repeat Normalize Clip Loudness"));
   else
      RegisterClipGainRepeat(project,
         [](const CommandContext &next) { NormalizeClipGain(next, false, true); },
         XO("Repeat Normalize Clip Peak"));
}

void OnNormalizeClipPeak(const CommandContext &context) { NormalizeClipGain(context, false); }
void OnNormalizeClipLoudness(const CommandContext &context) { NormalizeClipGain(context, true); }

using namespace MenuTable;

AttachedItem sSetClipGain{ wxT("Edit/Other/Clip"),
   Command(L"SetClipGain", XXO("Set Clip Gain..."),
      OnSetClipGain, ClipGainSelectionFlag() | AudioIONotBusyFlag()) };

AttachedItem sClearClipGain{ wxT("Edit/Other/Clip"),
   Command(L"ClearClipGain", XXO("Clear Clip Gain"),
      OnClearClipGain, ClipGainSelectionFlag() | AudioIONotBusyFlag()) };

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
      OnNormalizeClipPeak, ClipGainSelectionFlag() | AudioIONotBusyFlag()) };

AttachedItem sNormalizeClipLoudness{ wxT("Edit/Other/Clip"),
   Command(L"NormalizeClipLoudness", XXO("Normalize Clip Loudness..."),
      OnNormalizeClipLoudness, ClipGainSelectionFlag() | AudioIONotBusyFlag()) };

}

void NormalizeTrackClips(AudacityProject &project, WaveTrack &track, bool loudness,
   double target)
{
   const CommandContext context{project};
   NormalizeClipGain(context, loudness, false, &track, target);
}
