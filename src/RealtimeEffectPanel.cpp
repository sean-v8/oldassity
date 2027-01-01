/*!********************************************************************

   Audacity: A Digital Audio Editor

   @file RealtimeEffectPanel.cpp

   @author Vitaly Sverchinsky

**********************************************************************/

#include "RealtimeEffectPanel.h"

#include <wx/app.h>
#include <wx/log.h>
#include <map>
#include <chrono>
#include <wx/button.h>
#include "TrackWaveformPreview.h"
#include "ProjectFileIO.h"
#include "ViewInfo.h"
#include "effects/Invert.h"
#include "effects/PreviewPeakGain.h"
#include "effects/RealtimeNoiseReduction.h"
#include <cmath>
#include <wx/statline.h>
#include <wx/dialog.h>
#include <wx/listbox.h>
#include <wx/listctrl.h>
#include <wx/sizer.h>
#include <wx/splitter.h>
#include <wx/statbmp.h>
#include <wx/stattext.h>
#include <wx/menu.h>
#include <wx/tokenzr.h>
#include <wx/textdlg.h>
#include <wx/utils.h>

#include <algorithm>
#include <wx/wupdlock.h>

#include <wx/dcbuffer.h>

#include "HelpSystem.h"
#include "Theme.h"
#include "AllThemeResources.h"
#include "AudioIO.h"
#include "BasicUI.h"
#include "Observer.h"
#include "PluginManager.h"
#include "Project.h"
#include "ProjectHistory.h"
#include "ProjectWindow.h"
#include "ProjectWindows.h"
#include "TrackPanelAx.h"
#include "TrackPanel.h"
#include "AColor.h"
#include "WaveTrack.h"
#include "effects/EffectUI.h"
#include "effects/EffectManager.h"
#include "RealtimeEffectList.h"
#include "MixAndRender.h"
#include "RealtimeEffectState.h"
#include "XMLFileReader.h"
#include "XMLWriter.h"
#include "ProjectAudioIO.h"
#include "effects/RealtimeEffectStateUI.h"
#include "UndoManager.h"
#include "Prefs.h"
#include "BasicUI.h"
#include "ListNavigationEnabled.h"
#include "ListNavigationPanel.h"
#include "MovableControl.h"
#include "WaveClip.h"
#include "Sequence.h"
#include "tracks/playabletrack/wavetrack/ui/WaveTrackAffordanceControls.h"
#include "Internat.h"
#include <limits>
#include <wx/textdlg.h>
#include "menus/MenuHelper.h"
#include "Menus.h"
#include "prefs/EffectsPrefs.h"

#if wxUSE_ACCESSIBILITY
#include "WindowAccessible.h"
#endif

namespace
{
   
   constexpr auto favoritesKey = wxT("/GUI/RealtimeEffectFavorites");

   wxArrayString ReadFavorites()
   {
      wxArrayString result;
      for (const auto &stored : wxStringTokenize(gPrefs->Read(favoritesKey, wxString{}), "\n")) {
         const auto id = PluginManager::CanonicalEffectID(stored);
         if (result.Index(id) == wxNOT_FOUND)
            result.Add(id);
      }
      return result;
   }

   void SaveFavorites(const wxArrayString &favorites)
   {
      gPrefs->Write(favoritesKey, wxJoin(favorites, '\n', '\0'));
      gPrefs->Flush();
   }

   struct ChainPreset
   {
      wxString id;
      wxString name;
      wxString xml;
   };

   wxString PresetGroup(bool master)
   {
      return master ? wxT("/GUI/RealtimeMasterPresets/") :
         wxT("/GUI/RealtimeTrackPresets/");
   }

   std::vector<ChainPreset> ReadChainPresets(bool master)
   {
      const auto group = PresetGroup(master);
      std::vector<ChainPreset> presets;
      const auto count = gPrefs->Read(group + "Count", 0L);
      for (long index = 0; index < count; ++index) {
         const auto key = group + wxString::Format(wxT("%ld/"), index);
         auto name = gPrefs->Read(key + "Name", wxString{});
         auto xml = gPrefs->Read(key + "Chain", wxString{});
         if (!name.empty() && !xml.empty())
            presets.push_back({gPrefs->Read(key + "Id", "legacy-" + name),
               std::move(name), std::move(xml)});
      }
      return presets;
   }

   void WriteChainPresets(bool master, const std::vector<ChainPreset> &presets)
   {
      const auto group = PresetGroup(master);
      const auto oldCount = gPrefs->Read(group + "Count", 0L);
      const auto count = static_cast<long>(presets.size());
      for (long index = 0; index < count; ++index) {
         const auto key = group + wxString::Format(wxT("%ld/"), index);
         gPrefs->Write(key + "Id", presets[index].id);
         gPrefs->Write(key + "Name", presets[index].name);
         gPrefs->Write(key + "Chain", presets[index].xml);
      }
      for (long index = count; index < oldCount; ++index)
         gPrefs->DeleteGroup(group + wxString::Format(wxT("%ld"), index));
      gPrefs->Write(group + "Count", count);
      gPrefs->Flush();
   }

   bool CanReplaceChain(AudacityProject &project)
   {
      return !ProjectAudioIO::Get(project).IsAudioActive() &&
         !RealtimeEffectManager::Get(project).IsActive();
   }

   std::optional<wxString> CaptureChain(RealtimeEffectList &chain)
   {
      for (size_t index = 0; index < chain.GetStatesCount(); ++index) {
         auto state = chain.GetStateAt(index);
         if (!state->GetEffect())
            return {};
         state->CommitPendingSettings();
      }
      XMLStringWriter xml;
      chain.WriteXML(xml);
      return static_cast<const wxString &>(xml);
   }

   wxString ChainContents(const wxString &xml)
   {
      // Ignore the project/stack switches and the preset ID on the outer tag.
      wxString settings;
      for (const auto *key : {wxT("previewThrough="), wxT("previewRetention=")}) {
         const auto header = xml.BeforeFirst('>');
         const auto pos = header.Find(key);
         if (pos != wxNOT_FOUND)
            settings += header.Mid(pos).BeforeFirst(' ');
      }
      return settings + xml.Mid(xml.Find('>') + 1);
   }

   void SaveChainPreset(wxWindow &parent, AudacityProject &project, bool master,
      RealtimeEffectList &chain, std::vector<ChainPreset> presets)
   {
      const auto applied = std::find_if(presets.begin(), presets.end(),
         [&](const auto &preset) { return preset.id == chain.GetPresetId(); });
      wxTextEntryDialog dialog(&parent, _("Preset name"), _("Save Preset"),
         applied == presets.end() ? wxString{} : applied->name);
      if (dialog.ShowModal() != wxID_OK)
         return;
      auto name = dialog.GetValue();
      name.Trim().Trim(false);
      if (name.empty() || chain.GetStatesCount() == 0)
         return;

      auto xml = CaptureChain(chain);
      if (!xml) {
         wxMessageBox(_("This chain contains a missing effect."), dialog.GetTitle(),
            wxOK | wxICON_WARNING, &parent);
         return;
      }

      auto existing = std::find_if(presets.begin(), presets.end(),
         [&](const auto &preset) { return name.CmpNoCase(preset.name) == 0; });
      if (existing != presets.end()) {
         if (wxMessageBox(XO("Replace the preset “%s”?").Format(existing->name).Translation(),
                dialog.GetTitle(), wxYES_NO | wxNO_DEFAULT | wxICON_QUESTION, &parent) != wxYES)
            return;
         existing->xml = std::move(*xml);
      }
      else {
         const auto key = PresetGroup(master) + "NextId";
         const auto nextId = gPrefs->Read(key, 1L);
         gPrefs->Write(key, nextId + 1);
         presets.push_back({wxString::Format(wxT("%ld"), nextId),
            std::move(name), std::move(*xml)});
         existing = std::prev(presets.end());
      }

      const bool changed = chain.GetPresetId() != existing->id;
      chain.SetPresetId(existing->id);
      WriteChainPresets(master, presets);
      if (changed) {
         ProjectHistory::Get(project).ModifyState(false);
         UndoManager::Get(project).MarkUnsaved();
      }
   }

   void ManageChainPresets(wxWindow &parent, bool master)
   {
      auto presets = ReadChainPresets(master);
      wxDialog dialog(&parent, wxID_ANY,
         master ? _("Manage Master Presets") : _("Manage Track Presets"));
      auto *layout = safenew wxBoxSizer(wxVERTICAL);
      auto *list = safenew wxListCtrl(&dialog, wxID_ANY, wxDefaultPosition,
         wxSize(400, 210), wxLC_REPORT | wxLC_NO_HEADER | wxLC_EDIT_LABELS);
      list->InsertColumn(0, _("Preset"), wxLIST_FORMAT_LEFT, 365);
      list->SetName(_("Realtime effect presets"));
      layout->Add(list, 1, wxEXPAND | wxALL, 8);
      auto *remove = safenew wxButton(&dialog, wxID_ANY, _("Remove"));
      layout->Add(remove, 0, wxLEFT | wxRIGHT | wxBOTTOM, 8);
      layout->Add(dialog.CreateStdDialogButtonSizer(wxOK | wxCANCEL), 0, wxEXPAND | wxALL, 8);

      const auto updateRemove = [&] { remove->Enable(list->GetSelectedItemCount() != 0); };
      for (const auto &preset : presets)
         list->InsertItem(list->GetItemCount(), preset.name);
      updateRemove();
      list->Bind(wxEVT_LIST_ITEM_SELECTED, [&](wxListEvent &) { updateRemove(); });
      list->Bind(wxEVT_LIST_ITEM_DESELECTED, [&](wxListEvent &) { updateRemove(); });

      bool editAccepted = true;
      list->Bind(wxEVT_LIST_END_LABEL_EDIT, [&](wxListEvent &event) {
         editAccepted = false;
         if (event.IsEditCancelled())
            return;
         const auto row = event.GetIndex();
         if (row < 0 || static_cast<size_t>(row) >= presets.size()) {
            event.Veto();
            return;
         }
         auto name = event.GetLabel();
         name.Trim().Trim(false);
         for (size_t index = 0; index < presets.size(); ++index) {
            if (static_cast<long>(index) != row && name.CmpNoCase(presets[index].name) == 0) {
               wxMessageBox(_("A preset with that name already exists."), dialog.GetTitle(),
                  wxOK | wxICON_WARNING, &dialog);
               event.Veto();
               return;
            }
         }
         if (name.empty()) {
            event.Veto();
            return;
         }
         presets[row].name = name;
         editAccepted = true;
         list->CallAfter([list, row, name] {
            if (row < list->GetItemCount())
               list->SetItemText(row, name);
         });
      });
      dialog.Bind(wxEVT_CHAR_HOOK, [&](wxKeyEvent &event) {
         const auto code = event.GetKeyCode();
         if ((code != WXK_TAB && code != WXK_NUMPAD_TAB) || !list->GetEditControl()) {
            event.Skip();
            return;
         }
         const auto row = list->GetNextItem(-1, wxLIST_NEXT_ALL, wxLIST_STATE_FOCUSED);
         const auto count = list->GetItemCount();
         if (row < 0 || count == 0)
            return;
         const auto next = (row + (event.ShiftDown() ? count - 1 : 1)) % count;
         editAccepted = true;
         list->EndEditLabel(false);
         if (editAccepted && next != row) {
            list->CallAfter([list, row, next] {
               if (next >= list->GetItemCount() || row >= list->GetItemCount())
                  return;
               list->SetItemState(row, 0, wxLIST_STATE_SELECTED);
               const auto selected = wxLIST_STATE_SELECTED | wxLIST_STATE_FOCUSED;
               list->SetItemState(next, selected, selected);
               list->EnsureVisible(next);
               list->EditLabel(next);
            });
         }
      });

      remove->Bind(wxEVT_BUTTON, [&](wxCommandEvent &) {
         for (long row = list->GetItemCount(); row-- > 0;) {
            if (list->GetItemState(row, wxLIST_STATE_SELECTED)) {
               presets.erase(presets.begin() + row);
               list->DeleteItem(row);
            }
         }
         updateRemove();
      });
      dialog.SetSizerAndFit(layout);
      dialog.CentreOnParent();
      if (dialog.ShowModal() == wxID_OK)
         WriteChainPresets(master, presets);
   }

   using FavoriteMenuItems = std::vector<std::pair<int, wxString>>;

   FavoriteMenuItems AppendFavoriteItems(wxMenu &menu, const wxArrayString &favorites)
   {
      FavoriteMenuItems items;
      for (const auto &id : favorites) {
         const auto *plugin = PluginManager::Get().GetPlugin(id);
         if (plugin && plugin->IsEnabled() && plugin->IsEffectRealtime()) {
            auto *item = menu.Append(wxID_ANY,
               plugin->GetSymbol().Msgid().Translation());
            items.emplace_back(item->GetId(), id);
         }
      }
      if (items.empty())
         menu.Append(wxID_ANY, _("No favorites yet"))->Enable(false);
      return items;
   }

   class RealtimeEffectsMenuVisitor final : public MenuVisitor
   {
      wxMenu& mMenu;
      wxMenu* mMenuPtr { nullptr };
      int mMenuItemIdCounter { wxID_HIGHEST };
      std::vector<Identifier> mIndexedPluginList;
      int mMenuLevelCounter { 0 };
   public:
      
      RealtimeEffectsMenuVisitor(wxMenu& menu)
         : mMenu(menu), mMenuPtr(&mMenu) { }
      
      void DoBeginGroup( MenuTable::GroupItemBase &item, const Path& ) override
      {
         if(auto menuItem = dynamic_cast<MenuTable::MenuItem*>(&item))
         {
            //Don't create a group item for root
            if (mMenuLevelCounter != 0)
            {
               auto submenu = std::make_unique<wxMenu>();
               mMenuPtr->AppendSubMenu(submenu.get(), menuItem->GetTitle().Translation());
               mMenuPtr = submenu.release();
            }
            ++mMenuLevelCounter;
         }
      }

      void DoEndGroup( MenuTable::GroupItemBase &item, const Path& ) override
      {
         if(auto menuItem = dynamic_cast<MenuTable::MenuItem*>(&item))
         {
            --mMenuLevelCounter;
            if (mMenuLevelCounter != 0)
            {
               assert(mMenuPtr->GetParent() != nullptr);
               mMenuPtr = mMenuPtr->GetParent();
            }
         }
      }

      void DoVisit( MenuTable::SingleItem &item, const Path& ) override
      {
         if(auto commandItem = dynamic_cast<MenuTable::CommandItem*>(&item))
         {
            mMenuPtr->Append(mMenuItemIdCounter, commandItem->label_in.Translation());
            mIndexedPluginList.push_back(commandItem->name);
            ++mMenuItemIdCounter;
         }
      }

      void DoSeparator() override
      {
         mMenuPtr->AppendSeparator();
      }
      
      Identifier GetPluginID(int menuIndex) const
      {
         assert(menuIndex >= wxID_HIGHEST && menuIndex < (wxID_HIGHEST + mIndexedPluginList.size()));
         return mIndexedPluginList[menuIndex - wxID_HIGHEST];
      }
      
   };

   template <typename Visitor>
   void VisitRealtimeEffectStateUIs(SampleTrack& track, Visitor&& visitor)
   {
      if (!track.IsLeader())
         return;
      auto& effects = RealtimeEffectList::Get(track);
      effects.Visit(
         [visitor](auto& effectState, bool)
         {
            auto& ui = RealtimeEffectStateUI::Get(effectState);
            visitor(ui);
         });
   }

   void UpdateRealtimeEffectUIData(SampleTrack& track)
   {
      VisitRealtimeEffectStateUIs(
         track, [&](auto& ui) { ui.UpdateTrackData(track); });
   }

   void ReopenRealtimeEffectUIData(AudacityProject& project, SampleTrack& track)
   {
      VisitRealtimeEffectStateUIs(
         track,
         [&](auto& ui)
         {
            if (ui.IsShown())
            {
               ui.Hide(&project);
               ui.Show(project);
            }
         });
   }
   //fwd
   class RealtimeEffectControl;

