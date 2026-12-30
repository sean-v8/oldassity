/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "OperationsToolBar.h"
#include "Envelope.h"
#include "WaveClip.h"
#include "../commands/CommandManager.h"
#include "../export/ExportStems.h"
#include "LogWindow.h"
#include <wx/menu.h>
#include <wx/textctrl.h>

#include "../TrackWaveformPreview.h"

#include <map>
#include <wx/log.h>

#include "AudacityException.h"
#include "EffectBase.h"
#include "MixAndRender.h"
#include "RealtimeEffectList.h"
#include "ProjectHistory.h"
#include "ProjectFileIO.h"
#include "AudioIO.h"
#include "ProjectRate.h"
#include "QualitySettings.h"
#include "TimeTrack.h"
#include "ToolManager.h"
#include "ToolDock.h"
#include "Track.h"
#include "UndoManager.h"
#include "WaveTrack.h"
#include "XMLWriter.h"

#include "../CommonCommandFlags.h"
#include "../ProjectWindow.h"
#include "../TrackPanel.h"
#include "ProjectAudioIO.h"
#include "../ProjectWindows.h"
#include <wx/scrolbar.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <limits>
#include <vector>
#include <wx/button.h>
#include <wx/dialog.h>
#include <wx/dcclient.h>
#include "Internat.h"
#include <wx/scrolwin.h>
#include <wx/sizer.h>
#include <wx/evtloop.h>
#include <wx/eventfilter.h>
#include <wx/utils.h>
#include <wx/gauge.h>
#include <wx/stattext.h>

namespace {
using Clock = std::chrono::steady_clock;
constexpr auto activeRenderBudget = std::chrono::milliseconds{12};
constexpr auto idleRenderBudget = std::chrono::milliseconds{32};
constexpr int nextSliceMs = 1;
constexpr int blockedPollMs = 100;
constexpr int progressRange = 10000;
constexpr size_t samplesPerStep = 16384;

wxString FormatTime(long long seconds)
{
   if (seconds >= 3600)
      return wxString::Format("%lld:%02lld:%02lld",
         seconds / 3600, seconds / 60 % 60, seconds % 60);
   return wxString::Format("%lld:%02lld", seconds / 60, seconds % 60);
}

// Compare persisted source state while ignoring the selection changes
// that come with editing another track. This never reads the sample data.
class RenderSourceState final : public XMLWriter
{
public:
   using XMLWriter::WriteAttr;

   void WriteAttr(const wxString &name, bool value) override
   {
      if (name != wxT("isSelected"))
         XMLWriter::WriteAttr(name, value);
   }

   void Write(const wxString &data) override { text += data; }

   wxString text;
};

wxString SourceState(const Track &track)
{
   RenderSourceState state;
   track.WriteXML(state);
   return std::move(state.text);
}

}

struct OperationsToolBar::Render {
   std::uint64_t id{};
   // The mixer borrows tracks and the time-warp envelope. Keep private copies
   // alive until after the mixer and its detached output have been destroyed.
   TrackListHolder sources{ TrackList::Create(nullptr) };
   std::map<const WaveTrack *, std::pair<TrackListHolder, size_t>> checkpoints;
   struct Capture {
      TrackId original;
      wxString signature;
      size_t stages{};
      size_t frames{}, expectedFrames{};
      TrackListHolder audio;
      std::vector<WaveClip *> clips;
   };
   std::map<const WaveTrack *, Capture> captures;
   double mixStart{}, mixEnd{};
   TrackListHolder timeTrack;
   std::unique_ptr<MixRenderJob> job;
   std::vector<std::pair<TrackId, wxString>> originals;
   wxString warpState;
   bool replaceSources{};
   bool nullTest{};
   bool effectsEnabled{true};
   double rate{};
   sampleFormat format{};
   size_t sourceCount{};
   int waveColor{};
   int progress{};
   Clock::duration processingTime{};
   Clock::duration mixerSliceTime{};
   Clock::time_point previousSliceEnd{};
   Clock::time_point lastDisplay{};
   Clock::time_point started{};
   Clock::time_point finished{};
   bool complete{};
   bool validateSources{true};
   TranslatableString label;
};

struct OperationsToolBar::QueueDialog final : wxDialog
{
   struct Item {
      std::uint64_t id;
      wxString label;
      int progress;
      bool cancellable;
   };

   explicit QueueDialog(OperationsToolBar &toolbar)
      : wxDialog(&toolbar, wxID_ANY,
           XO("Operations Queue").Translation(), wxDefaultPosition, wxDefaultSize,
           wxDEFAULT_DIALOG_STYLE | wxRESIZE_BORDER)
      , mToolbar{toolbar}
   {
      auto *layout = safenew wxBoxSizer(wxVERTICAL);
      mList = safenew wxScrolledWindow(this, wxID_ANY);
      mList->SetScrollRate(0, 12);
      mList->SetSizer(safenew wxBoxSizer(wxVERTICAL));
      layout->Add(mList, 1, wxEXPAND | wxALL, 8);

      auto *close = safenew wxButton(this, wxID_CLOSE, XO("Close").Translation());
      close->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) { Hide(); });
      Bind(wxEVT_CLOSE_WINDOW, [this](wxCloseEvent &) { Hide(); });
      layout->Add(close, 0, wxALIGN_RIGHT | wxRIGHT | wxBOTTOM, 8);
      SetSizer(layout);
      SetSize(FromDIP(wxSize(560, 280)));
   }

   void UpdateItems(const std::vector<Item> &items)
   {
      if (!IsShown())
         return;
      if (!mList->GetSizer()->GetItemCount() || items.size() != mRows.size() ||
          !std::equal(items.begin(), items.end(), mRows.begin(),
             [](const Item &item, const Row &row) { return item.id == row.id; }))
      {
         auto *layout = mList->GetSizer();
         layout->Clear(true);
         mRows.clear();
         if (items.empty())
            layout->Add(safenew wxStaticText(mList, wxID_ANY,
               XO("No active or pending operations").Translation()), 0, wxALL, 4);

         for (const auto &item : items) {
            auto *line = safenew wxBoxSizer(wxHORIZONTAL);
            auto *label = safenew wxStaticText(mList, wxID_ANY, wxString{},
               wxDefaultPosition, FromDIP(wxSize(140, -1)),
               wxST_ELLIPSIZE_END | wxST_NO_AUTORESIZE);
            auto *progress = safenew wxGauge(mList, wxID_ANY, progressRange,
               wxDefaultPosition, FromDIP(wxSize(100, -1)));
            auto *cancel = safenew wxButton(mList, wxID_ANY, XO("Cancel").Translation());
            cancel->Bind(wxEVT_BUTTON, [this, id = item.id](wxCommandEvent &) {
               // Updating the list may delete this button.
               CallAfter([this, id] { mToolbar.CancelQueuedRender(id); });
            });
            line->Add(label, 1, wxALIGN_CENTER_VERTICAL | wxRIGHT, 6);
            line->Add(progress, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 6);
            line->Add(cancel, 0, wxALIGN_CENTER_VERTICAL);
            layout->Add(line, 0, wxEXPAND | wxALL, 4);
            mRows.push_back({item.id, label, progress, cancel});
         }
         mList->Layout();
         mList->FitInside();
      }

      for (size_t i = 0; i < items.size(); ++i) {
         const auto &item = items[i];
         const auto &row = mRows[i];
         if (row.label->GetLabel() != item.label) {
            row.label->SetLabel(item.label);
            row.label->SetToolTip(item.label);
         }
         row.progress->SetValue(item.progress);
         row.cancel->Enable(item.cancellable);
      }
   }