   class DropHintLine : public wxWindow
   {
   public:
      DropHintLine(wxWindow *parent,
                wxWindowID id,
                const wxPoint& pos = wxDefaultPosition,
                const wxSize& size = wxDefaultSize)
                   : wxWindow(parent, id, pos, size, wxNO_BORDER, wxEmptyString)
      {
         wxWindow::SetBackgroundStyle(wxBG_STYLE_PAINT);
         Bind(wxEVT_PAINT, &DropHintLine::OnPaint, this);
      }
      
      bool AcceptsFocus() const override { return false; }

   private:
      void OnPaint(wxPaintEvent&)
      {
         wxBufferedPaintDC dc(this);
         const auto rect = wxRect(GetSize());

         dc.SetPen(*wxTRANSPARENT_PEN);
         dc.SetBrush(GetBackgroundColour());
         dc.DrawRectangle(rect);
      }
   };

#if wxUSE_ACCESSIBILITY
   class RealtimeEffectControlAx : public wxAccessible
   {
   public:
      RealtimeEffectControlAx(wxWindow* win = nullptr) : wxAccessible(win) { }

      wxAccStatus GetName(int childId, wxString* name) override
      {
         if(childId != wxACC_SELF)
            return wxACC_NOT_IMPLEMENTED;
         
         if(auto movable = wxDynamicCast(GetWindow(), MovableControl))
            //i18n-hint: argument - position of the effect in the effect stack
            *name = wxString::Format(_("Effect %d"), movable->FindIndexInParent() + 1);
         return wxACC_OK;
      }

      wxAccStatus GetChildCount(int* childCount) override
      {
         const auto window = GetWindow();
         *childCount = window->GetChildren().size();
         return wxACC_OK;
      }

      wxAccStatus GetChild(int childId, wxAccessible** child) override
      {
         if(childId == wxACC_SELF)
            *child = this;
         else
         {
            const auto window = GetWindow();
            const auto& children = window->GetChildren();
            const auto childIndex = childId - 1;
            if(childIndex < children.size())
               *child = children[childIndex]->GetAccessible();
            else
               *child = nullptr;
         }
         return wxACC_OK;
      }

      wxAccStatus GetRole(int childId, wxAccRole* role) override
      {
         if(childId != wxACC_SELF)
            return wxACC_NOT_IMPLEMENTED;

         *role = wxROLE_SYSTEM_PANE;
         return wxACC_OK;
      }

      wxAccStatus GetState(int childId, long* state) override
      {
         if(childId != wxACC_SELF)
            return wxACC_NOT_IMPLEMENTED;

         const auto window = GetWindow();
         if(!window->IsEnabled())
            *state = wxACC_STATE_SYSTEM_UNAVAILABLE;
         else
         {
            *state = wxACC_STATE_SYSTEM_FOCUSABLE;
            if(window->HasFocus())
               *state |= wxACC_STATE_SYSTEM_FOCUSED;
         }
         return wxACC_OK;
      }
   };
#endif

   class RealtimeEffectPicker
   {
   public:
      virtual std::optional<wxString> PickEffect(wxWindow* parent, const wxString& selectedEffectID) = 0;
   };

   wxString NormalizationPreference(const PluginID &id)
   {
      wxString key{"/Effects/PreviewNormalization/Plugins/"};
      const auto bytes = id.utf8_str();
      for (size_t i = 0; i < bytes.length(); ++i)
         key += wxString::Format("%02x", static_cast<unsigned>(static_cast<unsigned char>(bytes[i])));
      return key;
   }

   bool IsPreviewNormalization(const std::shared_ptr<const RealtimeEffectState> &state)
   {
      return state && PreviewPeakGain::ReadNormalization(state->GetSettings()).has_value();
   }

   // Explicit rail clicks can always audition beyond this automatic stop.
   // A temporarily disabled stop falls back to the previous enabled row.
   bool PreviewEnd(const WaveTrack &track, std::optional<size_t> &row)
   {
      const auto limit = RealtimeEffectList::Get(track).PreviewTarget();
      if (limit < 0)
         return true;
      for (auto index : TrackWaveformPreview::AvailableRows(track)) {
         if (index >= static_cast<size_t>(limit))
            break;
         row = index;
      }
      return row.has_value();
   }

   constexpr auto sourceGainStop = std::numeric_limits<size_t>::max();

   // A bypass is reversible even for clips normalized before opening the
   // project. Store only gain metadata, never clips or preview audio.
   struct SavedSourceGain {
      struct Entry {
         long long identity;
         double left, right, stretch;
         int rate;
         double base, gain;
         bool shared;
      };
      std::vector<Entry> entries;
      double target{};
      bool loudness{}, dualMono{};
      size_t channels{};

      void Capture(WaveTrack &track, bool lufs, double db)
      {
         target = db;
         loudness = lufs;
         dualMono = gPrefs->ReadBool(wxT("/ClipGain/DualMono"), true);
         channels = track.NChannels();
         entries.clear();
         for (const auto &interval : track.Intervals())
            for (size_t c = 0; c < channels; ++c)
               if (const auto clip = interval->GetClip(c)) {
                  const auto base = clip->GainBeforeClipNormalization();
                  const auto gain = clip->GetClipGain();
                  const auto shared = clip->IsSharedClipNormalization();
                  entries.push_back({clip->GetSourceIdentity(), clip->GetTrimLeft(),
                     clip->GetTrimRight(), clip->GetStretchRatio(), clip->GetRate(),
                     base, gain, shared});
               }
      }

      bool Restore(WaveTrack &track, bool lufs, double db) const
      {
         if (entries.empty() || channels != track.NChannels() ||
             loudness != lufs || target != db ||
             (lufs && channels == 1 &&
              dualMono != gPrefs->ReadBool(wxT("/ClipGain/DualMono"), true)))
            return false;

         // Validate the entire group before changing any channel.
         std::vector<std::shared_ptr<WaveClip>> clips;
         clips.reserve(entries.size());
         for (const auto &interval : track.Intervals())
            for (size_t c = 0; c < channels; ++c) {
               const auto clip = interval->GetClip(c);
               if (!clip || clips.size() >= entries.size())
                  return false;
               const auto &e = entries[clips.size()];
               if (clip->GetSourceIdentity() != e.identity ||
                   clip->GetTrimLeft() != e.left || clip->GetTrimRight() != e.right ||
                   clip->GetStretchRatio() != e.stretch || clip->GetRate() != e.rate ||
                   clip->GainBeforeClipNormalization() != e.base)
                  return false;
               clips.push_back(clip);
            }
         if (clips.size() != entries.size())
            return false;
         for (size_t i = 0; i < clips.size(); ++i) {
            const auto &e = entries[i];
            clips[i]->SetClipGain(e.gain, target, loudness, e.base, e.shared);
         }
         return true;
      }
   };

   // Whole-file mono peaks can be combined exactly. Independently gated
   // mono loudness measurements cannot predict a stereo measurement.
   bool ApplyImportMeasurement(WaveTrack &track, bool loudness, double db)
   {
      const auto channels = track.NChannels();
      if (!channels || channels > 2)
         return false;
      std::vector<std::shared_ptr<WaveClip>> clips;
      for (const auto &interval : track.Intervals()) {
         if (!clips.empty())
            return false;
         for (size_t c = 0; c < channels; ++c) {
            auto clip = interval->GetClip(c);
            if (!clip || !clip->GetImportMeasurement() ||
                clip->GainBeforeClipNormalization() != 1.0)
               return false;
            clips.push_back(clip);
         }
      }
      if (clips.empty())
         return false;
      const auto &m = *clips.front()->GetImportMeasurement();
      const bool split = channels == 2 && !m.right;
      if ((channels == 1 && m.right) || (split && loudness))
         return false;
      double peak = m.peak;
      for (size_t c = 0; c < channels; ++c) {
         const auto &other = *clips[c]->GetImportMeasurement();
         if (other.frames != m.frames || other.rate != m.rate ||
             clips[c]->GetClipGain() != clips.front()->GetClipGain())
            return false;
         if (split) {
            if (other.right)
               return false;
            peak = std::max(peak, other.peak);
         }
         else if (other.left != m.left || other.right != m.right ||
                  other.peak != m.peak || other.power != m.power ||
                  clips[c]->GetSequence(0)->GetBlockArray().front().sb->GetBlockID() !=
                     (c ? m.right : m.left))
            return false;
      }
      // Measure both source modes relative to the original file. Applying
      // dual-mono weighting after integration matches NormalizeClipGain.
      const auto weight = channels == 1 && gPrefs->ReadBool(wxT("/ClipGain/DualMono"), true)
         ? 2.0 : 1.0;
      if (loudness && m.power <= 0.0)
         return false;
      const auto gain = loudness ? std::sqrt(std::pow(10.0, db / 10.0) / (m.power * weight))
                                 : std::pow(10.0, db / 20.0) / peak;
      if (!(gain > 0) || !std::isfinite(gain))
         return false;
      for (auto &clip : clips)
         clip->SetClipGain(gain, db, loudness, 1.0, false);
      return true;
   }

   struct SourceGains final : ClientData::Base {
      std::map<std::pair<TrackId, bool>, SavedSourceGain> modes;
   };
   const AudacityProject::AttachedObjects::RegisteredFactory sourceGainsKey{
      [](AudacityProject &) { return std::make_unique<SourceGains>(); }
   };

   struct SourceNormalization {
      std::optional<std::pair<bool, double>> target;
      double gainDb{};
      bool mixed{};
      bool mixedGain{};
   };

   SourceNormalization ReadSourceNormalization(WaveTrack &track)
   {
      SourceNormalization result;
      bool first = true;
      bool hasNormalizationAdjustment = false;
      double gain{};
      for (const auto &interval : track.Intervals())
         for (size_t channel = 0; channel < track.NChannels(); ++channel) {
            const auto clip = interval->GetClip(channel);
            if (!clip)
               continue;
            const auto target = clip->GetClipGainTarget();
            const auto value = target
               ? std::optional{std::make_pair(clip->IsClipGainLoudness(), *target)} : std::nullopt;
            const auto base = clip->GainBeforeClipNormalization();
            const auto gainDb = PreviewPeakGain::NormalizationGain(
               20.0 * std::log10(clip->GetClipGain() / base));
            hasNormalizationAdjustment |= target.has_value() && gainDb != 0.0;
            if (first) {
               result.gainDb = gainDb;
               result.target = value;
               gain = clip->GetClipGain();
               first = false;
            }
            else {
               result.mixed |= value != result.target || (!value && clip->GetClipGain() != gain);
               result.mixedGain |= std::abs(gainDb - result.gainDb) >= 0.005;
            }
         }
      // A stored target alone does not mean normalization changes the audio.
      // Keep the group active if any clip/channel has a real adjustment.
      if (result.mixed || !hasNormalizationAdjustment)
         result.target.reset();
      return result;
   }

   const wxChar *SourceNormalizationKey(bool loudness)
   {
      return loudness ? wxT("/ClipGain/Loudness") : wxT("/ClipGain/Peak");
   }

   void EnsurePreviewNormalization(AudacityProject &project, WaveTrack &track)
   {
      auto *audio = AudioIO::Get();
      if (!audio)
         return;
      const auto id = EffectManager::Get().GetEffectByIdentifier(CommandID{wxT("PreviewPeakGain")});
      if (id.empty())
         return;
      auto &chain = RealtimeEffectList::Get(track);
      bool inserted{};
      for (size_t index = chain.GetStatesCount(); index-- > 0; ) {
         const auto parent = chain.GetStateAt(index);
         if (PreviewPeakGain::Read(parent->GetSettings()))
            continue;
         const auto *preview = TrackWaveformPreview::FindRow(track, index);
         if (!preview || preview->sourceInverted || preview->IsStale(track))
            continue;
         const auto next = chain.GetStateAt(index + 1);
         if (IsPreviewNormalization(next))
            continue;
         const auto key = NormalizationPreference(parent->GetID());
         const auto mode = gPrefs->Read(key + "/Mode", 0L);
         PreviewPeakGain::Normalization settings;
         settings.mode = mode == 2 ? 2 : 1;
         gPrefs->Read("/Effects/PreviewNormalization/Peak", &settings.peakTarget, -0.02);
         gPrefs->Read("/Effects/PreviewNormalization/LUFS", &settings.loudnessTarget, -22.0);
         gPrefs->Read(key + "/Peak", &settings.peakTarget, settings.peakTarget);
         gPrefs->Read(key + "/LUFS", &settings.loudnessTarget, settings.loudnessTarget);
         const auto appended = chain.GetStatesCount();
         if (const auto state = audio->AddState(project, &track, id)) {
            auto current = state->GetSettings();
            PreviewPeakGain::SetNormalization(current, settings);
            current.extra.SetActive(false);
            state->RestoreSettings(std::move(current));
            if (index + 1 < appended)
               chain.MoveEffect(appended, index + 1);
            TrackWaveformPreview::InsertedBypassedStage(track, index + 1);
            inserted = true;
         }
      }
      if (inserted)
         ProjectHistory::Get(project).PushState(
            XO("Added preview normalization controls"), XO("Preview Normalization"));
   }

   //UI control that represents individual effect from the effect list
   class RealtimeEffectControl : public ListNavigationEnabled<MovableControl>
   {
      wxWeakRef<AudacityProject> mProject;
      std::shared_ptr<SampleTrack> mTrack;
      std::shared_ptr<RealtimeEffectState> mEffectState;
      std::shared_ptr<EffectSettingsAccess> mSettingsAccess;
      
      RealtimeEffectPicker* mEffectPicker { nullptr };

      ThemedAButtonWrapper<AButton>* mChangeButton{nullptr};
      AButton* mEnableButton{nullptr};
      ThemedAButtonWrapper<AButton>* mOptionsButton{};

      Observer::Subscription mSubscription;
      std::optional<RealtimeNoiseReduction::ProfileStatus> mProfileStatus;
      bool mPreviewProcessing{};
      bool mShowingNormalization{};
      wxSizer *mNormalControls{}, *mNormalizationControls{};
      AButton *mPeakToggle{}, *mLoudnessToggle{};
      wxStaticText *mPeakTarget{}, *mLoudnessTarget{}, *mPeakResult{}, *mLoudnessResult{};

   public:
      RealtimeEffectControl() = default;

      RealtimeEffectControl(wxWindow* parent,
                   RealtimeEffectPicker* effectPicker,
                   wxWindowID winid,
                   const wxPoint& pos = wxDefaultPosition,
                   const wxSize& size = wxDefaultSize)
      {
         Create(parent, effectPicker, winid, pos, size);
      }

      void Create(wxWindow* parent,
                   RealtimeEffectPicker* effectPicker,
                   wxWindowID winid,
                   const wxPoint& pos = wxDefaultPosition,
                   const wxSize& size = wxDefaultSize)
      {
         mEffectPicker = effectPicker;
         
         //Prevents flickering and paint order issues
         MovableControl::SetBackgroundStyle(wxBG_STYLE_PAINT);
         MovableControl::Create(parent, winid, pos, size, wxNO_BORDER | wxWANTS_CHARS);

         Bind(wxEVT_PAINT, &RealtimeEffectControl::OnPaint, this);
         Bind(wxEVT_SET_FOCUS, &RealtimeEffectControl::OnFocusChange, this);
         Bind(wxEVT_KILL_FOCUS, &RealtimeEffectControl::OnFocusChange, this);

         auto sizer = std::make_unique<wxBoxSizer>(wxHORIZONTAL);

         //On/off button
         auto enableButton = safenew ThemedAButtonWrapper<AButton>(this);
         enableButton->SetTranslatableLabel(XO("Power"));
         enableButton->SetImageIndices(0, bmpEffectOff, bmpEffectOff, bmpEffectOn, bmpEffectOn, bmpEffectOff);
         enableButton->SetButtonToggles(true);
         enableButton->SetBackgroundColorIndex(clrEffectListItemBackground);
         mEnableButton = enableButton;

         enableButton->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {

            mEffectState->SetActive(mEnableButton->IsDown());
            if (mProject)
               UndoManager::Get(*mProject).MarkUnsaved();
         });

         //Central button with effect name, show settings
         const auto optionsButton = safenew ThemedAButtonWrapper<AButton>(this, wxID_ANY);
         optionsButton->SetImageIndices(0,
            bmpHButtonNormal,
            bmpHButtonHover,
            bmpHButtonDown,
            bmpHButtonHover,
            bmpHButtonDisabled);
         optionsButton->SetBackgroundColorIndex(clrEffectListItemBackground);
         optionsButton->SetForegroundColorIndex(clrTrackPanelText);
         optionsButton->SetButtonType(AButton::TextButton);
         optionsButton->Bind(wxEVT_BUTTON, &RealtimeEffectControl::OnOptionsClicked, this);
         optionsButton->Bind(wxEVT_CONTEXT_MENU, [this](wxContextMenuEvent &event) {
            if (!mEffectState ||
                !RealtimeNoiseReduction::IsNoiseReduction(mEffectState->GetSettings())) {
               event.Skip();
               return;
            }
            wxMenu menu;
            auto *learn = menu.Append(wxID_ANY, XO("Learn Noise Profile from Selection").Translation());
            menu.Bind(wxEVT_MENU, [this](wxCommandEvent &) { LearnNoiseProfile(); }, learn->GetId());
            PopupMenu(&menu);
         });

         // Replace or remove the effect.
         auto changeButton = safenew ThemedAButtonWrapper<AButton>(this);
         changeButton->SetImageIndices(0, bmpMoreNormal, bmpMoreHover, bmpMoreDown, bmpMoreHover, bmpMoreDisabled);
         changeButton->SetBackgroundColorIndex(clrEffectListItemBackground);
         changeButton->SetTranslatableLabel(XO("Replace effect"));
         changeButton->Bind(wxEVT_BUTTON, &RealtimeEffectControl::OnChangeButtonClicked, this);
         
         auto removeButton = safenew ThemedAButtonWrapper<AButton>(this);
         removeButton->SetImageIndices(0, bmpHButtonNormal, bmpHButtonHover,
            bmpHButtonDown, bmpHButtonHover, bmpHButtonDisabled);
         removeButton->SetButtonType(AButton::FrameButton);
         removeButton->SetBackgroundColorIndex(clrEffectListItemBackground);
         removeButton->SetForegroundColorIndex(clrTrackPanelText);
         removeButton->SetTranslatableLabel(Verbatim(wxT("−")));
         removeButton->SetName(_("Remove effect"));
         removeButton->SetToolTip(XO("Remove effect"));
         const auto buttonSize = theTheme.ImageSize(bmpMoreNormal);
         removeButton->SetMinSize(buttonSize);
         removeButton->SetMaxSize(buttonSize);
         removeButton->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) {
            RemoveFromList();
         });

         auto *dragArea = safenew wxWindow(this, wxID_ANY);
         const auto gripSize = theTheme.ImageSize(bmpDragArea);
         dragArea->SetMinSize(wxSize(gripSize.x + FromDIP(4), FromDIP(24)));
         dragArea->SetCursor(wxCursor(wxCURSOR_SIZENS));
         dragArea->SetToolTip(XO("Drag to reorder effect").Translation());
         dragArea->SetBackgroundStyle(wxBG_STYLE_PAINT);
         dragArea->Bind(wxEVT_PAINT, [this, dragArea](wxPaintEvent &) {
            wxAutoBufferedPaintDC dc(dragArea);
            dc.SetBackground(wxBrush(GetBackgroundColour()));
            dc.Clear();
            const auto bitmap = theTheme.Bitmap(bmpDragArea);
            const auto size = dragArea->GetClientSize();
            dc.DrawBitmap(bitmap, (size.x - bitmap.GetWidth()) / 2,
               (size.y - bitmap.GetHeight()) / 2, true);
         });
         SetDragHandle(*dragArea);
         sizer->Add(dragArea, 0, wxLEFT | wxCENTER, 5);
         sizer->Add(enableButton, 0, wxLEFT | wxCENTER, 5);
         sizer->Add(optionsButton, 1, wxLEFT | wxCENTER, 5);
         sizer->Add(changeButton, 0, wxLEFT | wxCENTER, 5);
         sizer->Add(removeButton, 0, wxLEFT | wxRIGHT | wxCENTER, 5);
         mChangeButton = changeButton;
         mOptionsButton = optionsButton;

         auto vSizer = std::make_unique<wxBoxSizer>(wxVERTICAL);
         mNormalControls = sizer.get();
         vSizer->Add(sizer.release(), 0, wxUP | wxDOWN | wxEXPAND, 10);
         auto *normalization = new wxBoxSizer(wxVERTICAL);
         const auto addMode = [&](int mode, const TranslatableString &name,
                                  AButton *&button, wxStaticText *&target, wxStaticText *&result) {
            auto *line = new wxBoxSizer(wxHORIZONTAL);
            line->AddSpacer(theTheme.ImageSize(bmpDragArea).x + 18);
            auto *power = new ThemedAButtonWrapper<AButton>(this);
            power->SetTranslatableLabel(name);
            power->SetToolTip(name);
            power->SetImageIndices(0, bmpEffectOff, bmpEffectOff,
               bmpEffectOn, bmpEffectOn, bmpEffectOff);
            power->SetButtonToggles(true);
            power->SetBackgroundColorIndex(clrEffectListItemBackground);
            const auto powerSize = theTheme.ImageSize(bmpEffectOff);
            power->SetMinSize(powerSize);
            power->SetMaxSize(powerSize);
            button = power;
            line->Add(button, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 4);
            auto *label = new wxStaticText(this, wxID_ANY, name.Translation());
            label->SetFont(GetFont().Smaller());
            line->Add(label, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 5);
            target = new wxStaticText(this, wxID_ANY, wxEmptyString);
            target->SetFont(GetFont().Smaller());
            target->SetToolTip(XO("Double-click to edit target").Translation());
            line->Add(target, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 6);
            result = new wxStaticText(this, wxID_ANY, wxEmptyString);
            result->SetFont(GetFont().Smaller());
            line->Add(result, 0, wxALIGN_CENTER_VERTICAL);
            normalization->Add(line, 0, wxEXPAND | wxBOTTOM, 2);
            button->Bind(wxEVT_BUTTON, [this, mode](wxCommandEvent &) {
               ChangeNormalization(mode, false);
            });
            target->Bind(wxEVT_LEFT_DCLICK, [this, mode](wxMouseEvent &) {
               ChangeNormalization(mode, true);
            });
         };
         addMode(1, XO("Peak"), mPeakToggle, mPeakTarget, mPeakResult);
         addMode(2, XO("LUFS"), mLoudnessToggle, mLoudnessTarget, mLoudnessResult);
         mNormalizationControls = normalization;
         vSizer->Add(normalization, 0, wxEXPAND | wxBOTTOM, FromDIP(5));
         vSizer->Show(mNormalizationControls, false);


         SetSizer(vSizer.release());

#if wxUSE_ACCESSIBILITY
         SetAccessible(safenew RealtimeEffectControlAx(this));
#endif
      }

      static const PluginDescriptor *GetPlugin(const PluginID &ID) {
         auto desc = PluginManager::Get().GetPlugin(ID);
         return desc;
      }

      //! @pre `mEffectState != nullptr`
      TranslatableString GetEffectName() const
      {
         const auto &ID = mEffectState->GetID();
         const auto desc = GetPlugin(ID);
         return desc
            ? desc->GetSymbol().Msgid()
            : XO("%s (missing)")
               .Format(PluginManager::GetEffectNameFromID(ID).GET());
      }

      void SetEffect(AudacityProject& project,
         const std::shared_ptr<SampleTrack>& track,
         const std::shared_ptr<RealtimeEffectState> &pState)
      {
         mProject = &project;
         mTrack = track;
         mEffectState = pState;
         mProfileStatus.reset();
         SetMovable(!IsPreviewNormalization(pState));

         mSubscription = mEffectState->Subscribe([this](RealtimeEffectStateChange state) {
            state == RealtimeEffectStateChange::EffectOn 
               ? mEnableButton->PushDown() 
               : mEnableButton->PopUp();

            if (mProject)
               ProjectHistory::Get(*mProject).ModifyState(false);
         });

         TranslatableString label;
         if (pState) {
            label = GetEffectName();
            mSettingsAccess = pState->GetAccess();
         }
         else
            mSettingsAccess.reset();
         if (mEnableButton)
            mSettingsAccess && mSettingsAccess->Get().extra.GetActive()
               ? mEnableButton->PushDown()
               : mEnableButton->PopUp();
         if (mOptionsButton)
         {
            const auto *plugin = pState ? GetPlugin(pState->GetID()) : nullptr;
            const bool invert = plugin &&
               plugin->GetSymbol().Internal() == EffectInvert::Symbol.Internal();
            mOptionsButton->SetTranslatableLabel(invert
               ? Verbatim(wxString::Format(wxT("Ø %s"), label.Translation())) : label);
            mOptionsButton->SetToolTip(invert ? XO("Toggle polarity inversion") : TranslatableString{});
            mOptionsButton->SetEnabled(plugin != nullptr);
            RefreshPreviewGainLabel();
         }
      }

      void RefreshPreviewGainLabel()
      {
         if (!mEffectState || !mSettingsAccess)
            return;
         const auto &settings = mSettingsAccess->Get();
         if (mOptionsButton && RealtimeNoiseReduction::IsNoiseReduction(settings)) {
            auto *track = dynamic_cast<WaveTrack *>(mTrack.get());
            const auto row = EffectRow(track);
            if (!row)
               return;
            using Status = RealtimeNoiseReduction::ProfileStatus;
            const auto status = RealtimeNoiseReduction::Status(settings, *track, *row);
            if (mProfileStatus == status)
               return;
            mProfileStatus = status;
            auto label = GetEffectName();
            TranslatableString hint;
            if (status == Status::Missing) {
               label = XO("NR (unlearned)");
               hint = XO("Audio passes through unchanged. Right-click to learn a noise profile.");
            }
            else if (status == Status::Stale) {
               label = XO("NR (stale)");
               hint = XO("Upstream processing changed. The saved profile is still in use. Right-click to relearn.");
            }
            else if (status == Status::Unknown)
               hint = XO("This profile has no record of upstream settings. Right-click to relearn.");
            mOptionsButton->SetTranslatableLabel(label);
            mOptionsButton->SetToolTip(hint);
            return;
         }
         if (const auto norm = PreviewPeakGain::ReadNormalization(settings)) {
            SetMovable(false);
            auto *track = dynamic_cast<WaveTrack *>(mTrack.get());
            const auto row = EffectRow(track);
            const bool enabled = row && *row &&
               RealtimeEffectList::Get(*track).IsStageEnabled(*row - 1);
            if (IsThisEnabled() != enabled)
               Enable(enabled);
            for (auto *button : { mPeakToggle, mLoudnessToggle })
               if (button->IsEnabled() != enabled)
                  button->SetEnabled(enabled);
            const bool active = enabled && settings.extra.GetActive();
            const auto showPower = [](AButton &button, bool enabled) {
               if (enabled != button.IsDown())
                  enabled ? button.PushDown() : button.PopUp();
            };
            showPower(*mPeakToggle, active && norm->mode == 1);
            showPower(*mLoudnessToggle, active && norm->mode == 2);
            const auto update = [&](wxStaticText *text, const wxString &value) {
               if (text->GetLabel() != value) {
                  text->SetLabel(value);
                  Layout();
               }
            };
            const auto *preview = enabled
               ? TrackWaveformPreview::FindRow(*track, active ? *row : *row - 1) : nullptr;
            update(mPeakTarget, wxString::Format("%.2f", norm->peakTarget));
            update(mLoudnessTarget, wxString::Format("%.1f", norm->loudnessTarget));
            const auto gain = *PreviewPeakGain::Read(settings);
            const bool stale = !preview || preview->IsStale(*track);
            auto font = GetFont().Smaller();
            if (stale)
               font = font.Italic();
            const auto color = stale ? wxColour(150, 150, 150) : GetForegroundColour();
            const auto style = [&](wxStaticText *control) {
               if (control->GetFont() != font)
                  control->SetFont(font);
               if (control->GetForegroundColour() != color)
                  control->SetForegroundColour(color);
            };
            style(mPeakTarget);
            style(mLoudnessTarget);
            const auto showResult = [&](wxStaticText *control, int mode) {
               style(control);
               update(control, active && norm->mode == mode &&
                  PreviewPeakGain::NormalizationGain(gain) != 0.0
                  ? wxString::Format("(%+.2f dB)", gain) : wxString{});
            };
            showResult(mPeakResult, 1);
            showResult(mLoudnessResult, 2);
            if (!mShowingNormalization) {
               mShowingNormalization = true;
               GetSizer()->Show(mNormalControls, false);
               GetSizer()->Show(mNormalizationControls, true);
            }
            const auto height = GetSizer()->CalcMin().y;
            if (GetMinSize().y != height) {
               SetMinSize({-1, height});
               InvalidateBestSize();
               GetParent()->InvalidateBestSize();
            }
            Layout();
            return;
         }
         if (const auto gain = PreviewPeakGain::Read(settings)) {
            if (mOptionsButton)
               mOptionsButton->SetTranslatableLabel(XO("Peak Gain %+.2f dB").Format(*gain));
            if (mEnableButton)
               settings.extra.GetActive() ? mEnableButton->PushDown() : mEnableButton->PopUp();
         }
      }

      void SetPreviewProcessing(bool processing)
      {
         if (mPreviewProcessing == processing)
            return;
         mPreviewProcessing = processing;
         mOptionsButton->SetFont(processing ? GetFont().Bold() : GetFont());
         mOptionsButton->Refresh(false);
      }

      wxPoint PreviewAnchor() const
      {
         if (mSettingsAccess && PreviewPeakGain::ReadNormalization(mSettingsAccess->Get()))
            return {0, (mPeakToggle->GetPosition().y + mPeakToggle->GetSize().y / 2 +
                        mLoudnessToggle->GetPosition().y + mLoudnessToggle->GetSize().y / 2) / 2};
         return {0, GetClientSize().y / 2};
      }

      std::optional<size_t> EffectRow(WaveTrack *track) const
      {
         if (!track)
            return {};
         auto &chain = RealtimeEffectList::Get(*track);
         for (size_t row = 0; row < chain.GetStatesCount(); ++row)
            if (chain.GetStateAt(row) == mEffectState)
               return row;
         return {};
      }

      void ChangeNormalization(int mode, bool edit)
      {
         if (!mProject || !mSettingsAccess)
            return;
         const auto &current = mSettingsAccess->Get();
         auto norm = PreviewPeakGain::ReadNormalization(current);
         if (!norm)
            return;
         auto *track = dynamic_cast<WaveTrack *>(mTrack.get());
         const auto row = EffectRow(track);
         if (!row || *row == 0 || !RealtimeEffectList::Get(*track).IsStageEnabled(*row - 1))
            return;
         auto &target = mode == 1 ? norm->peakTarget : norm->loudnessTarget;
         const bool wasActive = current.extra.GetActive();
         if (edit) {
            wxTextEntryDialog dialog(this, mode == 1 ? XO("Target peak (dBFS)").Translation()
               : XO("Target loudness (LUFS)").Translation(),
               XO("Preview Normalization").Translation(), wxString::Format("%.2f", target));
            double value{};
            if (dialog.ShowModal() != wxID_OK)
               return;
            if (!dialog.GetValue().ToDouble(&value) || !std::isfinite(value) ||
                value > 0 || value < (mode == 1 ? -300.0 : -70.0)) {
               BasicUI::ShowMessageBox(XO("Enter a target within the supported range."));
               return;
            }
            target = value;
         }
         bool active = edit ? wasActive : !(wasActive && norm->mode == mode);
         if (!edit || !wasActive)
            norm->mode = mode;
         std::optional<double> gain;
         if (const auto *preview = TrackWaveformPreview::FindRow(*track, *row - 1);
             active && preview && !preview->IsStale(*track)) {
            gain = PreviewPeakGain::RequiredGain(*norm,
               preview->AbsolutePeak(), preview->loudness);
         }
         if (!edit && active && !gain) {
            RefreshPreviewGainLabel();
            BasicUI::ShowMessageBox(XO("Generate a fresh preview with measurable audio before enabling this normalization."));
            return;
         }
         if (gain && *gain == 0.0)
            active = false;
         auto settings = current;
         PreviewPeakGain::SetNormalization(settings, *norm);
         if (gain)
            PreviewPeakGain::SetGain(settings, *gain);
         settings.extra.SetActive(active);
         mEffectState->RestoreSettings(std::move(settings));
         TrackWaveformPreview::RefreshNormalizationStage(*track, *row);
         const auto key = NormalizationPreference(RealtimeEffectList::Get(*track)
            .GetStateAt(*row - 1)->GetID());
         gPrefs->Write(key + "/Mode", active ? norm->mode : 0);
         gPrefs->Write(key + "/Peak", norm->peakTarget);
         gPrefs->Write(key + "/LUFS", norm->loudnessTarget);
         if (edit)
            gPrefs->Write(mode == 1 ? "/Effects/PreviewNormalization/Peak"
                                   : "/Effects/PreviewNormalization/LUFS", target);
         gPrefs->Flush();
         ProjectHistory::Get(*mProject).PushState(
            XO("Changed preview normalization"), XO("Preview Normalization"));
         RefreshPreviewGainLabel();
      }

      void LearnNoiseProfile()
      {
         auto *track = dynamic_cast<WaveTrack *>(mTrack.get());
         if (!mProject || !mEffectState || !track)
            return;
         const auto row = EffectRow(track);
         if (!row)
            return;
         const auto &selection = ViewInfo::Get(*mProject).selectedRegion;
         if (selection.t1() <= selection.t0()) {
            BasicUI::ShowMessageBox(XO("Select a short section containing only the noise."));
            return;
         }
         auto settings = mEffectState->GetSettings();
         wxBusyCursor busy;
         if (!RealtimeNoiseReduction::Learn(settings, *track, *row,
                 selection.t0(), selection.t1())) {
            BasicUI::ShowMessageBox(XO("Select a longer section with audible noise and no wanted signal."));
            return;
         }
         mEffectState->RestoreSettings(std::move(settings));
         ProjectHistory::Get(*mProject).PushState(
            XO("Learned a realtime noise profile"), XO("Learn Noise Profile"));
      }

      void RemoveFromList()
      {
         if(mProject == nullptr || mEffectState == nullptr)
            return;

         auto& ui = RealtimeEffectStateUI::Get(*mEffectState);
         // Don't need autosave for the effect that is being removed
         ui.Hide();

         auto effectName = GetEffectName();
         //After AudioIO::RemoveState call this will be destroyed
         auto project = mProject.get();
         auto trackName = mTrack ? mTrack->GetName() : _("Master");

         const auto track = mTrack;
         const auto effect = mEffectState;
         auto *audio = AudioIO::Get();
         if (track) {
            auto &chain = RealtimeEffectList::Get(*track);
            const auto row = RealtimeEffectManager::Get(*project).FindState(track.get(), effect);
            const auto next = row ? chain.GetStateAt(*row + 1) : nullptr;
            if (!IsPreviewNormalization(effect) && IsPreviewNormalization(next))
               audio->RemoveState(*project, track.get(), next);
         }
         audio->RemoveState(*project, track.get(), effect);
         ProjectHistory::Get(*project).PushState(
            /*! i18n-hint: undo history record
             first parameter - realtime effect name
             second parameter - track name
             */
            XO("Removed %s from %s").Format(effectName, trackName),
            /*! i18n-hint: undo history record
             first parameter - realtime effect name */
            XO("Remove %s").Format(effectName)
         );
      }

      void OnOptionsClicked(wxCommandEvent& event)
      {
         if(mProject == nullptr || mEffectState == nullptr)
            return;//not initialized

         const auto ID = mEffectState->GetID();
         const auto effectPlugin = EffectManager::Get().GetEffect(ID);

         if(effectPlugin == nullptr)
         {
            ///TODO: effect is not available
            return;
         }

         const auto *plugin = GetPlugin(ID);
         if (plugin && plugin->GetSymbol().Internal() == EffectInvert::Symbol.Internal()) {
            mEffectState->SetActive(!mEffectState->IsEnabled());
            UndoManager::Get(*mProject).MarkUnsaved();
            return;
         }

         auto& effectStateUI = RealtimeEffectStateUI::Get(*mEffectState);

         if (mTrack)
            effectStateUI.UpdateTrackData(*mTrack);
         else
            effectStateUI.UpdateMasterData();
         effectStateUI.Toggle( *mProject );
      }

      void OnChangeButtonClicked(wxCommandEvent& event)
      {
         if(mProject == nullptr)
            return;
         if(mEffectState == nullptr)
            return;//not initialized

         const auto effectID = mEffectPicker->PickEffect(mChangeButton, mEffectState->GetID());
         if(!effectID)
            return;//nothing
         
         auto &em = RealtimeEffectManager::Get(*mProject);
         auto oIndex = em.FindState(mTrack.get(), mEffectState);
         if (!oIndex)
            return;

         auto oldName = GetEffectName();
         auto &project = *mProject;
         const auto track = mTrack;
         const auto next = track ? RealtimeEffectList::Get(*track).GetStateAt(*oIndex + 1) : nullptr;
         auto *audio = AudioIO::Get();
         if (auto state = audio->ReplaceState(project, track.get(), *oIndex, *effectID)
         ){
            // Message subscription took care of updating the button text
            // and destroyed `this`!
            auto effect = state->GetEffect();
            assert(effect); // postcondition of ReplaceState
            if (IsPreviewNormalization(next))
               audio->RemoveState(project, track.get(), next);
            ProjectHistory::Get(project).PushState(
               /*i18n-hint: undo history,
                first and second parameters - realtime effect names
                */
               XO("Replaced %s with %s")
                  .Format(oldName, effect->GetName()),
               /*! i18n-hint: undo history record
                first parameter - realtime effect name */
               XO("Replace %s").Format(oldName));
         }
      }

      void OnPaint(wxPaintEvent&)
      {
         wxBufferedPaintDC dc(this);
         const auto rect = wxRect(GetSize());

         dc.SetPen(*wxTRANSPARENT_PEN);
         dc.SetBrush(GetBackgroundColour());
         dc.DrawRectangle(rect);

         const auto row = mTrack && mProject && mEffectState
            ? RealtimeEffectManager::Get(*mProject).FindState(mTrack.get(), mEffectState)
            : std::nullopt;
         const bool followedByNormalization = row && !mShowingNormalization &&
            IsPreviewNormalization(RealtimeEffectList::Get(*mTrack).GetStateAt(*row + 1));
         if (!followedByNormalization) {
            dc.SetPen(theTheme.Colour(clrEffectListItemBorder));
            dc.DrawLine(rect.GetBottomLeft(), rect.GetBottomRight());
         }

         if(HasFocus())
            AColor::DrawFocus(dc, GetClientRect().Deflate(3, 3));
      }

      void OnFocusChange(wxFocusEvent& evt)
      {
         Refresh(false);
         evt.Skip();
      }
   };

   static wxString GetSafeVendor(const PluginDescriptor& descriptor)
   {
      if (descriptor.GetVendor().empty())
         return XO("Unknown").Translation();

      return descriptor.GetVendor();
   }
}