private:
   struct Row {
      std::uint64_t id;
      wxStaticText *label;
      wxGauge *progress;
      wxButton *cancel;
   };
   OperationsToolBar &mToolbar;
   wxScrolledWindow *mList{};
   std::vector<Row> mRows;
};

struct OperationsToolBar::EffectProgress final
   : BasicUI::ProgressDialog, wxEventFilter
{
   EffectProgress(OperationsToolBar &toolbar, const TranslatableString &title,
      const TranslatableString &message, unsigned flags, bool allowEdits,
      bool allowScrolling, bool allowLog)
      : toolbar{toolbar}, title{title}, message{message}, flags{flags},
        allowEdits{allowEdits}, allowScrolling{allowScrolling}, allowLog{allowLog}
   {
      projectWindow = &ProjectWindow::Get(toolbar.mProject);
      toolbarWindow = wxGetTopLevelParent(&toolbar);
      // Keep Cancel reachable in the docked toolbar or its floating frame.
      // wxWidgets 3.1 can exempt only one top-level window.
      if (!allowEdits && !allowScrolling) {
         disabler = std::make_unique<wxWindowDisabler>(projectWindow);
         if (toolbarWindow)
            toolbarWindow->Enable();
      }
      if (allowLog) {
         if (auto *log = LogWindow::GetWindow())
            log->Enable();
      }
      if (toolbar.mQueueDialog)
         toolbar.mQueueDialog->Enable();
      wxEvtHandler::AddFilter(this);
   }

   ~EffectProgress() override
   {
      wxEvtHandler::RemoveFilter(this);
      toolbar.mEffectProgress = nullptr;
      FinishStemSyncNotesEdit(toolbar.mProject);
      toolbar.UpdateDisplay();
   }

   int FilterEvent(wxEvent &event) override
   {
      const auto type = event.GetEventType();
      if (allowEdits) {
         if (type == wxEVT_CLOSE_WINDOW && event.GetEventObject() == projectWindow) {
            result = BasicUI::ProgressResult::Cancelled;
            return Event_Ignore;
         }
         return Event_Skip;
      }
      auto *notes = GetFocusedStemSyncNotesEditor();
      if (notes && wxGetTopLevelParent(notes) != projectWindow)
         notes = nullptr;
      if (notes && dynamic_cast<wxKeyEvent *>(&event)) {
         const auto &key = static_cast<const wxKeyEvent &>(event);
         if (type == wxEVT_CHAR_HOOK && key.CmdDown() &&
             !key.AltDown() && !key.ShiftDown()) {
            switch (key.GetKeyCode()) {
            case 'A': notes->SelectAll(); return Event_Ignore;
            case 'C': notes->Copy(); return Event_Ignore;
            case 'V': notes->Paste(); return Event_Ignore;
            case 'X': notes->Cut(); return Event_Ignore;
            }
         }
         return Event_Skip;
      }
      if (allowLog && type == wxEVT_CHAR_HOOK) {
         const auto &key = static_cast<const wxKeyEvent &>(event);
         auto *log = LogWindow::GetWindow();
         auto *text = dynamic_cast<wxTextCtrl *>(wxWindow::FindFocus());
         if (log && text && log->IsDescendant(text) && key.CmdDown() &&
             !key.AltDown() && !key.ShiftDown()) {
            if (key.GetKeyCode() == 'C') {
               text->Copy();
               return Event_Ignore;
            }
            if (key.GetKeyCode() == 'A') {
               text->SelectAll();
               return Event_Ignore;
            }
         }
      }
      if (type == wxEVT_MENU_OPEN)
         return Event_Skip;
      if (type == wxEVT_MENU) {
         const auto id = event.GetId();
         const auto command = CommandManager::Get(toolbar.mProject).GetNameFromNumericID(id);
         if (command == CommandID{wxT("EditStemSyncNotes")}) {
            EditStemSyncNotes(toolbar.mProject);
            return Event_Ignore;
         }
         if (allowLog && command == CommandID{wxT("Log")})
            return Event_Skip;
         if (notes) {
            if (id == wxID_COPY || command == CommandID{wxT("Copy")})
               notes->Copy();
            else if (id == wxID_CUT || command == CommandID{wxT("Cut")})
               notes->Cut();
            else if (id == wxID_PASTE || command == CommandID{wxT("Paste")})
               notes->Paste();
            else if (id == wxID_SELECTALL || command == CommandID{wxT("SelectAll")})
               notes->SelectAll();
            else
               return event.GetEventObject() == notes ? Event_Skip : Event_Ignore;
            return Event_Ignore;
         }
         if (!allowLog)
            return Event_Ignore;
         auto *log = LogWindow::GetWindow();
         auto *text = dynamic_cast<wxTextCtrl *>(wxWindow::FindFocus());
         if (log && text && log->IsDescendant(text)) {
            if (id == wxID_COPY || command == CommandID{wxT("Copy")})
               text->Copy();
            else if (id == wxID_SELECTALL || command == CommandID{wxT("SelectAll")})
               text->SelectAll();
         }
         return Event_Ignore;
      }
      auto *window = dynamic_cast<wxWindow *>(event.GetEventObject());
      if (!window || (allowLog && dynamic_cast<wxMenuBar *>(window)))
         return Event_Skip;
      const auto *top = wxGetTopLevelParent(window);
      if (top != projectWindow && top != toolbarWindow)
         return Event_Skip;
      if (window == toolbar.mCancel || window == toolbar.mStop || window == toolbar.mQueue)
         return Event_Skip;
      if (type == wxEVT_CLOSE_WINDOW && window == projectWindow) {
         result = BasicUI::ProgressResult::Cancelled;
         return Event_Ignore;
      }
      if (IsStemSyncNotesWindow(*window))
         return Event_Skip;
      if (allowScrolling) {
         auto &project = toolbar.mProject;
         if (type == wxEVT_MOUSEWHEEL && window == &GetProjectPanel(project))
            return Event_Skip;
         if (window == &ProjectWindow::Get(project).GetVerticalScrollBar() &&
             (dynamic_cast<wxScrollEvent *>(&event) || dynamic_cast<wxMouseEvent *>(&event)))
            return Event_Skip;
      }
      if (type == wxEVT_CLOSE_WINDOW || type == wxEVT_CONTEXT_MENU ||
          event.GetEventCategory() == wxEVT_CATEGORY_USER_INPUT ||
          event.IsCommandEvent())
         return Event_Ignore;
      return Event_Skip;
   }

   BasicUI::ProgressResult Poll(unsigned long long numerator,
      unsigned long long denominator, const TranslatableString &newMessage) override
   {
      if (!newMessage.empty())
         message = newMessage;
      fraction = denominator
         ? std::min(1.0, static_cast<double>(numerator) / denominator) : 0.0;
      const auto now = Clock::now();
      if (now - lastPaint >= std::chrono::milliseconds{50}) {
         lastPaint = now;
         toolbar.UpdateDisplay();
         if (allowEdits) {
            auto &panel = TrackPanel::Get(toolbar.mProject);
            if (ProjectAudioIO::Get(toolbar.mProject).IsAudioActive())
               panel.UpdatePlaybackPosition();
         }
         if (auto *loop = wxEventLoopBase::GetActive(); loop && !loop->IsYielding()) {
            // Nonmodal operations can run during playback. Let the transport
            // and playhead timers keep updating while this work is in progress.
            auto categories = wxEVT_CATEGORY_UI | wxEVT_CATEGORY_USER_INPUT;
            if (allowEdits)
               categories |= wxEVT_CATEGORY_TIMER;
            loop->YieldFor(categories | wxEVT_CATEGORY_CLIPBOARD);
         }
      }
      return result;
   }

   void SetMessage(const TranslatableString &value) override { message = value; }
   void SetDialogTitle(const TranslatableString &value) override { title = value; }
   void Reinit() override
   {
      started = Clock::now();
      lastPaint = {};
      fraction = 0.0;
      result = BasicUI::ProgressResult::Success;
   }

   OperationsToolBar &toolbar;
   TranslatableString title;
   TranslatableString message;
   unsigned flags;
   const bool allowEdits;
   const bool allowScrolling;
   const bool allowLog;
   Clock::time_point started{Clock::now()};
   Clock::time_point lastPaint{};
   double fraction{};
   BasicUI::ProgressResult result{BasicUI::ProgressResult::Success};
   wxWindow *projectWindow{};
   wxWindow *toolbarWindow{};
   std::unique_ptr<wxWindowDisabler> disabler;
};