class RealtimeEffectListWindow
   : public wxScrolledWindow
   , public RealtimeEffectPicker
   , public PrefsListener
{
   wxWeakRef<AudacityProject> mProject;
   std::shared_ptr<SampleTrack> mTrack;
   RealtimeEffectList *mStack{};
   AButton* mAddEffect{nullptr};
   AButton* mAddFavorite{nullptr};
   wxWindow* mEffectListContainer{nullptr};

   std::unique_ptr<MenuTable::MenuItem> mEffectMenuRoot;
   
   Observer::Subscription mEffectListItemMovedSubscription;
   Observer::Subscription mPluginsChangedSubscription;

public:
   RealtimeEffectListWindow(wxWindow *parent,
                     wxWindowID winid = wxID_ANY,
                     const wxPoint& pos = wxDefaultPosition,
                     const wxSize& size = wxDefaultSize,
                     long style = wxScrolledWindowStyle,
                     const wxString& name = wxPanelNameStr)
      : wxScrolledWindow(parent, winid, pos, size, style, name)
   {
#ifdef __WXMSW__
      //Fixes flickering on redraw
      wxScrolledWindow::SetDoubleBuffered(true);
#endif
      auto rootSizer = std::make_unique<wxBoxSizer>(wxVERTICAL);

      auto effectListContainer = safenew ThemedWindowWrapper<wxPanel>(this, wxID_ANY);
      effectListContainer->SetBackgroundColorIndex(clrMedium);
      effectListContainer->SetSizer(safenew wxBoxSizer(wxVERTICAL));
      effectListContainer->SetDoubleBuffered(true);
      effectListContainer->Hide();
      mEffectListContainer = effectListContainer;

      const auto addButton = [this](const TranslatableString &text, bool favorite) {
         auto *button = safenew ThemedAButtonWrapper<AButton>(this, wxID_ANY);
         button->SetImageIndices(0, bmpHButtonNormal, bmpHButtonHover,
            bmpHButtonDown, bmpHButtonHover, bmpHButtonDisabled);
         button->SetTranslatableLabel(text);
         button->SetButtonType(AButton::TextButton);
         button->SetBackgroundColorIndex(clrMedium);
         button->SetForegroundColorIndex(clrTrackPanelText);
         button->Bind(wxEVT_BUTTON, [this, button, favorite](wxCommandEvent &) {
            OnAddEffectClicked(*button, favorite);
         });
         return button;
      };
      mAddEffect = addButton(XO("+ Effect"), false);
      mAddFavorite = addButton(XO("+ Favorite"), true);

      //indicates the insertion position of the item
      auto dropHintLine = safenew ThemedWindowWrapper<DropHintLine>(effectListContainer, wxID_ANY);
      dropHintLine->SetBackgroundColorIndex(clrDropHintHighlight);
      dropHintLine->Hide();

      rootSizer->Add(mEffectListContainer, 0, wxEXPAND | wxBOTTOM, 10);
      auto *buttons = safenew wxBoxSizer(wxHORIZONTAL);
      buttons->Add(mAddEffect, 1, wxEXPAND | wxRIGHT, 4);
      buttons->Add(mAddFavorite, 1, wxEXPAND);
      rootSizer->Add(buttons, 0, wxLEFT | wxRIGHT | wxBOTTOM | wxEXPAND, 20);

      SetSizer(rootSizer.release());
      SetMinSize({});

      Bind(EVT_MOVABLE_CONTROL_DRAG_STARTED, [dropHintLine](const MovableControlEvent& event)
      {
         if(auto window = dynamic_cast<wxWindow*>(event.GetEventObject()))
            window->Raise();
      });
      Bind(EVT_MOVABLE_CONTROL_DRAG_POSITION, [this, dropHintLine](const MovableControlEvent& event)
      {
         constexpr auto DropHintLineHeight { 3 };//px

         auto sizer = mEffectListContainer->GetSizer();
         assert(sizer != nullptr);

         if(event.GetSourceIndex() == event.GetTargetIndex())
         {
            //do not display hint line if position didn't change
            dropHintLine->Hide();
            return;
         }

         if(!dropHintLine->IsShown())
         {
            dropHintLine->Show();
            dropHintLine->Raise();
            if(auto window = dynamic_cast<wxWindow*>(event.GetEventObject()))
               window->Raise();
         }

         auto target = event.GetTargetIndex();
         if (mStack && target > event.GetSourceIndex() &&
             IsPreviewNormalization(mStack->GetStateAt(target + 1)))
            ++target;
         auto item = sizer->GetItem(target);
         dropHintLine->SetSize(item->GetSize().x, DropHintLineHeight);

         if(event.GetTargetIndex() > event.GetSourceIndex())
            dropHintLine->SetPosition(item->GetRect().GetBottomLeft() - wxPoint(0, DropHintLineHeight));
         else
            dropHintLine->SetPosition(item->GetRect().GetTopLeft());
      });
      Bind(EVT_MOVABLE_CONTROL_DRAG_FINISHED, [this, dropHintLine](const MovableControlEvent& event)
      {
         dropHintLine->Hide();

         if (!mProject || !mStack)
            return;

         auto& effectList = *mStack;
         const auto from = event.GetSourceIndex();
         auto to = event.GetTargetIndex();
         const auto effect = effectList.GetStateAt(from);
         if (!effect || IsPreviewNormalization(effect))
            return;
         if (to > 0 && IsPreviewNormalization(effectList.GetStateAt(to)))
            --to;
         if (from != to) {
            auto effectName = effect->GetEffect()->GetName();
            const bool up = to < from;
            const bool paired = IsPreviewNormalization(effectList.GetStateAt(from + 1));
            if (!up && IsPreviewNormalization(effectList.GetStateAt(to + 1)))
               ++to;
            effectList.MoveEffect(from, to);
            if (paired)
               effectList.MoveEffect(up ? from + 1 : from, up ? to + 1 : to);
            ProjectHistory::Get(*mProject).PushState(
               (up
                  /*! i18n-hint: undo history record
                   first parameter - realtime effect name
                   second parameter - track name
                   */
                  ? XO("Moved %s up in %s")
                  /*! i18n-hint: undo history record
                   first parameter - realtime effect name
                   second parameter - track name
                   */
                  : XO("Moved %s down in %s"))
                  .Format(effectName, mTrack ? mTrack->GetName() : _("Master")),
               XO("Change effect order"), UndoPush::CONSOLIDATE);
         }
         else
         {
            wxWindowUpdateLocker freeze(this);
            Layout();
         }
      });
      SetScrollRate(0, 20);
      
      mPluginsChangedSubscription = PluginManager::Get().Subscribe(
         [this](PluginsChangedMessage)
         {
            UpdateEffectMenuItems();
         });
      UpdateEffectMenuItems();
   }

   void UpdatePrefs() override
   {
      UpdateEffectMenuItems();
   }
   
   std::optional<wxString> PickEffect(wxWindow* parent, const wxString& selectedEffectID) override
   {
      wxMenu menu;
      wxArrayString favorites;
      FavoriteMenuItems shortcuts;
      bool alreadyFavorite = false;
      int toggleFavorite = wxID_NONE;
      if (!selectedEffectID.empty()) {
         favorites = ReadFavorites();
         alreadyFavorite = favorites.Index(selectedEffectID) != wxNOT_FOUND;
         auto favoriteMenu = std::make_unique<wxMenu>();
         shortcuts = AppendFavoriteItems(*favoriteMenu, favorites);
         favoriteMenu->AppendSeparator();
         toggleFavorite = favoriteMenu->Append(wxID_ANY, alreadyFavorite
            ? _("Remove current effect from Favorites")
            : _("Add current effect to Favorites"))->GetId();
         menu.AppendSubMenu(favoriteMenu.release(), _("Favorites"));
         menu.AppendSeparator();
      }

      RealtimeEffectsMenuVisitor visitor { menu };
      
      Registry::Visit(visitor, mEffectMenuRoot.get());
      
      int commandId = wxID_NONE;
      
      menu.AppendSeparator();
      menu.Append(wxID_MORE, _("Get more effects..."));
      
      menu.Bind(wxEVT_MENU, [&](wxCommandEvent evt) { commandId = evt.GetId(); });
      
      if(parent->PopupMenu(&menu, parent->GetClientRect().GetLeftBottom()) && commandId != wxID_NONE)
      {
         if(commandId == wxID_MORE)
            OpenInDefaultBrowser("https://plugins.audacityteam.org/");
         else if (commandId == toggleFavorite) {
            if (alreadyFavorite)
               favorites.Remove(selectedEffectID);
            else
               favorites.Add(selectedEffectID);
            SaveFavorites(favorites);
         }
         else {
            const auto shortcut = std::find_if(shortcuts.begin(), shortcuts.end(),
               [commandId](const auto &entry) { return entry.first == commandId; });
            if (shortcut != shortcuts.end()) {
               if (shortcut->second != selectedEffectID)
                  return shortcut->second;
            }
            else
               return visitor.GetPluginID(commandId).GET();
         }
      }
      
      return {};
   }
   
   void UpdateEffectMenuItems()
   {
      using namespace MenuTable;
      auto root = Menu("", TranslatableString{});

      static auto realtimeEffectPredicate = [](const PluginDescriptor& desc)
      {
         return desc.IsEffectRealtime();
      };

      const auto groupby = RealtimeEffectsGroupBy.Read();

      auto analyzeSection = Section("", Menu("", XO("Analyze")));
      auto submenu =
         static_cast<MenuItem*>(analyzeSection->begin()->get());
      MenuHelper::PopulateEffectsMenu(
         *submenu,
         EffectTypeAnalyze,
         {}, groupby, nullptr,
         realtimeEffectPredicate
      );
      
      if(!submenu->empty())
      {
         root->push_back(move(analyzeSection));
      }
   
      MenuHelper::PopulateEffectsMenu(
         *root,
         EffectTypeProcess,
         {}, groupby, nullptr,
         realtimeEffectPredicate
      );
      
      mEffectMenuRoot.swap(root);
   }
   
   void OnEffectListItemChange(const RealtimeEffectListMessage& msg)
   {
      if (msg.type == RealtimeEffectListMessage::Type::Reset) {
         ReloadEffectsList();
         return;
      }
      auto sizer = mEffectListContainer->GetSizer();
      const auto insertItem = [this, &msg](){
         auto& effects = *mStack;
         InsertEffectRow(msg.srcIndex, effects.GetStateAt(msg.srcIndex));
      };
      const auto removeItem = [&](){
         auto& ui = RealtimeEffectStateUI::Get(*msg.affectedState);
         // Don't need to auto-save changed settings of effect that is deleted
         // Undo history push will do it anyway
         ui.Hide();
         
         auto window = sizer->GetItem(msg.srcIndex)->GetWindow();
         sizer->Remove(msg.srcIndex);
         wxTheApp->CallAfter([ref = wxWeakRef { window }] {
            if(ref) ref->Destroy();
         });
         
         if(sizer->IsEmpty())
         {
            if(mEffectListContainer->IsDescendant(FindFocus()))
               mAddEffect->SetFocus();
            
            mEffectListContainer->Hide();
         }
      };

      wxWindowUpdateLocker freeze(this);
      if(msg.type == RealtimeEffectListMessage::Type::Move)
      {
         const auto sizer = mEffectListContainer->GetSizer();

         const auto movedItem = sizer->GetItem(msg.srcIndex);

         const auto proportion = movedItem->GetProportion();
         const auto flag = movedItem->GetFlag();
         const auto border = movedItem->GetBorder();
         const auto window = movedItem->GetWindow();

         if(msg.srcIndex < msg.dstIndex)
            window->MoveAfterInTabOrder(sizer->GetItem(msg.dstIndex)->GetWindow());
         else
            window->MoveBeforeInTabOrder(sizer->GetItem(msg.dstIndex)->GetWindow());
         
         sizer->Remove(msg.srcIndex);
         sizer->Insert(msg.dstIndex, window, proportion, flag, border);
      }
      else if(msg.type == RealtimeEffectListMessage::Type::Insert)
      {
         insertItem();
      }
      else if(msg.type == RealtimeEffectListMessage::Type::WillReplace)
      {
         removeItem();
      }
      else if(msg.type == RealtimeEffectListMessage::Type::DidReplace)
      {
         insertItem();
      }
      else if(msg.type == RealtimeEffectListMessage::Type::Remove)
      {
         if (auto *track = dynamic_cast<WaveTrack *>(mTrack.get()))
            TrackWaveformPreview::RemovedStage(*track, msg.srcIndex, msg.affectedState);
         removeItem();
      }
      mEffectListContainer->InvalidateBestSize();
      InvalidateBestSize();
      Layout();
      FitInside();
      mEffectListContainer->Refresh();
      SendSizeEventToParent();
   }

   void ResetTrack()
   {
      SetStack(nullptr, {}, nullptr);
   }

   void SetTrack(AudacityProject &project, const std::shared_ptr<SampleTrack> &track)
   {
      SetStack(&project, track, &RealtimeEffectList::Get(*track));
      UpdateRealtimeEffectUIData(*track);
   }

   void SetMaster(AudacityProject &project)
   {
      SetStack(&project, {}, &RealtimeEffectList::Get(project));
   }

   void SetStack(AudacityProject *project, const std::shared_ptr<SampleTrack> &track,
      RealtimeEffectList *stack)
   {
      if (mStack == stack && mTrack == track)
         return;
      mEffectListItemMovedSubscription.Reset();
      mTrack = track;
      mProject = project;
      mStack = stack;
      if (stack)
         mEffectListItemMovedSubscription = stack->Subscribe(
            *this, &RealtimeEffectListWindow::OnEffectListItemChange);
      ReloadEffectsList();
   }

   void EnableEffects(bool enable)
   {
      if (mStack)
         mStack->SetActive(enable);
   }

public:
   void ShowPreviewProgress(const std::optional<TrackWaveformPreview::Progress> &progress)
   {
      auto *sizer = mEffectListContainer->GetSizer();
      for (size_t row = 0; row < sizer->GetItemCount(); ++row)
         if (auto *control = dynamic_cast<RealtimeEffectControl *>(sizer->GetItem(row)->GetWindow()))
            control->SetPreviewProcessing(progress && row >= progress->firstRow &&
                                          row <= progress->lastRow);
   }

   void RefreshPreviewGainLabels()
   {
      auto *sizer = mEffectListContainer->GetSizer();
      bool needsLayout = false;
      for (size_t row = 0; row < EffectRowCount(); ++row) {
         RefreshPreviewGainLabel(row);
         auto *window = sizer->GetItem(row)->GetWindow();
         if (window && window->GetSize().y < window->GetMinSize().y)
            needsLayout = true;
      }
      if (needsLayout) {
         mEffectListContainer->InvalidateBestSize();
         InvalidateBestSize();
         Layout();
         FitInside();
         mEffectListContainer->Layout();
      }
   }

   void RefreshPreviewGainLabel(size_t row)
   {
      if (auto *item = mEffectListContainer->GetSizer()->GetItem(row))
         if (auto *control = dynamic_cast<RealtimeEffectControl *>(item->GetWindow()))
            control->RefreshPreviewGainLabel();
   }

   void ReservePreviewSourceRow()
   {
      GetSizer()->PrependSpacer(22);
   }

   int PreviewRowY(wxWindow &rail, size_t stageRow) const
   {
      auto *sizer = mEffectListContainer->GetSizer();
      if (auto *item = sizer->GetItem(stageRow))
         if (const auto *row = dynamic_cast<const RealtimeEffectControl *>(item->GetWindow()))
            return rail.ScreenToClient(row->ClientToScreen(row->PreviewAnchor())).y;
      return -1;
   }

   int PreviewSourceY(wxWindow &rail) const
   {
      return rail.ScreenToClient(ClientToScreen(CalcScrolledPosition(wxPoint{0, 11}))).y;
   }

   size_t EffectRowCount() const
   {
      return mEffectListContainer->GetSizer()->GetItemCount();
   }

private:
   void ReloadEffectsList()
   {
      wxWindowUpdateLocker freeze(this);
      
      //delete items that were added to the sizer
      mEffectListContainer->Hide();
      mEffectListContainer->GetSizer()->Clear(true);

      
      if(!mStack || mStack->GetStatesCount() == 0)
         mEffectListContainer->Hide();
      
      auto isEmpty{true};
      if(mStack)
      {
         auto& effects = *mStack;
         isEmpty = effects.GetStatesCount() == 0;
         for(size_t i = 0, count = effects.GetStatesCount(); i < count; ++i)
            InsertEffectRow(i, effects.GetStateAt(i));
      }
      mAddEffect->SetEnabled(mStack != nullptr);
      mAddFavorite->SetEnabled(mStack != nullptr);
      //Workaround for GTK: Underlying GTK widget does not update
      //its size when wxWindow size is set to zero
      mEffectListContainer->Show(!isEmpty);
      mEffectListContainer->InvalidateBestSize();
      InvalidateBestSize();
      Layout();
      FitInside();
      SendSizeEventToParent();
   }

   void OnAddEffectClicked(wxWindow &button, bool favorite)
   {
      if(!mStack || mProject == nullptr)
         return;

      std::optional<wxString> effectID;
      if (favorite) {
         bool manageFavorites = false;
         wxMenu menu;
         for (const auto &[item, id] : AppendFavoriteItems(menu, ReadFavorites()))
            menu.Bind(wxEVT_MENU, [&, id](wxCommandEvent &) { effectID = id; }, item);
         menu.AppendSeparator();
         auto *manage = menu.Append(wxID_ANY, _("Manage Favorites…"));
         menu.Bind(wxEVT_MENU, [&](wxCommandEvent &) {
            manageFavorites = true;
         }, manage->GetId());
         button.PopupMenu(&menu, button.GetClientRect().GetLeftBottom());
         if (manageFavorites) {
            RealtimeEffectPanel::ManageFavorites(*this);
            return;
         }
      }
      else
         effectID = PickEffect(&button, {});
      
      if(!effectID || effectID->empty())
         return;

      auto plug = PluginManager::Get().GetPlugin(*effectID);
      if(!plug)
         return;

      if(!PluginManager::IsPluginAvailable(*plug)) {
         BasicUI::ShowMessageBox(
            XO("This plugin could not be loaded.\nIt may have been deleted."),
            BasicUI::MessageBoxOptions()
               .Caption(XO("Plugin Error")));

         return;
      }

      if(auto state = AudioIO::Get()->AddState(*mProject, mTrack.get(), *effectID))
      {
         auto effect = state->GetEffect();
         assert(effect); // postcondition of AddState
         const auto effectName = effect->GetName();
         ProjectHistory::Get(*mProject).PushState(
            /*! i18n-hint: undo history record
             first parameter - realtime effect name
             second parameter - track name
             */
            XO("Added %s to %s").Format(effectName, mTrack ? mTrack->GetName() : _("Master")),
            //i18n-hint: undo history record
            XO("Add %s").Format(effectName));
      }
   }

   void InsertEffectRow(size_t index,
      const std::shared_ptr<RealtimeEffectState> &pState)
   {
      if(mProject == nullptr)
         return;

      // See comment in ReloadEffectsList
      if(!mEffectListContainer->IsShown())
         mEffectListContainer->Show();

      auto row = safenew ThemedWindowWrapper<RealtimeEffectControl>(mEffectListContainer, this, wxID_ANY);
      row->SetBackgroundColorIndex(clrEffectListItemBackground);
      row->SetEffect(*mProject, mTrack, pState);
      mEffectListContainer->GetSizer()->Insert(index, row, 0, wxEXPAND);
   }
};