Identifier OperationsToolBar::ID()
{
   return wxT("Operations");
}

OperationsToolBar *OperationsToolBar::Get(AudacityProject &project)
{
   return static_cast<OperationsToolBar *>(ToolManager::Get(project).GetToolBar(ID()));
}

OperationsToolBar::OperationsToolBar(AudacityProject &project)
   : ToolBar(project, XO("Operations"), ID())
{
   Bind(wxEVT_TIMER, &OperationsToolBar::OnTimer, this, mTimer.GetId());
   Bind(wxEVT_TIMER, [this](wxTimerEvent &) { UpdateRecordingDisplay(); },
      mRecordingTimer.GetId());
   mUndoSubscription = UndoManager::Get(project).Subscribe([this](UndoRedoMessage event) {
      if (mRender && (event.type == UndoRedoMessage::Pushed ||
             event.type == UndoRedoMessage::Modified ||
             event.type == UndoRedoMessage::UndoOrRedo ||
             event.type == UndoRedoMessage::Reset))
         mRender->validateSources = true;
   });
   mTrackSubscription = TrackList::Get(project).Subscribe([this](const TrackListEvent &event) {
      if (mRender && (event.mType == TrackListEvent::TRACK_DATA_CHANGE ||
             event.mType == TrackListEvent::DELETION || event.mType == TrackListEvent::ADDITION))
         mRender->validateSources = true;
   });
}

OperationsToolBar::~OperationsToolBar()
{
   mTimer.Stop();
   mRecordingTimer.Stop();
   mQueueDialog.reset();
   mRender.reset();
}

void OperationsToolBar::Populate()
{
   mStatus = safenew wxStaticText(this, wxID_ANY, wxString{},
      wxDefaultPosition, wxSize(100, -1), wxST_ELLIPSIZE_END | wxST_NO_AUTORESIZE);
   mProgress = safenew wxGauge(this, wxID_ANY, progressRange, wxDefaultPosition,
      wxSize(32, 12));
   mProgress->SetName(XO("Operation progress").Translation());
   mCancel = safenew wxButton(this, wxID_ANY, XO("Cancel").Translation(),
      wxDefaultPosition, wxSize(-1, toolbarSingle), wxBU_EXACTFIT);
   mCancel->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) {
      if (mEffectProgress && !(mEffectProgress->flags & BasicUI::ProgressShowCancel))
         mEffectProgress->result = BasicUI::ProgressResult::Stopped;
      else if (mEffectProgress)
         Cancel();
      else
         AdvanceRenderQueue();
   });
   mStop = safenew wxButton(this, wxID_ANY, XO("Stop").Translation(),
      wxDefaultPosition, wxSize(-1, toolbarSingle), wxBU_EXACTFIT);
   mStop->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) {
      if (mEffectProgress)
         mEffectProgress->result = BasicUI::ProgressResult::Stopped;
   });

   mTime = safenew wxStaticText(this, wxID_ANY, wxString{});
   mQueue = safenew wxButton(this, wxID_ANY, XO("Queue").Translation(),
      wxDefaultPosition, wxSize(-1, toolbarSingle), wxBU_EXACTFIT);
   mQueue->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) { ShowRenderQueue(); });

   auto *rows = safenew wxBoxSizer(wxVERTICAL);
   rows->Add(mStatus, 1, wxEXPAND);
   auto *controls = safenew wxBoxSizer(wxHORIZONTAL);
   controls->Add(mTime, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 4);
   controls->Add(mProgress, 1, wxALIGN_CENTER_VERTICAL | wxRIGHT, 4);
   controls->Add(mQueue, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 4);
   controls->Add(mStop, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 4);
   controls->Add(mCancel, 0, wxALIGN_CENTER_VERTICAL);
   rows->Add(controls, 0, wxEXPAND);
   mOperationRows = rows;
   Add(rows, 1, wxEXPAND);

   mRecordingClock = safenew wxStaticText(this, wxID_ANY, wxT("00:00:00"),
      wxDefaultPosition, wxDefaultSize, wxST_NO_AUTORESIZE | wxALIGN_CENTER);
   auto font = mRecordingClock->GetFont();
   font.SetFamily(wxFONTFAMILY_TELETYPE);
   font.SetWeight(wxFONTWEIGHT_BOLD);
   mRecordingClock->SetFont(font);
   mRecordingClock->SetMinSize(wxSize(1, 1));
   mRecordingClock->Bind(wxEVT_SIZE, [this](wxSizeEvent &event) {
      event.Skip();
      FitRecordingClock();
   });
   mRecordingClock->SetForegroundColour(wxColour{235, 59, 59});
   mRecordingClock->SetName(XO("Recording position").Translation());
   mRecordingDetails = safenew wxStaticText(this, wxID_ANY, wxString{},
      wxDefaultPosition, wxDefaultSize, wxST_ELLIPSIZE_END | wxST_NO_AUTORESIZE);
   mRecordingDetails->SetMinSize(wxSize(-1, mRecordingDetails->GetCharHeight()));
   mRecordingRows = safenew wxBoxSizer(wxVERTICAL);
   mRecordingRows->Add(mRecordingClock, 1, wxEXPAND);
   mRecordingRows->Add(mRecordingDetails, 0, wxEXPAND);
   Add(mRecordingRows, 1, wxEXPAND);
   mOperationRows->ShowItems(!mRecordingChannels);
   mRecordingRows->ShowItems(mRecordingChannels != 0);

   if (mRecordingChannels)
      StartRecordingDisplay(mRecordingBytesPerSecond, mRecordingChannels);
   else
      UpdateDisplay();
}

wxSize OperationsToolBar::GetDockedSize()
{
   return {GetMinToolbarWidth(), GetMinToolbarHeight()};
}

int OperationsToolBar::GetMinToolbarWidth()
{
   // Leave room for the grabber, resize grip and padding in the base toolbar.
   return 220 + (mCancel ? mCancel->GetBestSize().x : 0);
}

void OperationsToolBar::EnableDisableButtons()
{
   if (!mCancel || mRecordingChannels)
      return;
   const auto flags = mEffectProgress ? mEffectProgress->flags : 0;
   const bool stop = flags & BasicUI::ProgressShowStop;
   const bool cancel = flags & BasicUI::ProgressShowCancel;
   const auto label = (stop && !cancel ? XO("Stop") : XO("Cancel")).Translation();
   bool relayout = mStop->Show(stop && cancel);
   relayout |= mCancel->Show(!mEffectProgress || stop || cancel);
   if (mCancel->GetLabel() != label) {
      mCancel->SetLabel(label);
      relayout = true;
   }
   mCancel->Enable(IsRunning());
   mQueue->Enable(IsRunning());
   if (relayout)
      Layout();
}

void OperationsToolBar::StartRecordingDisplay(double bytesPerSecond, unsigned channels)
{
   mRecordingBytesPerSecond = bytesPerSecond;
   mRecordingChannels = channels;
   if (!mRecordingClock)
      return;

   ToolManager::Get(mProject).Expose(ID(), true);
   mOperationRows->ShowItems(false);
   mRecordingRows->ShowItems(true);
   mShownRecordSecond = -1;
   mRecordingClock->SetLabel(wxT("00:00:00"));
   mRecordingDetails->SetLabel(XO("%d recording channels").Format(channels).Translation());
   mRecordingDetails->SetToolTip(ProjectFileIO::Get(mProject).GetFileName());
   Layout();
   FitRecordingClock();
   UpdateRecordingDisplay();
   mRecordingTimer.Start(250);
}

void OperationsToolBar::StopRecordingDisplay()
{
   mRecordingTimer.Stop();
   mRecordingChannels = 0;
   if (mRecordingRows) {
      mRecordingRows->ShowItems(false);
      mOperationRows->ShowItems(true);
      UpdateDisplay();
      Layout();
   }
}

void OperationsToolBar::FitRecordingClock()
{
   if (!mRecordingClock || !mRecordingClock->IsShown())
      return;
   const auto size = mRecordingClock->GetClientSize();
   if (size.x < 4 || size.y < 4)
      return;

   wxClientDC dc(mRecordingClock);
   auto font = mRecordingClock->GetFont();
   const auto label = mRecordingClock->GetLabel();
   int low = 1, high = size.y, best = 1;
   while (low <= high) {
      const int points = low + (high - low) / 2;
      font.SetPointSize(points);
      dc.SetFont(font);
      wxCoord width{}, height{};
      dc.GetTextExtent(label, &width, &height);
      if (width <= size.x - 4 && height <= size.y - 2) {
         best = points;
         low = points + 1;
      }
      else
         high = points - 1;
   }
   if (mRecordingClock->GetFont().GetPointSize() != best) {
      font.SetPointSize(best);
      mRecordingClock->SetFont(font);
   }
}