struct RealtimeEffectPanel::PrefsListenerHelper : PrefsListener
{
   AudacityProject& mProject;

   explicit PrefsListenerHelper(AudacityProject& project)
       : mProject { project }
   {}

   void UpdatePrefs() override
   {
      auto& trackList = TrackList::Get(mProject);
      for (auto waveTrack : trackList.Any<WaveTrack>())
         ReopenRealtimeEffectUIData(mProject, *waveTrack);
   }
};

namespace {
AttachedWindows::RegisteredFactory sKey{
[](AudacityProject &project) -> wxWeakRef<wxWindow> {
   constexpr auto EffectsPanelMinWidth { 255 };

   const auto pProjectWindow = &ProjectWindow::Get(project);
   auto effectsPanel = safenew ThemedWindowWrapper<RealtimeEffectPanel>(
      project, pProjectWindow->GetContainerWindow(), wxID_ANY);
   effectsPanel->SetMinSize({EffectsPanelMinWidth, -1});
   effectsPanel->SetName(_("Realtime effects"));
   effectsPanel->SetBackgroundColorIndex(clrMedium);
   effectsPanel->Hide();//initially hidden
   return effectsPanel;
}
};
}

RealtimeEffectPanel &RealtimeEffectPanel::Get(AudacityProject &project)
{
   return GetAttachedWindows(project).Get<RealtimeEffectPanel>(sKey);
}

const RealtimeEffectPanel &
RealtimeEffectPanel::Get(const AudacityProject &project)
{
   return Get(const_cast<AudacityProject &>(project));
}

RealtimeEffectPanel::RealtimeEffectPanel(
   AudacityProject& project, wxWindow* parent, wxWindowID id, const wxPoint& pos,
   const wxSize& size,
   long style, const wxString& name)
      : wxPanel(parent, id, pos, size, style, name)
      , mProject(project)
      , mPrefsListenerHelper(std::make_unique<PrefsListenerHelper>(project))
{
   auto vSizer = std::make_unique<wxBoxSizer>(wxVERTICAL);

   auto header = safenew ThemedWindowWrapper<ListNavigationPanel>(this, wxID_ANY);
#if wxUSE_ACCESSIBILITY
   safenew WindowAccessible(header);
#endif
   header->SetBackgroundColorIndex(clrMedium);
   {
      auto hSizer = std::make_unique<wxBoxSizer>(wxHORIZONTAL);
      auto toggleEffects = safenew ThemedAButtonWrapper<AButton>(header);
      toggleEffects->SetImageIndices(0, bmpEffectOff, bmpEffectOff, bmpEffectOn, bmpEffectOn, bmpEffectOff);
      toggleEffects->SetButtonToggles(true);
      toggleEffects->SetTranslatableLabel(XO("All realtime effects power"));
      toggleEffects->SetBackgroundColorIndex(clrMedium);
      mToggleEffects = toggleEffects;

      toggleEffects->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
         RealtimeEffectList::Get(mProject).SetProjectEffectsEnabled(mToggleEffects->IsDown());
         SavePowerSettings();
      });

      hSizer->Add(toggleEffects, 0, wxSTRETCH_NOT | wxALIGN_CENTER | wxLEFT, 5);
      {
         auto vSizer = std::make_unique<wxBoxSizer>(wxVERTICAL);

         auto headerText = safenew ThemedWindowWrapper<wxStaticText>(header, wxID_ANY, wxEmptyString);
         headerText->SetFont(wxFont(wxFontInfo().Bold()));
         headerText->SetTranslatableLabel(XO("Realtime Effects"));
         headerText->SetForegroundColorIndex(clrTrackPanelText);

         vSizer->Add(headerText);

         hSizer->Add(vSizer.release(), 1, wxEXPAND | wxALL, 10);
      }
      auto close = safenew ThemedAButtonWrapper<AButton>(header);
      close->SetTranslatableLabel(XO("Close"));
      close->SetImageIndices(0, bmpCloseNormal, bmpCloseHover, bmpCloseDown, bmpCloseHover, bmpCloseDisabled);
      close->SetBackgroundColorIndex(clrMedium);

      close->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) { Close(); });

      hSizer->Add(close, 0, wxSTRETCH_NOT | wxALIGN_CENTER | wxRIGHT, 5);

      header->SetSizer(hSizer.release());
   }
   vSizer->Add(header, 0, wxEXPAND);
   const auto addStackHeader = [&](const TranslatableString &powerLabel,
      const TranslatableString &title, AButton *&power, bool preview = false) {
      auto *row = safenew wxBoxSizer(wxHORIZONTAL);
      auto *button = safenew ThemedAButtonWrapper<AButton>(this);
      button->SetImageIndices(0, bmpEffectOff, bmpEffectOff, bmpEffectOn,
         bmpEffectOn, bmpEffectOff);
      button->SetButtonToggles(true);
      button->SetTranslatableLabel(powerLabel);
      button->SetBackgroundColorIndex(clrMedium);
      power = button;
      auto *label = safenew ThemedWindowWrapper<wxStaticText>(this, wxID_ANY,
         wxEmptyString, wxDefaultPosition, wxDefaultSize, wxST_ELLIPSIZE_END);
      label->SetTranslatableLabel(title);
      label->SetForegroundColorIndex(clrTrackPanelText);
      row->Add(button, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 6);
      row->Add(label, 1, wxALIGN_CENTER_VERTICAL);
      if (preview) {
         mPreviewButton = safenew wxButton(this, wxID_ANY, XO("Preview").Translation(),
            wxDefaultPosition, wxDefaultSize, wxBU_EXACTFIT);
         row->Add(mPreviewButton, 0, wxALIGN_CENTER_VERTICAL | wxLEFT, 6);
      }
      vSizer->Add(row, 0, wxEXPAND | wxALL, 6);
      return label;
   };

   mTrackTitle = addStackHeader(XO("Track effects power"), {}, mTrackPower, true);
   mPreviewButton->SetToolTip(XO("Generate a waveform preview. Right-click for options.").Translation());
   mPreviewButton->Disable();
   mPreviewButton->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) {
      const auto track = std::dynamic_pointer_cast<WaveTrack>(mCurrentTrack.lock());
      const auto owner = track ? track->GetOwner() : nullptr;
      if (owner) {
         const auto leader = static_cast<WaveTrack *>(*owner->Find(track.get()));
         std::optional<size_t> row;
         if (!PreviewEnd(*leader, row))
            TrackWaveformPreview::SelectStage(*leader, 0);
         else if (TrackWaveformPreview::Generate(*leader, mPreviewResolution, row))
            EnsurePreviewNormalization(mProject, *leader);
         UpdatePreviewStage();
      }
   });
   mPreviewButton->Bind(wxEVT_CONTEXT_MENU, [this](wxContextMenuEvent &) {
      wxMenu menu;
      auto *previewAll = menu.Append(wxID_ANY, XO("Preview All Tracks").Translation());
      menu.Bind(wxEVT_MENU, [this](wxCommandEvent &) {
         auto &tracks = TrackList::Get(mProject);
         const auto resolution = mPreviewResolution;
         std::vector<std::weak_ptr<WaveTrack>> batch;
         for (auto *track : tracks.Any<WaveTrack>())
            batch.emplace_back(track->SharedPointer<WaveTrack>());

         // TrackFocus publishes through CallAfter, which can be deferred
         // until the synchronous Preview batch returns to the event loop.
         const auto followFocus = [this] {
            auto *focused = dynamic_cast<SampleTrack *>(TrackFocus::Get(mProject).Get());
            if (IsShownOnScreen() && focused != mCurrentTrack.lock().get())
               ShowPanel(focused, false);
         };
         using Clock = std::chrono::steady_clock;
         const auto start = Clock::now();
         wxLogMessage("Preview All: starting scan of %zu tracks", batch.size());
         size_t position{}, done{}, skipped{}, reused{}, built{}, bytes{};
         double audio{};
         const auto summary = [&](const wxString &status) {
            const auto elapsed = std::chrono::duration<double>(Clock::now() - start).count();
            wxLogMessage("%s", ProjectFileIO::PackingReport());
            wxLogMessage("Preview All: %s in %.2f s, %zu/%zu tracks completed, %zu skipped, "
               "%zu stages reused, %zu built, %.2f MiB new PCM, %.1f track seconds "
               "(%.1fx realtime including cache hits)", status, elapsed, done,
               batch.size(), skipped, reused, built, bytes / 1048576.0, audio,
               elapsed > 0 ? audio / elapsed : 0.0);
         };
         wxString status = "complete";
         try {
            for (const auto &candidate : batch) {
               ++position;
               const auto track = candidate.lock();
               if (!track || *tracks.Find(track.get()) != track.get()) {
                  wxLogMessage("Preview All: %zu/%zu skipped (track removed)", position, batch.size());
                  ++skipped;
                  continue;
               }
               std::optional<size_t> row;
               if (!PreviewEnd(*track, row)) {
                  TrackWaveformPreview::SelectStage(*track, 0);
                  wxLogMessage("Preview All: %zu/%zu %s skipped (source only)",
                     position, batch.size(), track->GetName());
                  ++skipped;
                  continue;
               }
               if (track->GetEndTime() <= track->GetStartTime() || GetEffectStages(*track).empty()) {
                  wxLogMessage("Preview All: %zu/%zu %s skipped (empty or no enabled stages)",
                     position, batch.size(), track->GetName());
                  ++skipped;
                  continue;
               }
               wxLogMessage("Preview All: %zu/%zu %s", position, batch.size(), track->GetName());
               TrackWaveformPreview::Diagnostics report;
               if (!TrackWaveformPreview::Generate(*track, resolution, row, followFocus, &report)) {
                  status = report.cancelled ? "cancelled" : "failed";
                  break;
               }
               ++done;
               reused += report.reused;
               built += report.built;
               bytes += report.pcmBytes;
               audio += report.audioSeconds;
               EnsurePreviewNormalization(mProject, *track);
            }
         }
         catch (...) {
            summary("failed with an exception");
            throw;
         }
         summary(status);
         UpdatePreviewStage();
      }, previewAll->GetId());
      menu.AppendSeparator();
      for (const size_t resolution : {64, 256, 1024}) {
         auto *item = menu.AppendRadioItem(wxID_ANY,
            XO("%d samples per bucket").Format(static_cast<int>(resolution)).Translation());
         item->Check(resolution == mPreviewResolution);
         menu.Bind(wxEVT_MENU, [this, resolution](wxCommandEvent &) {
            mPreviewResolution = resolution;
         }, item->GetId());
      }
      menu.AppendSeparator();
      const auto leader = PreviewTrack();
      if (leader) {
         const auto &chain = RealtimeEffectList::Get(*leader);
         using Retention = RealtimeEffectList::Retention;
         const auto configure = [this](int target, Retention mode) {
            auto *track = PreviewTrack();
            if (!track || TrackWaveformPreview::GetProgress(*track))
               return;
            auto &list = RealtimeEffectList::Get(*track);
            if (list.PreviewTarget() == target && list.PreviewRetention() == mode)
               return;
            list.SetPreviewTarget(target);
            list.SetPreviewRetention(mode);
            ProjectHistory::Get(mProject).PushState(
               XO("Changed track preview settings"), XO("Preview settings"));
            UpdatePreviewStage();
         };
         auto *targets = safenew wxMenu;
         const auto addStop = [&](int target, const wxString &name) {
            auto *item = targets->AppendRadioItem(wxID_ANY, name);
            item->Check(chain.PreviewTarget() == target);
            targets->Bind(wxEVT_MENU, [configure, target, mode = chain.PreviewRetention()](wxCommandEvent &) {
               configure(target, mode);
            }, item->GetId());
         };
         addStop(-1, _("End of stack"));
         addStop(0, _("Source only (skip Preview All)"));
         for (size_t i = 0; i < chain.GetStatesCount(); ++i) {
            const auto state = chain.GetStateAt(i);
            const auto *effect = state ? state->GetEffect() : nullptr;
            if (!effect)
               continue;
            auto name = effect->GetName().Translation();
            if (const auto norm = PreviewPeakGain::ReadNormalization(state->GetSettings()))
               name = norm->mode == 2 ? wxString(wxT("LUFS")) : _("Peak");
            addStop(static_cast<int>(i + 1), wxString::Format("%zu. %s", i + 1, name));
         }
         menu.AppendSubMenu(targets, _("Preview through"));
         auto *storage = safenew wxMenu;
         for (const auto &[mode, label] : {
               std::pair{Retention::All, XO("All audio stages")},
               std::pair{Retention::Last, XO("Last audio stage only")},
               std::pair{Retention::Waveforms, XO("Waveforms only")} }) {
            auto *item = storage->AppendRadioItem(wxID_ANY, label.Translation());
            item->Check(chain.PreviewRetention() == mode);
            storage->Bind(wxEVT_MENU, [configure, mode = mode, target = chain.PreviewTarget()](wxCommandEvent &) {
               configure(target, mode);
            }, item->GetId());
         }
         menu.AppendSubMenu(storage, _("Keep after preview"));
      }
      using Color = TrackWaveformPreview::Color;
      auto *colors = safenew wxMenu;
      for (const auto &[color, label] : {
         std::pair{Color::Automatic, XO("Cycle by stage")},
         std::pair{Color::Rose, XO("Rose")},
         std::pair{Color::Gold, XO("Gold")},
         std::pair{Color::Lilac, XO("Lilac")},
         std::pair{Color::Green, XO("Green")},
      }) {
         auto *item = colors->AppendRadioItem(wxID_ANY, label.Translation());
         if (leader)
            item->Check(color == TrackWaveformPreview::GetColor(*leader));
         colors->Bind(wxEVT_MENU, [this, color](wxCommandEvent &) {
            if (auto *track = PreviewTrack()) {
               TrackWaveformPreview::SetColor(*track, color);
               UpdatePreviewStage();
            }
         }, item->GetId());
      }
      menu.AppendSubMenu(colors, XO("Stage indicator color").Translation());
      auto *gain = menu.Append(wxID_ANY, XO("Insert Peak Gain…").Translation());
      const auto *preview = leader ? TrackWaveformPreview::Find(*leader) : nullptr;
      gain->Enable(preview && !preview->IsStale(*leader));
      menu.Bind(wxEVT_MENU, [this](wxCommandEvent &) { InsertPreviewPeakGain(); }, gain->GetId());
      auto *clear = menu.Append(wxID_ANY, XO("Clear Preview").Translation());
      clear->Enable(leader && TrackWaveformPreview::StageCount(*leader));
      menu.Bind(wxEVT_MENU, [this](wxCommandEvent &) {
         const auto current = std::dynamic_pointer_cast<WaveTrack>(mCurrentTrack.lock());
         if (const auto list = current ? current->GetOwner() : nullptr)
            if (auto *selected = static_cast<WaveTrack *>(*list->Find(current.get())))
               TrackWaveformPreview::Clear(*selected);
         UpdatePreviewStage();
      }, clear->GetId());
      mPreviewButton->PopupMenu(&menu);
   });
   mTrackTitle->Bind(wxEVT_CONTEXT_MENU, [this](wxContextMenuEvent &) {
      ShowChainPresetMenu(*mTrackTitle, false);
   });
   auto *EffectList = safenew ThemedWindowWrapper<RealtimeEffectListWindow>(this, wxID_ANY);
   EffectList->SetBackgroundColorIndex(clrMedium);
   mEffectList = EffectList;
   auto *trackStack = safenew wxBoxSizer(wxHORIZONTAL);
   mSourceNormalization = safenew wxPanel(mEffectList, wxID_ANY);
   auto *sourceSizer = new wxBoxSizer(wxVERTICAL);
   const auto addSourceMode = [&](bool loudness, const TranslatableString &name,
         AButton *&button, wxStaticText *&target, wxStaticText *&result) {
      auto *line = new wxBoxSizer(wxHORIZONTAL);
      auto *themedButton = safenew ThemedAButtonWrapper<AButton>(mSourceNormalization);
      button = themedButton;
      themedButton->SetTranslatableLabel(name);
      button->SetToolTip(name);
      themedButton->SetImageIndices(0, bmpEffectOff, bmpEffectOff,
         bmpEffectOn, bmpEffectOn, bmpEffectOff);
      button->SetButtonToggles(true);
      const auto size = theTheme.ImageSize(bmpEffectOff);
      button->SetMinSize(size);
      button->SetMaxSize(size);
      line->Add(button, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 4);
      auto *label = safenew wxStaticText(mSourceNormalization, wxID_ANY, name.Translation());
      label->SetFont(GetFont().Smaller());
      line->Add(label, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 5);
      target = safenew wxStaticText(mSourceNormalization, wxID_ANY, wxEmptyString);
      target->SetFont(GetFont().Smaller());
      target->SetToolTip(XO("Double-click to edit target").Translation());
      line->Add(target, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 6);
      result = safenew wxStaticText(mSourceNormalization, wxID_ANY, wxEmptyString);
      result->SetFont(GetFont().Smaller());
      line->Add(result, 0, wxALIGN_CENTER_VERTICAL);
      sourceSizer->Add(line, 0, wxEXPAND | wxBOTTOM, FromDIP(2));
      button->Bind(wxEVT_BUTTON, [this, loudness](wxCommandEvent &) {
         ChangeSourceNormalization(loudness, false);
      });
      target->Bind(wxEVT_LEFT_DCLICK, [this, loudness](wxMouseEvent &) {
         ChangeSourceNormalization(loudness, true);
      });
   };
   addSourceMode(false, XO("Peak"), mSourcePeak, mSourcePeakTarget, mSourcePeakResult);
   addSourceMode(true, XO("LUFS"), mSourceLoudness, mSourceLoudnessTarget, mSourceLoudnessResult);
   mSourceNormalization->SetSizer(sourceSizer);
   mEffectList->GetSizer()->Prepend(mSourceNormalization, 0, wxEXPAND | wxLEFT | wxBOTTOM, 5);
   mEffectList->ReservePreviewSourceRow();
   mPreviewStage = safenew wxPanel(this, wxID_ANY, wxDefaultPosition, wxDefaultSize,
      wxTAB_TRAVERSAL | wxWANTS_CHARS);
   mPreviewStage->SetMinSize(wxSize(std::max(24, FromDIP(24)), -1));
   mPreviewStage->SetBackgroundStyle(wxBG_STYLE_PAINT);
   mPreviewStage->SetName(XO("Preview stage").Translation());
   trackStack->Add(mPreviewStage, 0, wxEXPAND | wxLEFT, 4);
   trackStack->Add(mEffectList, 1, wxEXPAND);
   vSizer->Add(trackStack, 1, wxEXPAND);

   mPreviewDetails = safenew wxStaticText(this, wxID_ANY, wxEmptyString,
      wxDefaultPosition, wxDefaultSize, wxST_ELLIPSIZE_END | wxST_NO_AUTORESIZE);
   vSizer->Add(mPreviewDetails, 0, wxEXPAND | wxLEFT | wxRIGHT, 6);
   mPreviewStage->Bind(wxEVT_PAINT, [this](wxPaintEvent &) {
      wxAutoBufferedPaintDC dc(mPreviewStage);
      dc.SetBackground(wxBrush(GetBackgroundColour()));
      dc.Clear();
      const auto *track = PreviewTrack();
      const auto stops = PreviewStops();
      if (!track || stops.empty())
         return;
      const int x = mPreviewStage->GetClientSize().x / 2;
      const auto &rows = TrackWaveformPreview::StageRows(*track);
      // Use the same fallback as WaveformView, including a valid prefix.
      const auto selected = TrackWaveformPreview::SelectedStage(*track);
      const auto selectedRow = selected && selected <= rows.size()
         ? rows[selected - 1] + 1
         : TrackWaveformPreview::IsShowingBeforeClipNormalization(*track) ? 0 : sourceGainStop;
      const auto &chain = RealtimeEffectList::Get(*track);
      const auto alias = selected && mBypassedPreviewRow && *mBypassedPreviewRow == selectedRow
         ? chain.GetStateAt(*mBypassedPreviewRow) : nullptr;
      const auto selectedStop = mPreviewDragStop.value_or(
         IsPreviewNormalization(alias) && !alias->IsEnabled() ? selectedRow + 1 : selectedRow);
      const auto progress = TrackWaveformPreview::GetProgress(*track);
      const wxColour gray{134, 134, 134};
      dc.SetPen(wxPen(gray));
      dc.DrawLine(x, stops.front().second, x, stops.back().second);
      for (const auto &[stage, y] : stops) {
         const auto state = stage > 1 && stage != sourceGainStop
            ? chain.GetStateAt(stage - 1) : nullptr;
         const bool bypassed = IsPreviewNormalization(state) && !state->IsEnabled();
         const auto *output = stage && stage != sourceGainStop ? TrackWaveformPreview::FindRow(
            *track, stage - (bypassed ? 2 : 1)) : nullptr;
         const auto color = output && !output->IsStale(*track)
            ? TrackWaveformPreview::StageColor(*track, stage) : gray;
         dc.SetPen(wxPen(color));
         dc.SetBrush(wxBrush(color));
         if (stage && progress && stage - 1 == progress->lastRow) {
            const int radius = 6;
            const double angle = 6.28318530718 * progress->fraction;
            dc.SetBrush(*wxTRANSPARENT_BRUSH);
            dc.SetPen(wxPen(wxColour(100, 170, 255), 2));
            dc.DrawArc(x + radius, y,
               x + static_cast<int>(std::round(radius * std::cos(angle))),
               y - static_cast<int>(std::round(radius * std::sin(angle))), x, y);
         }
         else if (stage == selectedStop) {
            const int width = std::max(9, FromDIP(9));
            const int height = std::max(5, FromDIP(5));
            const wxPoint outline[] {
               {x - width, y}, {x - width / 2, y - height + 1},
               {x, y - height}, {x + width / 2, y - height + 1},
               {x + width, y}, {x + width / 2, y + height - 1},
               {x, y + height}, {x - width / 2, y + height - 1}
            };
            dc.SetBrush(wxBrush(GetBackgroundColour()));
            dc.SetPen(wxPen(wxColour(235, 235, 235)));
            dc.DrawPolygon(8, outline);
            dc.SetBrush(wxBrush(color));
            dc.DrawCircle(x, y, std::max(2, FromDIP(2)));
         }
         else
            dc.DrawCircle(x, y, std::max(3, FromDIP(3)));
      }
   });
   mPreviewStage->Bind(wxEVT_LEFT_DOWN, [this](wxMouseEvent &event) {
      if (const auto *track = PreviewTrack(); track && !TrackWaveformPreview::GetProgress(*track)) {
         mPreviewStage->CaptureMouse();
         SelectPreviewAt(event.GetY());
      }
   });
   mPreviewStage->Bind(wxEVT_MOTION, [this](wxMouseEvent &event) {
      if (mPreviewStage->HasCapture() && event.Dragging())
         SelectPreviewAt(event.GetY());
   });
   mPreviewStage->Bind(wxEVT_LEFT_UP, [this](wxMouseEvent &event) {
      if (mPreviewStage->HasCapture()) {
         mPreviewStage->ReleaseMouse();
         SelectPreviewAt(event.GetY(), true);
      }
   });
   mPreviewStage->Bind(wxEVT_MOUSE_CAPTURE_LOST, [this](wxMouseCaptureLostEvent &) {
      mPreviewDragStop.reset();
      mPreviewStage->Refresh(false);
   });
   mPreviewStage->Bind(wxEVT_KEY_DOWN, [this](wxKeyEvent &event) {
      auto *track = PreviewTrack();
      const auto key = event.GetKeyCode();
      if (!track || (key != WXK_UP && key != WXK_DOWN)) {
         event.Skip();
         return;
      }
      mBypassedPreviewRow.reset();
      const auto current = TrackWaveformPreview::SelectedStage(*track);
      const auto count = TrackWaveformPreview::StageCount(*track);
      if (key == WXK_UP) {
         if (current)
            TrackWaveformPreview::SelectStage(*track, current - 1);
         else
            TrackWaveformPreview::ShowBeforeClipNormalization(*track);
      }
      else if (TrackWaveformPreview::IsShowingBeforeClipNormalization(*track))
         TrackWaveformPreview::SelectStage(*track, 0);
      else if (current < count)
         TrackWaveformPreview::SelectStage(*track, current + 1);
      UpdatePreviewStage();
   });
   Bind(wxEVT_TIMER, [this](wxTimerEvent &) {
      if (IsShownOnScreen())
         UpdatePreviewStage();
   }, mPreviewTimer.GetId());
   mPreviewTimer.Start(250);
   UpdatePreviewStage();

   vSizer->Add(safenew wxStaticLine(this), 0, wxEXPAND | wxLEFT | wxRIGHT, 6);

   auto *masterTitle = addStackHeader(XO("Master effects power"), XO("Master"), mMasterPower);
   masterTitle->Bind(wxEVT_CONTEXT_MENU, [this, masterTitle](wxContextMenuEvent &) {
      ShowChainPresetMenu(*masterTitle, true);
   });
   auto *MasterList = safenew ThemedWindowWrapper<RealtimeEffectListWindow>(this, wxID_ANY);
   MasterList->SetBackgroundColorIndex(clrMedium);
   mMasterList = MasterList;
   vSizer->Add(mMasterList, 0, wxEXPAND);
   mHeader = header;
   mMasterList->SetMaster(mProject);
   mTrackPower->Disable();
   mMasterPower->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
      mMasterList->EnableEffects(mMasterPower->IsDown());
      SavePowerSettings();
   });
   mTrackPower->Bind(wxEVT_BUTTON, [this](wxCommandEvent&) {
      mEffectList->EnableEffects(mTrackPower->IsDown());
      SavePowerSettings();
   });
   UpdatePowerButtons();

   SetSizerAndFit(vSizer.release());

   Bind(wxEVT_SIZE, [this](wxSizeEvent &event) {
      event.Skip();

      // Keep the track stack usable when a long master stack needs to scroll.
      const int contentHeight = mMasterList->GetSizer()->CalcMin().y;
      const int height = std::min(contentHeight, GetClientSize().y / 2);
      if (mMasterList->GetMinSize().y != height)
         mMasterList->SetMinSize(wxSize(-1, height));
      Layout();
   });

   Bind(wxEVT_CHAR_HOOK, &RealtimeEffectPanel::OnCharHook, this);
   mTrackListChanged = TrackList::Get(mProject).Subscribe([this](const TrackListEvent& evt) {
         auto track = evt.mpTrack.lock();
         auto waveTrack = std::dynamic_pointer_cast<WaveTrack>(track);

         if (waveTrack == nullptr)
            return;
         
         switch (evt.mType)
         {
         case TrackListEvent::TRACK_DATA_CHANGE:
            if (mCurrentTrack.lock() == waveTrack)
               mTrackTitle->SetLabel(track->GetName());
            UpdateRealtimeEffectUIData(*waveTrack);
            break;
         case TrackListEvent::DELETION:
            if (evt.mExtra == 0)
               mPotentiallyRemovedTracks.push_back(waveTrack);
            break;
         case TrackListEvent::ADDITION:
            // Addition can be fired as a part of "replace" event.
            // Calling UpdateRealtimeEffectUIData is mostly no-op,
            // it will just create a new State and Access for it.
            UpdateRealtimeEffectUIData(*waveTrack);
            break;
         default:
            break;
         }
   });

   mUndoSubscription = UndoManager::Get(mProject).Subscribe(
      [this](UndoRedoMessage message)
      {
         if (
            message.type == UndoRedoMessage::Type::Purge ||
            message.type == UndoRedoMessage::Type::BeginPurge ||
            message.type == UndoRedoMessage::Type::EndPurge)
            return;

         auto& trackList = TrackList::Get(mProject);

         // Realtime effect UI is only updated on Undo or Redo
         auto waveTracks = trackList.Any<WaveTrack>();
         
         if (
            message.type == UndoRedoMessage::Type::UndoOrRedo ||
            message.type == UndoRedoMessage::Type::Reset)
         {
            UpdatePowerButtons();
            for (auto waveTrack : waveTracks)
               UpdateRealtimeEffectUIData(*waveTrack);
         }

         // But mPotentiallyRemovedTracks processing happens as fast as possible.
         // This event is fired right after the track is deleted, so we do not
         // hold the strong reference to the track much longer than need.
         if (mPotentiallyRemovedTracks.empty())
            return;

         // Collect RealtimeEffectUIs that are currently shown
         // for the potentially removed tracks
         std::vector<RealtimeEffectStateUI*> shownUIs;
         
         for (auto track : mPotentiallyRemovedTracks)
         {
            // By construction, track cannot be null
            assert(track != nullptr);

            VisitRealtimeEffectStateUIs(
               *track,
               [&shownUIs](auto& ui)
               {
                  if (ui.IsShown())
                     shownUIs.push_back(&ui);
               });
         }

         // For every UI shown - check if the corresponding state
         // is reachable from the current track list.
         for (auto effectUI : shownUIs)
         {
            bool reachable = false;
            
            for (auto track : waveTracks)
            {               
               VisitRealtimeEffectStateUIs(
                  *track,
                  [effectUI, &reachable](auto& ui)
                  {
                     if (effectUI == &ui)
                        reachable = true;
                  });

               if (reachable)
                  break;
            }

            if (!reachable)
               // Don't need to autosave for an unreachable state
               effectUI->Hide();
         }

         mPotentiallyRemovedTracks.clear();
      });

   mFocusChangeSubscription = TrackFocus::Get(project)
      .Subscribe([this](const TrackFocusChangeMessage& msg) {
         if (IsShown())
         {
            auto& trackFocus = TrackFocus::Get(mProject);
            auto *focused = trackFocus.Get();
            if (focused && focused == TrackPanel::Get(mProject).GetLabelLane())
               return;
            ShowPanel(dynamic_cast<SampleTrack *>(focused), false);
         }
      });

   Bind(wxEVT_CLOSE_WINDOW, [this](wxCloseEvent&) {
      HidePanel(); });
}