void OperationsToolBar::UpdateRecordingDisplay()
{
   auto *audio = AudioIO::Get();
   if (!mRecordingChannels || !audio || !mRecordingClock ||
       !ProjectAudioIO::Get(mProject).IsAudioActive())
      return;
   const auto time = audio->GetStreamTime();
   if (std::isfinite(time) && time >= 0) {
      const auto seconds = static_cast<long long>(time);
      if (seconds != mShownRecordSecond) {
         const auto previousLength = mRecordingClock->GetLabel().length();
         mShownRecordSecond = seconds;
         mRecordingClock->SetLabel(wxString::Format(wxT("%02lld:%02lld:%02lld"),
            seconds / 3600, (seconds / 60) % 60, seconds % 60));
         if (mRecordingClock->GetLabel().length() != previousLength)
            FitRecordingClock();
      }
   }

   const auto free = ProjectFileIO::Get(mProject).GetFreeDiskSpace().GetValue();
   const auto details = free >= 0 && mRecordingBytesPerSecond > 0
      ? XO("~%s left · %s free · %d ch").Format(
           FormatTime(static_cast<long long>(free / mRecordingBytesPerSecond)),
           Internat::FormatSize(wxLongLong(free)), mRecordingChannels)
      : XO("%d recording channels · space unknown").Format(mRecordingChannels);
   const auto message = details.Translation();
   if (mRecordingDetails->GetLabel() != message)
      mRecordingDetails->SetLabel(message);
}

void OperationsToolBar::UpdateDisplay()
{
   if (mRecordingChannels)
      return;
   TranslatableString label;
   wxString timing;
   int progress{};
   if (mEffectProgress) {
      const auto &effect = *mEffectProgress;
      label = effect.message.empty() ? effect.title : effect.message;
      progress = static_cast<int>(effect.fraction * progressRange);
      if (!(effect.flags & BasicUI::ProgressHideTime)) {
         const auto elapsed = std::chrono::duration<double>(Clock::now() - effect.started).count();
         timing = FormatTime(static_cast<long long>(elapsed));
         if (elapsed >= 0.5 && effect.fraction > 0.0) {
            const auto remaining = std::ceil(elapsed * (1.0 - effect.fraction) / effect.fraction);
            if (remaining <= std::numeric_limits<int>::max())
               timing += wxT("<") + FormatTime(static_cast<long long>(remaining));
         }
      }
   }
   else if (mRender) {
      const auto &render = *mRender;
      label = render.complete ? XO("Waiting to add result: %s").Format(render.label)
                              : render.label;
      progress = render.progress;
      const auto end = render.complete ? render.finished : Clock::now();
      timing = FormatTime(std::chrono::duration_cast<std::chrono::seconds>(
         end - render.started).count());
      const auto time = std::chrono::duration<double>(render.processingTime).count();
      if (!render.complete && time >= 0.5) {
         const auto elapsed = render.job->Elapsed();
         const auto duration = render.job->Duration();
         if (elapsed > 0.0 && elapsed < duration) {
            const auto remaining = std::ceil(time * (duration - elapsed) / elapsed);
            if (remaining <= std::numeric_limits<int>::max())
               timing += wxT("<") + FormatTime(static_cast<long long>(remaining));
         }
      }
   }
   auto message = label.Translation();
   message.Replace(wxT("\n"), wxT(" "));
   message.Trim();
   mStatus->SetLabel(message);
   mStatus->SetToolTip(XO("%s\nDouble-click to widen to the dock edge.")
      .Format(label).Translation());
   mProgress->SetValue(progress);
   if (mTime->GetLabel() != timing) {
      mTime->SetLabel(timing);
      Layout();
   }
   const auto queueLabel = mRenderQueue.empty() ? XO("Queue")
      : XO("Queue (%d)").Format(static_cast<int>(mRenderQueue.size()));
   if (mQueue->GetLabel() != queueLabel.Translation()) {
      mQueue->SetLabel(queueLabel.Translation());
      Layout();
   }
   EnableDisableButtons();
   UpdateQueueDisplay();
}

void OperationsToolBar::ShowRenderQueue()
{
   if (!mQueueDialog)
      mQueueDialog = std::make_unique<QueueDialog>(*this);
   mQueueDialog->Show();
   UpdateQueueDisplay();
   mQueueDialog->Raise();
}

void OperationsToolBar::UpdateQueueDisplay()
{
   if (!mQueueDialog || !mQueueDialog->IsShown())
      return;

   std::vector<QueueDialog::Item> items;
   if (mEffectProgress) {
      const auto &effect = *mEffectProgress;
      const auto &label = effect.message.empty() ? effect.title : effect.message;
      items.push_back({0, label.Translation(),
         static_cast<int>(effect.fraction * progressRange), false});
   }
   if (mRender) {
      auto status = mRender->complete ? XO("Waiting to add result: %s") :
         mEffectProgress ? XO("Paused: %s") : XO("Active: %s");
      items.push_back({mRender->id, status.Format(mRender->label).Translation(),
         mRender->progress, !mEffectProgress});
   }
   for (const auto &render : mRenderQueue)
      items.push_back({render->id, XO("Pending: %s").Format(render->label).Translation(),
         0, !mEffectProgress});
   mQueueDialog->UpdateItems(items);
}

void OperationsToolBar::CancelQueuedRender(std::uint64_t id)
{
   if (mEffectProgress)
      return;
   if (mRender && mRender->id == id) {
      AdvanceRenderQueue();
      return;
   }
   const auto pending = std::find_if(mRenderQueue.begin(), mRenderQueue.end(),
      [id](const auto &render) { return render->id == id; });
   if (pending != mRenderQueue.end())
      mRenderQueue.erase(pending);
   UpdateDisplay();
}

std::unique_ptr<BasicUI::ProgressDialog> OperationsToolBar::StartEffectProgress(
   const TranslatableString &title, const TranslatableString &message, unsigned flags,
   bool allowEdits, bool allowScrolling, bool allowLog)
{
   if (mEffectProgress || !CanServiceRender(allowScrolling) || !mStatus ||
       (flags & BasicUI::ProgressConfirmStopOrCancel))
      return {};

   ToolManager::Get(mProject).Expose(ID(), true);
   auto progress = std::make_unique<EffectProgress>(*this, title, message, flags, allowEdits, allowScrolling, allowLog);
   mEffectProgress = progress.get();
   UpdateDisplay();
   return progress;
}