RealtimeEffectPanel::~RealtimeEffectPanel()
{
}

void RealtimeEffectPanel::ShowPanel(SampleTrack* track, bool focus)
{
   wxWindowUpdateLocker freeze(this);
   if (track)
      SetTrack(track->SharedPointer<SampleTrack>());
   else
      ResetTrack();
   ShowPanelWindow(focus);
}

void RealtimeEffectPanel::ShowMaster(bool focus)
{
   ShowPanel(dynamic_cast<SampleTrack *>(TrackFocus::Get(mProject).Get()), false);
   if (focus)
      mMasterPower->SetFocus();
}

void RealtimeEffectPanel::ShowPanelWindow(bool focus)
{
   auto &projectWindow = ProjectWindow::Get(mProject);
   const auto pContainerWindow = projectWindow.GetContainerWindow();
   if (pContainerWindow->GetWindow1() != this)
   {
      //Restore previous effects window size
      pContainerWindow->SplitVertically(
         this,
         projectWindow.GetTrackListWindow(),
         this->GetSize().GetWidth());
   }
   if(focus)
      SetFocus();
   projectWindow.Layout();
}

void RealtimeEffectPanel::HidePanel()
{
   wxWindowUpdateLocker freeze(this);

   auto &projectWindow = ProjectWindow::Get(mProject);
   const auto pContainerWindow = projectWindow.GetContainerWindow();
   const auto pTrackListWindow = projectWindow.GetTrackListWindow();
   if (pContainerWindow->GetWindow2() == nullptr)
      //only effects panel is present, restore split positions before removing effects panel
      //Workaround: ::Replace and ::Initialize do not work here...
      pContainerWindow->SplitVertically(this, pTrackListWindow);

   pContainerWindow->Unsplit(this);
   pTrackListWindow->SetFocus();
   projectWindow.Layout();
}

void RealtimeEffectPanel::SetTrack(const std::shared_ptr<SampleTrack>& track)
{

   //Avoid creation-on-demand of a useless, empty list in case the track is of non-wave type.
   if(track && dynamic_cast<WaveTrack*>(&*track) != nullptr)
   {
      mTrackTitle->SetLabel(track->GetName());
      mTrackPower->Enable();
      mPreviewButton->Enable();
      mEffectList->SetTrack(mProject, track);
      mBypassedPreviewRow.reset();
      mCurrentTrack = track;
      UpdatePreviewStage();
      UpdatePowerButtons();
      //i18n-hint: argument - track name
      mHeader->SetName(wxString::Format(_("Realtime effects for %s"), track->GetName()));
   }
   else
      ResetTrack();
}

void RealtimeEffectPanel::ResetTrack()
{
   mTrackTitle->SetLabel(wxEmptyString);
   mPreviewButton->Disable();
   mTrackPower->Disable();
   mTrackPower->PopUp();
   mEffectList->ResetTrack();
   mBypassedPreviewRow.reset();
   mCurrentTrack.reset();
   UpdatePreviewStage();
   mHeader->SetName(wxEmptyString);
}

WaveTrack *RealtimeEffectPanel::PreviewTrack() const
{
   const auto track = std::dynamic_pointer_cast<WaveTrack>(mCurrentTrack.lock());
   const auto owner = track ? track->GetOwner() : nullptr;
   return owner ? static_cast<WaveTrack *>(*owner->Find(track.get())) : nullptr;
}

void RealtimeEffectPanel::ChangeSourceNormalization(bool loudness, bool editTarget)
{
   auto *track = PreviewTrack();
   if (!track || ProjectAudioIO::Get(mProject).IsAudioActive() ||
       TrackWaveformPreview::GetProgress(*track)) {
      UpdatePreviewStage();
      return;
   }
   auto keepAlive = track->SharedPointer<WaveTrack>();
   const auto current = ReadSourceNormalization(*track);
   const bool active = current.target && current.target->first == loudness;
   const auto key = SourceNormalizationKey(loudness);
   auto target = active ? current.target->second : gPrefs->ReadDouble(key, loudness ? -22.0 : -0.02);
   if (editTarget) {
      wxTextEntryDialog dialog(this,
         (loudness ? XO("Target loudness (LUFS)") : XO("Target peak (dBFS)")).Translation(),
         XO("Source Normalization").Translation(), Internat::ToDisplayString(target, 2));
      if (dialog.ShowModal() != wxID_OK ||
          !Internat::CompatibleToDouble(dialog.GetValue(), &target) ||
          !std::isfinite(target) || target < -145.0 || target > 0.0) {
         UpdatePreviewStage();
         return;
      }
      gPrefs->Write(key, target);
      gPrefs->Flush();
   }

   auto &modes = mProject.Get<SourceGains>(sourceGainsKey).modes;
   // Save the outgoing setting even if it came from a reopened project.
   // Never treat a mixed set of per-clip gains as a whole-track result.
   if (current.target && !current.mixedGain && (!editTarget || active) &&
       !modes.count({track->GetId(), current.target->first}))
      modes[{track->GetId(), current.target->first}].Capture(
         *track, current.target->first, current.target->second);

   if (active && !editTarget) {
      for (const auto &interval : track->Intervals())
         for (size_t channel = 0; channel < track->NChannels(); ++channel)
            if (const auto clip = interval->GetClip(channel))
               clip->SetClipGain(clip->GainBeforeClipNormalization());
      ProjectHistory::Get(mProject).PushState(
         XO("Disabled source clip normalization"), XO("Clip Gain"));
   }
   else if (!editTarget || active) {
      const auto saved = modes.find({track->GetId(), loudness});
      if ((!editTarget && !current.mixedGain &&
           saved != modes.end() && saved->second.Restore(*track, loudness, target)) ||
          ApplyImportMeasurement(*track, loudness, target)) {
         ProjectHistory::Get(mProject).PushState(XO("Normalized clip gain"), XO("Clip Gain"));
         TrackPanel::Get(mProject).Refresh(false);
      }
      else {
         NormalizeTrackClips(mProject, *track, loudness, target);
         if (track->GetOwner()) {
            const auto measured = ReadSourceNormalization(*track);
            if (measured.target && !measured.mixedGain &&
                *measured.target == std::make_pair(loudness, target))
               modes[{track->GetId(), loudness}].Capture(*track, loudness, target);
         }
      }
   }

   if (track->GetOwner() && (!editTarget || active))
      TrackWaveformPreview::SelectStage(*track, 0);
   UpdatePreviewStage();
}

void RealtimeEffectPanel::UpdatePreviewStage()
{
   auto *track = PreviewTrack();
   const auto state = track ? ReadSourceNormalization(*track) : SourceNormalization{};
   const bool canEdit = track && track->GetNumClips() > 0 &&
      !ProjectAudioIO::Get(mProject).IsAudioActive() && !TrackWaveformPreview::GetProgress(*track);
   bool sourceLayoutChanged = false;
   const auto updateLabel = [&](wxStaticText &control, const wxString &text) {
      if (control.GetLabel() != text) {
         control.SetLabel(text);
         sourceLayoutChanged = true;
      }
   };
   const auto updateSourceMode = [&](bool loudness, AButton &button,
         wxStaticText &target, wxStaticText &result) {
      const bool active = state.target && state.target->first == loudness;
      if (button.IsDown() != active)
         active ? button.PushDown() : button.PopUp();
      if (button.IsEnabled() != canEdit)
         button.SetEnabled(canEdit);
      const auto db = active ? state.target->second :
         gPrefs->ReadDouble(SourceNormalizationKey(loudness), loudness ? -22.0 : -0.02);
      updateLabel(target, wxString::Format(loudness ? wxT("%.1f") : wxT("%.2f"), db));
      wxString gain;
      if (active)
         gain = state.mixedGain ? XO("(varies by clip)").Translation()
            : wxString::Format(wxT("(%+.2f dB)"), state.gainDb);
      else if (state.mixed && !loudness)
         gain = XO("(mixed)").Translation();
      updateLabel(result, gain);
   };
   updateSourceMode(false, *mSourcePeak, *mSourcePeakTarget, *mSourcePeakResult);
   updateSourceMode(true, *mSourceLoudness, *mSourceLoudnessTarget, *mSourceLoudnessResult);
   if (sourceLayoutChanged)
      mSourceNormalization->Layout();
   wxString label;
   if (const auto *preview = track ? TrackWaveformPreview::Find(*track) : nullptr;
       preview && !preview->sourceInverted) {
      const auto &selection = ViewInfo::Get(mProject).selectedRegion;
      const bool ranged = selection.t0() < selection.t1();
      const auto peak = ranged ? preview->AbsolutePeak(selection.t0(), selection.t1())
                               : preview->AbsolutePeak();
      if (peak > 0 && std::isfinite(peak))
         label = (ranged ? XO("≈ %.2f dBFS selection peak") : XO("%.2f dBFS peak"))
            .Format(20.0 * std::log10(peak)).Translation();
      else if (peak == 0)
         label = XO("−∞ dBFS peak").Translation();
      if (!ranged && preview->loudness > 0 && std::isfinite(preview->loudness) &&
          !preview->IsStale(*track)) {
         const auto state = RealtimeEffectList::Get(*track).GetStateAt(preview->row);
         const auto measured = 10.0 * std::log10(preview->loudness);
         label += (IsPreviewNormalization(state) ? XO(" · ≈ %.1f LUFS") : XO(" · %.1f LUFS"))
            .Format(measured).Translation();
      }
   }
   if (mPreviewDetails->GetLabel() != label)
      mPreviewDetails->SetLabel(label);
   mEffectList->RefreshPreviewGainLabels();
   const auto progress = track ? TrackWaveformPreview::GetProgress(*track) : std::nullopt;
   mEffectList->ShowPreviewProgress(progress);
   wxString tooltip;
   if (progress)
      tooltip = progress->etaSeconds >= 0
         ? XO("Preview ETA %d:%02d").Format(progress->etaSeconds / 60,
            progress->etaSeconds % 60).Translation()
         : XO("Generating Preview").Translation();
   if (mPreviewStage->GetToolTipText() != tooltip)
      mPreviewStage->SetToolTip(tooltip);
   mPreviewStage->Refresh(false);
}