void OperationsToolBar::StartMixRender(bool replaceSources, bool nullTest, bool matchNullLevels)
{
   auto &tracks = TrackList::Get(mProject);
   auto selected = tracks.Selected<WaveTrack>();
   if (selected.empty())
      return;
   if (nullTest && (selected.size() != 2 ||
       (*selected.begin())->NChannels() != (*selected.rbegin())->NChannels())) {
      BasicUI::ShowMessageBox(XO("Select two audio tracks with the same channel count for a null test."));
      return;
   }

   auto render = std::make_unique<Render>();
   render->id = ++mNextRenderId;
   render->replaceSources = replaceSources && !nullTest;
   render->nullTest = nullTest;
   render->sourceCount = selected.size();
   render->waveColor = (*selected.begin())->GetWaveColorIndex();
   const auto *time = *tracks.Any<const TimeTrack>().begin();
   render->effectsEnabled = !nullTest && RealtimeEffectList::Get(mProject).AreProjectEffectsEnabled();
   render->rate = ProjectRate::Get(mProject).GetRate();
   const bool disabledByEnvironment = wxGetEnv(wxT("OLDASSITY_DISABLE_RENDER_CHECKPOINTS"), nullptr);
   const bool allowCheckpoints = !time && render->effectsEnabled && !disabledByEnvironment;
   if (!allowCheckpoints)
      wxLogMessage("Mix and Render: Preview reuse disabled (time track %d, effects enabled %d, environment override %d)",
         int(time != nullptr), int(render->effectsEnabled), int(disabledByEnvironment));
   auto &mixStart = render->mixStart;
   mixStart = std::numeric_limits<double>::infinity();
   for (const auto *track : selected) {
      render->mixEnd = std::max(render->mixEnd, track->GetEndTime());
      if (track->GetStartTime() != track->GetEndTime())
         mixStart = std::min(mixStart, track->GetStartTime());
   }

   double nullGain = 1.0;
   if (nullTest && matchNullLevels) {
      const auto *first = *selected.begin();
      const auto *second = *selected.rbegin();
      const auto start = std::max(first->GetStartTime(), second->GetStartTime());
      const auto end = std::min(first->GetEndTime(), second->GetEndTime());
      const auto energy = [&](const WaveTrack &track) {
         double sum = 0.0;
         for (const auto channel : track.Channels()) {
            const double rms = channel->GetRMS(start, end);
            sum += rms * rms;
         }
         return sum;
      };
      if (end > start) {
         const auto firstEnergy = energy(*first);
         const auto secondEnergy = energy(*second);
         if (firstEnergy > 0 && secondEnergy > 0)
            nullGain = std::sqrt(firstEnergy / secondEnergy);
         else
            nullGain = 0;
      }
      else
         nullGain = 0;
      if (!(nullGain >= 0.063 && nullGain <= 15.85)) {
         BasicUI::ShowMessageBox(XO("Level matching requires overlapping audio and a gain adjustment within 24 dB."));
         return;
      }
      wxLogMessage("Null test: matched second track by %+.2f dB", 20.0 * std::log10(nullGain));
   }

   wxString sourceNames;
   for (const auto *track : selected) {
      if (replaceSources)
         render->originals.emplace_back(track->GetId(), SourceState(*track));
      if (!sourceNames.empty())
         sourceNames += wxT(", ");
      sourceNames += track->GetName();
      size_t processedStages{};
      if (allowCheckpoints && track->GetRate() != render->rate)
         wxLogMessage("Mix and Render: Preview miss for %s (track rate %.0f, render rate %.0f)",
            track->GetName(), track->GetRate(), render->rate);
      const auto stages = allowCheckpoints && track->GetRate() == render->rate
         ? GetEffectStages(*track).size() : 0;
      auto checkpoint = stages && mixStart < render->mixEnd
         ? TrackWaveformPreview::FindMixCheckpoint(*track, mixStart, render->mixEnd, processedStages)
         : nullptr;
      const bool reusedMix = static_cast<bool>(checkpoint);
      if (!checkpoint && stages)
         checkpoint = TrackWaveformPreview::MakeRenderSource(*track, mixStart, processedStages);
      auto snapshot = track->Duplicate();
      const auto *copyTrack = *snapshot->Any<const WaveTrack>().begin();
      if (!replaceSources && stages > processedStages && mixStart < track->GetEndTime()) {
         Render::Capture capture{track->GetId(), TrackWaveformPreview::RenderCacheSignature(*track)};
         capture.stages = stages;
         render->captures.emplace(copyTrack, std::move(capture));
      }
      if (nullTest) {
         auto *copy = *snapshot->Any<WaveTrack>().begin();
         copy->SetPan(0.0f);
         copy->SetStereoPan(std::nullopt);
         copy->SetGain(track == *selected.begin() ? 1.0f : -static_cast<float>(nullGain));
         for (const auto channel : copy->Channels())
            for (const auto &clip : channel->GetTrack().GetClips()) {
               clip->SetClipGain(1.0);
               clip->GetEnvelope()->Flatten(1.0);
            }
      }
      if (checkpoint) {
         render->checkpoints.emplace(copyTrack,
            std::make_pair(std::move(checkpoint), processedStages));
         wxLogMessage(reusedMix
            ? wxT("Mix and Render: reused previous mix checkpoint for %s (%llu stages)")
            : wxT("Mix and Render: reused Preview checkpoint for %s (%llu stages)"),
            track->GetName(), static_cast<unsigned long long>(processedStages));
      }
      render->sources->Append(std::move(*snapshot));
   }
   wxLogMessage("Mix and Render: reused effect checkpoints for %llu of %llu tracks",
      static_cast<unsigned long long>(render->checkpoints.size()),
      static_cast<unsigned long long>(render->sourceCount));

   if (time && !nullTest) {
      if (replaceSources)
         render->warpState = SourceState(*time);
      render->timeTrack = time->Duplicate();
   }

   render->label = (nullTest ? XO("Null Test: %s")
      : replaceSources ? XO("Mix and Render: %s")
      : XO("Mix and Render to New Track: %s")).Format(sourceNames);
   render->format = nullTest ? floatSample : QualitySettings::SampleFormatChoice();
   mRenderQueue.push_back(std::move(render));
   ToolManager::Get(mProject).Expose(ID(), true);
   if (!mRender && !mTimer.IsRunning())
      mTimer.StartOnce(nextSliceMs);
   UpdateDisplay();
}

long OperationsToolBar::OfflineWorkerLimit()
{
   wxString workerPreference;
   long workerCount = 1;
   if (wxGetEnv(wxT("OLDASSITY_OFFLINE_WORKERS"), &workerPreference)) {
      long requested{};
      if (workerPreference.ToLong(&requested) && requested >= 1 && requested <= 32)
         workerCount = requested;
   }
   return workerCount;
}