void RealtimeEffectPanel::InsertPreviewPeakGain()
{
   auto *track = PreviewTrack();
   const auto *preview = track ? TrackWaveformPreview::Find(*track) : nullptr;
   if (!preview || preview->IsStale(*track))
      return;

   const auto &selection = ViewInfo::Get(mProject).selectedRegion;
   const auto peak = selection.t0() < selection.t1()
      ? preview->AbsolutePeak(selection.t0(), selection.t1())
      : preview->AbsolutePeak();
   if (!(peak > 0) || !std::isfinite(peak)) {
      BasicUI::ShowMessageBox(XO("The preview has no measurable peak in this range."));
      return;
   }
   const auto gain = -0.02 - 20.0 * std::log10(peak);
   if (std::abs(gain) > 300.0) {
      BasicUI::ShowMessageBox(XO("The calculated gain is outside the supported range."));
      return;
   }

   const auto stage = TrackWaveformPreview::SelectedStage(*track);
   const auto &rows = TrackWaveformPreview::StageRows(*track);
   if (stage == 0 || stage > rows.size())
      return;
   auto position = rows[stage - 1] + 1;
   const auto &id = EffectManager::Get().GetEffectByIdentifier(CommandID{wxT("PreviewPeakGain")});
   if (id.empty())
      return;
   auto &chain = RealtimeEffectList::Get(*track);
   if (IsPreviewNormalization(chain.GetStateAt(position)))
      ++position;
   const auto appended = chain.GetStatesCount();
   if (auto state = AudioIO::Get()->AddState(mProject, track, id)) {
      // A gain calculated from a quiet selection can clip louder passages.
      // Let the user turn it on once they have checked the value.
      PreviewPeakGain::InitializeBypassed(*state->GetAccess(), gain);
      if (position < appended)
         chain.MoveEffect(appended, position);
      mEffectList->RefreshPreviewGainLabel(position);
      ProjectHistory::Get(mProject).PushState(
         XO("Inserted preview peak gain"), XO("Preview Peak Gain"));
      UpdatePreviewStage();
   }
}

std::vector<std::pair<size_t, int>> RealtimeEffectPanel::PreviewStops() const
{
   const auto *track = PreviewTrack();
   if (!track)
      return {};
   std::vector<std::pair<size_t, int>> stops{{0, mEffectList->PreviewSourceY(*mPreviewStage)}};
   stops.emplace_back(sourceGainStop,
      mPreviewStage->ScreenToClient(mSourceNormalization->ClientToScreen(
         wxPoint{0, mSourceNormalization->GetClientSize().y / 2})).y);
   const auto available = TrackWaveformPreview::AvailableRows(*track);
   const auto &chain = RealtimeEffectList::Get(*track);
   for (size_t row = 0; row < mEffectList->EffectRowCount(); ++row) {
      const auto state = chain.GetStateAt(row);
      const bool bypassedNormalization = row > 0 && IsPreviewNormalization(state) &&
         chain.IsStageEnabled(row - 1) && !state->IsEnabled() &&
         TrackWaveformPreview::FindRow(*track, row - 1);
      if (bypassedNormalization || std::binary_search(available.begin(), available.end(), row))
         stops.emplace_back(row + 1, mEffectList->PreviewRowY(*mPreviewStage, row));
   }
   return stops;
}

void RealtimeEffectPanel::SelectPreviewAt(int y, bool renderMissing)
{
   auto *track = PreviewTrack();
   if (!track)
      return;
   const auto stops = PreviewStops();
   const auto nearest = std::min_element(stops.begin(), stops.end(),
      [y](const auto &a, const auto &b) { return std::abs(a.second - y) < std::abs(b.second - y); });
   if (nearest == stops.end())
      return;
   const auto stop = nearest->first;
   if (renderMissing)
      mPreviewDragStop.reset();
   else
      mPreviewDragStop = stop;

   mBypassedPreviewRow.reset();
   if (stop == 0)
      TrackWaveformPreview::ShowBeforeClipNormalization(*track);
   else if (stop == sourceGainStop)
      TrackWaveformPreview::SelectStage(*track, 0);
   else {
      const auto selectedRow = stop - 1;
      const auto state = RealtimeEffectList::Get(*track).GetStateAt(selectedRow);
      const bool normalization = selectedRow > 0 && IsPreviewNormalization(state);
      if (normalization && state->IsEnabled())
         TrackWaveformPreview::RefreshNormalizationStage(*track, selectedRow);
      // Refresh can disable a now-unity gain. Select its parent in that case.
      const bool bypassed = normalization && !state->IsEnabled();
      const auto row = bypassed ? selectedRow - 1 : selectedRow;
      if (bypassed)
         mBypassedPreviewRow = selectedRow;
      const auto &rows = TrackWaveformPreview::StageRows(*track);
      const auto cached = std::find(rows.begin(), rows.end(), row);
      const auto *output = TrackWaveformPreview::FindRow(*track, row);
      if (cached != rows.end() && output && !output->IsStale(*track)) {
         const auto stage = static_cast<size_t>(cached - rows.begin()) + 1;
         // Pin an explicit click even if the selected row is currently
         // visible only as a fallback from a stale downstream stage.
         if (renderMissing || stage != TrackWaveformPreview::SelectedStage(*track))
            TrackWaveformPreview::SelectStage(*track, stage);
      }
      else if (renderMissing) {
         const auto keepAlive = track->SharedPointer<WaveTrack>();
         if (TrackWaveformPreview::Generate(*keepAlive, mPreviewResolution, row))
            EnsurePreviewNormalization(mProject, *keepAlive);
      }
   }
   UpdatePreviewStage();
   TrackPanel::Get(mProject).Update();
   mPreviewStage->Update();
}

void RealtimeEffectPanel::SavePowerSettings()
{
   ProjectHistory::Get(mProject).ModifyState(false);
   UndoManager::Get(mProject).MarkUnsaved();
}

void RealtimeEffectPanel::UpdatePowerButtons()
{
   const auto &master = RealtimeEffectList::Get(mProject);
   master.AreProjectEffectsEnabled() ? mToggleEffects->PushDown() : mToggleEffects->PopUp();
   master.IsActive() ? mMasterPower->PushDown() : mMasterPower->PopUp();
   const auto track = mCurrentTrack.lock();
   track && RealtimeEffectList::Get(*track).IsActive()
      ? mTrackPower->PushDown() : mTrackPower->PopUp();
}

void RealtimeEffectPanel::SetFocus()
{
   mHeader->SetFocus();
}

void RealtimeEffectPanel::OnCharHook(wxKeyEvent& evt)
{
   if(evt.GetKeyCode() == WXK_ESCAPE && IsShown() && IsDescendant(FindFocus()))
      Close();
   else
      evt.Skip();
}

void RealtimeEffectPanel::ShowChainPresetMenu(wxWindow &anchor, bool master)
{
   const auto track = mCurrentTrack.lock();
   if (!master && !track)
      return;

   auto &chain = master ? RealtimeEffectList::Get(mProject) : RealtimeEffectList::Get(*track);
   // Session-local snapshots survive closing the source project. Keep the
   // two stack types separate, just like the track and master preset menus.
   static std::optional<wxString> trackCopy, masterCopy;
   static TrackId copiedTrack;
   auto &clipboard = master ? masterCopy : trackCopy;
   auto presets = ReadChainPresets(master);
   const auto current = CaptureChain(chain);
   wxMenu menu;
   const bool canReplace = CanReplaceChain(mProject);
   auto *none = menu.Append(wxID_ANY, _("None"));
   none->Enable(canReplace && chain.GetStatesCount() != 0);
   int chosen = wxID_NONE;
   menu.Bind(wxEVT_MENU, [&](wxCommandEvent &event) { chosen = event.GetId(); });

   std::vector<int> ids;
   for (const auto &preset : presets) {
      const bool applied = preset.id == chain.GetPresetId();
      auto label = applied ? wxString(wxT("●  ")) + preset.name : preset.name;
      if (applied && (!current || ChainContents(*current) != ChainContents(preset.xml)))
         label += wxT("*");
      label.Replace("&", "&&");
      auto *item = menu.Append(wxID_ANY, label);
      item->Enable(canReplace);
      ids.push_back(item->GetId());
   }
   menu.AppendSeparator();
   auto *copy = menu.Append(wxID_ANY, _("Copy Stack"));
   copy->Enable(current.has_value() && chain.GetStatesCount() != 0);
   auto *paste = menu.Append(wxID_ANY, _("Paste Stack"));
   paste->Enable(canReplace && clipboard.has_value());
   menu.AppendSeparator();
   auto *save = menu.Append(wxID_ANY, _("Save Preset…"));
   save->Enable(chain.GetStatesCount() != 0);
   auto *manage = menu.Append(wxID_ANY, _("Manage Presets…"));
   anchor.PopupMenu(&menu, anchor.GetClientRect().GetBottomLeft());

   if (!master && !TrackList::Get(mProject).Lock<SampleTrack>(
          std::weak_ptr<SampleTrack>{track}))
      return;

   if (chosen == copy->GetId()) {
      if (current && chain.GetStatesCount()) {
         clipboard = *current;
         if (!master)
            copiedTrack = track->GetId();
      }
      return;
   }
   if (chosen == manage->GetId()) {
      ManageChainPresets(*this, master);
      return;
   }
   if (chosen == save->GetId()) {
      SaveChainPreset(*this, mProject, master, chain, std::move(presets));
      return;
   }
   if (!CanReplaceChain(mProject))
      return;

   const bool pasting = chosen == paste->GetId();
   const bool otherTrack = pasting && !master && copiedTrack != track->GetId();
   RealtimeEffectList replacement;
   TranslatableString description;
   if (chosen == none->GetId()) {
      if (chain.GetStatesCount() == 0)
         return;
      description = XO("Cleared realtime effects");
   }
   else {
      const ChainPreset *preset = nullptr;
      if (pasting) {
         if (!clipboard || (!otherTrack && current && ChainContents(*current) == ChainContents(*clipboard)))
            return;
      }
      else {
         const auto item = std::find(ids.begin(), ids.end(), chosen);
         if (item == ids.end())
            return;
         preset = &presets[std::distance(ids.begin(), item)];
      }
      const auto &xml = pasting ? *clipboard : preset->xml;
      XMLFileReader reader;
      bool valid = reader.ParseString(&replacement, xml) &&
         replacement.GetStatesCount() != 0;
      for (size_t index = 0; valid && index < replacement.GetStatesCount(); ++index) {
         const auto state = replacement.GetStateAt(index);
         valid = state && state->GetEffect();
         if (valid && otherTrack && RealtimeNoiseReduction::IsNoiseReduction(state->GetSettings())) {
            auto settings = state->GetSettings();
            RealtimeNoiseReduction::ClearProfile(settings);
            state->RestoreSettings(std::move(settings));
         }
         if (valid && pasting && !master && IsPreviewNormalization(state)) {
            // Keep the target and enable flag. Preview measures the new
            // track before applying any source-dependent amplification.
            auto settings = state->GetSettings();
            PreviewPeakGain::SetGain(settings, 0.0);
            state->RestoreSettings(std::move(settings));
         }
      }
      if (!valid) {
         wxMessageBox(pasting
            ? _("This stack could not be pasted. Check that its effects are installed.")
            : _("This preset could not be loaded. Check that its effects are installed."),
            _("Realtime Effect Presets"), wxOK | wxICON_WARNING, this);
         return;
      }
      if (pasting) {
         replacement.SetPresetId({});
         description = XO("Pasted realtime effect stack");
      }
      else {
         replacement.SetPresetId(preset->id);
         description = XO("Applied realtime effect preset %s").Format(preset->name);
      }
   }

   chain.Visit([](RealtimeEffectState &state, bool) {
      RealtimeEffectStateUI::Get(state).Hide();
   });
   chain.ReplaceInactiveChain(replacement);
   if (!master) {
      UpdateRealtimeEffectUIData(*track);
      TrackPanel::Get(mProject).RefreshTrack(track.get());
   }
   ProjectHistory::Get(mProject).PushState(description,
      pasting ? XO("Paste Stack") : XO("Realtime Effect Preset"));
}

void RealtimeEffectPanel::ManageFavorites(wxWindow &parent)
{
   auto favorites = ReadFavorites();
   wxDialog dialog(&parent, wxID_ANY, _("Manage Favorites"));
   auto *layout = safenew wxBoxSizer(wxVERTICAL);
   auto *list = safenew wxListBox(&dialog, wxID_ANY, wxDefaultPosition, wxSize(360, 200));
   list->SetName(_("Favorite realtime effects"));
   layout->Add(list, 1, wxEXPAND | wxALL, 8);

   auto *actions = safenew wxBoxSizer(wxHORIZONTAL);
   auto *up = safenew wxButton(&dialog, wxID_ANY, _("Move Up"));
   auto *down = safenew wxButton(&dialog, wxID_ANY, _("Move Down"));
   auto *remove = safenew wxButton(&dialog, wxID_ANY, _("Remove"));
   actions->Add(up, 0, wxRIGHT, 4);
   actions->Add(down, 0, wxRIGHT, 4);
   actions->Add(remove);
   layout->Add(actions, 0, wxLEFT | wxRIGHT | wxBOTTOM, 8);
   layout->Add(dialog.CreateStdDialogButtonSizer(wxOK | wxCANCEL), 0, wxEXPAND | wxALL, 8);

   const auto updateButtons = [&] {
      const auto row = list->GetSelection();
      up->Enable(row > 0);
      down->Enable(row != wxNOT_FOUND && static_cast<size_t>(row + 1) < favorites.size());
      remove->Enable(row != wxNOT_FOUND);
   };
   const auto populate = [&](int row) {
      wxArrayString names;
      for (const auto &id : favorites) {
         const auto *plugin = PluginManager::Get().GetPlugin(id);
         names.Add(plugin ? plugin->GetSymbol().Msgid().Translation()
                          : XO("Unavailable: %s").Format(id).Translation());
      }
      list->Set(names);
      if (row >= 0 && static_cast<size_t>(row) < favorites.size())
         list->SetSelection(row);
      updateButtons();
   };
   const auto move = [&](int offset) {
      const auto row = list->GetSelection();
      const auto target = row + offset;
      if (row != wxNOT_FOUND && target >= 0 && static_cast<size_t>(target) < favorites.size()) {
         std::swap(favorites[row], favorites[target]);
         populate(target);
      }
   };
   up->Bind(wxEVT_BUTTON, [&](wxCommandEvent &) { move(-1); });
   down->Bind(wxEVT_BUTTON, [&](wxCommandEvent &) { move(1); });
   remove->Bind(wxEVT_BUTTON, [&](wxCommandEvent &) {
      const auto row = list->GetSelection();
      if (row != wxNOT_FOUND) {
         favorites.RemoveAt(row);
         populate(std::min(row, static_cast<int>(favorites.size()) - 1));
      }
   });
   list->Bind(wxEVT_LISTBOX, [&](wxCommandEvent &) { updateButtons(); });
   populate(0);
   dialog.SetSizerAndFit(layout);
   dialog.CentreOnParent();
   if (dialog.ShowModal() == wxID_OK)
      SaveFavorites(favorites);
}