void OperationsToolBar::StartNextRender()
{
   mRender = std::move(mRenderQueue.front());
   mRenderQueue.pop_front();
   auto &render = *mRender;
   const auto prepStart = Clock::now();
   const auto workerCount = OfflineWorkerLimit();
   const auto *warp = render.timeTrack
      ? static_cast<const TimeTrack &>(**render.timeTrack->begin()).GetEnvelope()
      : nullptr;
   auto &factory = WaveTrackFactory::Get(mProject);
   if (!warp && render.effectsEnabled &&
       !wxGetEnv(wxT("OLDASSITY_DISABLE_SPARSE_EXPORT"), nullptr)) {
      const auto inputs = render.sources->Any<const WaveTrack>();
      const auto start = render.mixStart;
      const auto end = render.mixEnd;
      if (start < end) {
         for (const auto *track : inputs) {
            if (track->GetRate() != render.rate || track->GetStartTime() == track->GetEndTime())
               continue;
            const auto cached = render.checkpoints.find(track);
            const auto *checkpoint = cached == render.checkpoints.end() ? nullptr
               : *cached->second.first->Any<const WaveTrack>().begin();
            const auto checkpointStages = checkpoint ? cached->second.second : 0;
            size_t processedStages{};
            bool cancelled = false;
            std::unique_ptr<BasicUI::ProgressDialog> progress;
            auto prepared = TrackWaveformPreview::RenderSparseExportSource(
               *track, factory, start, end, processedStages, [&](size_t done, size_t total) {
                  if (!progress)
                     progress = StartEffectProgress(XO("Mix and Render"),
                        XO("Processing %s").Format(track->GetName()),
                        BasicUI::ProgressShowCancel);
                  if (!progress)
                     return false;
                  cancelled = progress->Poll(done, total) != BasicUI::ProgressResult::Success;
                  return !cancelled;
               }, checkpoint, checkpointStages);
            progress.reset();
            if (cancelled) {
               AdvanceRenderQueue();
               return;
            }
            if (prepared) {
               const auto capture = render.captures.find(track);
               if (capture != render.captures.end() && processedStages == capture->second.stages)
                  capture->second.audio = prepared;
               render.checkpoints.insert_or_assign(track,
                  std::make_pair(std::move(prepared), processedStages));
            }
         }
      }
   }

   render.job = MixRenderJob::Begin(
      render.sources->Any<const WaveTrack>(), Mixer::WarpOptions{warp},
      TrackList::Get(mProject).MakeUniqueTrackName(XO("Mix").Translation()),
      factory, render.rate, render.format, 0.0, 0.0,
      render.effectsEnabled, [&render](const WaveTrack &track) -> MixRenderJob::Checkpoint {
         const auto found = render.checkpoints.find(&track);
         if (found == render.checkpoints.end())
            return {};
         const auto &[audio, processedStages] = found->second;
         return {*audio->Any<const WaveTrack>().begin(), processedStages};
      }, [&render, &factory](const WaveTrack &track) -> MixRenderJob::Observer {
         const auto found = render.captures.find(&track);
         if (found == render.captures.end() || found->second.audio)
            return {};
         auto &capture = found->second;
         const auto checkpoint = render.checkpoints.find(&track);
         const auto *input = checkpoint == render.checkpoints.end() ? &track
            : *checkpoint->second.first->Any<const WaveTrack>().begin();
         const auto origin = std::llround(render.mixStart * render.rate);
         const auto end = std::llround(std::min(render.mixEnd, input->GetEndTime()) * render.rate);
         if (end <= origin)
            return {};
         capture.expectedFrames = static_cast<size_t>(end - origin);
         capture.audio = factory.Create(track.NChannels(), floatSample, render.rate);
         auto *audio = *capture.audio->Any<WaveTrack>().begin();
         capture.clips.resize(track.NChannels());
         return [&capture, audio, origin, rate = render.rate](
            const AudioGraph::Buffers &buffers, size_t count) {
            const double time = (origin + static_cast<double>(capture.frames)) / rate;
            TrackWaveformPreview::AppendMixCheckpointBlock(
               *audio, capture.clips, time, buffers, count);
            capture.frames += count;
         };
      }, warp ? 1u : static_cast<unsigned>(workerCount),
      TrackWaveformPreview::AllowLspOfflineWorker);
   render.started = Clock::now();
   wxLogMessage("Mix and Render: %zu sources, rate %.0f Hz, float32 %d, checkpoints disabled %d, sparse disabled %d, master FX excluded",
      render.sourceCount, render.rate, int(render.format == floatSample),
      int(wxGetEnv(wxT("OLDASSITY_DISABLE_RENDER_CHECKPOINTS"), nullptr)),
      int(wxGetEnv(wxT("OLDASSITY_DISABLE_SPARSE_EXPORT"), nullptr)));
   wxLogMessage("Mix and Render: %ld requested offline workers, %zu active; prep %.2f s",
      workerCount, render.job->OfflineWorkerCount(),
      std::chrono::duration<double>(render.started - prepStart).count());
   UpdateDisplay();
}

void OperationsToolBar::AdvanceRenderQueue()
{
   mTimer.Stop();
   if (mRender)
      mRender.reset();
   else if (!mRenderQueue.empty())
      mRenderQueue.pop_front();
   if (!mRenderQueue.empty())
      mTimer.StartOnce(nextSliceMs);
   UpdateDisplay();
}

void OperationsToolBar::Cancel()
{
   if (mEffectProgress) {
      mEffectProgress->result = BasicUI::ProgressResult::Cancelled;
      return;
   }
   mRenderQueue.clear();
   AdvanceRenderQueue();
}

bool OperationsToolBar::CanServiceRender(bool allowImport) const
{
   const auto &window = ProjectWindow::Get(mProject);
   return !mEffectProgress && !window.IsBeingDeleted() && window.IsEnabled() &&
      (allowImport || !mProject.mbBusyImporting);
}

void OperationsToolBar::ValidateRenderSources(const Render &render)
{
   auto &tracks = TrackList::Get(mProject);
   const auto *time = *tracks.Any<const TimeTrack>().begin();
   const bool sourcesMatch = std::all_of(render.originals.begin(), render.originals.end(),
      [&](const auto &source) {
         const auto *track = tracks.FindById(source.first);
         return track && track->IsLeader() && SourceState(*track) == source.second;
      });
   if (!sourcesMatch || (time ? SourceState(*time) : wxString{}) != render.warpState)
      throw SimpleMessageBoxException{ExceptionType::BadUserAction,
         XO("A render source changed. The project audio was kept."), XO("Mix and Render")};
}

void OperationsToolBar::OnTimer(wxTimerEvent &)
{
   if (!mRender && mRenderQueue.empty())
      return;

   auto &window = ProjectWindow::Get(mProject);
   if (window.IsBeingDeleted()) {
      Cancel();
      return;
   }
   // An existing modal operation may yield timer events mid-command.
   if (!CanServiceRender()) {
      if (mRender)
         mRender->previousSliceEnd = {};
      mTimer.StartOnce(blockedPollMs);
      return;
   }

   GuardedCall<void>([&] {
      if (!mRender) {
         StartNextRender();
         if (!mRender)
            return;
      }
      auto &render = *mRender;
      if (render.replaceSources && render.validateSources) {
         ValidateRenderSources(render);
         render.validateSources = false;
      }
      if (!render.complete) {
         const auto start = Clock::now();
         const auto deadline = start + (ProjectAudioIO::Get(mProject).IsAudioActive()
            ? activeRenderBudget : idleRenderBudget);
         do {
            render.complete = !render.job->ProcessNext(samplesPerStep);
         } while (!render.complete && Clock::now() < deadline);

         const auto now = Clock::now();
         render.mixerSliceTime += now - start;
         const auto previousEnd = render.previousSliceEnd;
         render.processingTime += now - (previousEnd == Clock::time_point{} ? start : previousEnd);
         render.previousSliceEnd = now;
         if (render.complete) {
            render.finished = now;
            const auto elapsed = now - render.started;
            wxLogMessage("Mix and Render: audio processing finished in %.2f seconds (%.2f s in mixer slices, %.2f s between slices)",
               std::chrono::duration<double>(elapsed).count(),
               std::chrono::duration<double>(render.mixerSliceTime).count(),
               std::chrono::duration<double>(elapsed - render.mixerSliceTime).count());
         }
         const auto duration = render.job->Duration();
         const auto fraction = duration > 0.0
            ? std::clamp(render.job->Elapsed() / duration, 0.0, 1.0) : 0.0;
         if (render.complete || now - render.lastDisplay >= std::chrono::milliseconds{100}) {
            render.progress = render.complete ? progressRange :
               static_cast<int>(progressRange * fraction);
            render.lastDisplay = now;
            UpdateDisplay();
         }
      }

      if (!render.complete || AudioIOBusyPred(mProject)) {
         mTimer.StartOnce(render.complete ? blockedPollMs : nextSliceMs);
         return;
      }

      if (render.replaceSources && wxWindow::GetCapture()) {
         mTimer.StartOnce(blockedPollMs);
         return;
      }

      auto &tracks = TrackList::Get(mProject);
      std::vector<Track *> originals;
      Track *insertionPoint{};
      if (render.replaceSources) {
         ValidateRenderSources(render);
         for (const auto &source : render.originals)
            originals.push_back(tracks.FindById(source.first));

         // Place the result immediately after the last source in current
         // project order, then remove the original tracks.
         for (auto it = tracks.begin(); it != tracks.end(); ++it) {
            if (std::find(originals.begin(), originals.end(), *it) != originals.end())
               insertionPoint = *std::next(it);
         }
      }

      auto result = render.job->Finish();
      for (auto &entry : render.captures) {
         auto &capture = entry.second;
         if (!capture.audio || capture.frames != capture.expectedFrames) {
            const auto *track = tracks.FindById(capture.original);
            if (track)
               wxLogMessage("Preview cache: skipped %s checkpoint (audio %d, captured %zu of %zu frames)",
                  track->GetName(), int(bool(capture.audio)), capture.frames, capture.expectedFrames);
            continue;
         }
         auto *audio = *capture.audio->Any<WaveTrack>().begin();
         if (!audio->GetNumClips())
            continue;
         auto *track = dynamic_cast<WaveTrack *>(tracks.FindById(capture.original));
         if (!track)
            continue;
         ProjectFileIO::PreviewWrite writing;
         audio->Flush();
         TrackWaveformPreview::RememberMixCheckpoint(*track, capture.signature,
            render.mixStart, render.mixEnd, std::move(capture.audio), capture.stages);
      }
      auto &mix = static_cast<WaveTrack &>(**result->begin());
      mix.SetSelected(std::any_of(originals.begin(), originals.end(),
         [](const Track *track) { return track->GetSelected(); }));
      mix.SetWaveColorIndex(render.waveColor);
      if (render.sourceCount > 1)
         mix.SetName(tracks.MakeUniqueTrackName(
            (render.nullTest ? XO("Null Test") : XO("Mix")).Translation()));
      const auto description = render.sourceCount == 1
         ? XO("Rendered all audio in track '%s'").Format(mix.GetName())
         : (mix.NChannels() > 1
              ? XO("Mixed and rendered %d tracks into one new stereo track")
              : XO("Mixed and rendered %d tracks into one new mono track"))
              .Format(static_cast<int>(render.sourceCount));
      const auto command = render.replaceSources && render.sourceCount == 1
         ? XO("Render") : XO("Mix and Render");
      auto &history = ProjectHistory::Get(mProject);
      try {
         tracks.Insert(insertionPoint, std::move(*result));
         for (auto *original : originals)
            tracks.Remove(*original);
         if (render.nullTest)
            history.PushState(XO("Rendered null test"), XO("Null Test"));
         else
            history.PushState(description, command);
      }
      catch (...) {
         if (render.replaceSources)
            history.RollbackState();
         else if (mix.GetOwner().get() == &tracks)
            tracks.Remove(mix);
         throw;
      }
      AdvanceRenderQueue();
   }, [this](AudacityException *exception) {
      AdvanceRenderQueue();
      if (!exception)
         BasicUI::ShowErrorDialog({}, XO("Mix and Render"), XO("The render failed."), {});
   });
}

namespace {
const EffectBase::ProgressFactory::Scope effectProgressFactory{
   [](AudacityProject &project, const TranslatableString &title,
      const TranslatableString &message, unsigned flags) {
      auto *toolbar = OperationsToolBar::Get(project);
      return toolbar ? toolbar->StartEffectProgress(title, message, flags) : nullptr;
   }
};

RegisteredToolbarFactory factory{
   [](AudacityProject &project) {
      return ToolBar::Holder{ safenew OperationsToolBar{ project } };
   }
};

AttachedToolBarMenuItem menuItem{
   OperationsToolBar::ID(), wxT("ShowOperationsTB"), XXO("&Operations Toolbar"),
   { Registry::OrderingHint::After, "ShowTimeTB" }
};
}
