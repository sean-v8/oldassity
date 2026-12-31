/**********************************************************************

  Audacity: A Digital Audio Editor

  ExportAudioDialog.cpp
 
  Dominic Mazzoni

  Vitaly Sverchinsky split from ExportMultiple.cpp and ExportAudioDialog.cpp

**********************************************************************/

#include "ExportAudioDialog.h"
#include "OldassityLogger.h"
#include "FileNames.h"

#include <cmath>
#include <map>
#include <numeric>

#include "../BatchCommands.h"
#include "../effects/EffectManager.h"
#include "BasicUI.h"
#include "EffectAutomationParameters.h"
#include "Effect.h"
#include "ExportPluginHelpers.h"
#include "AudacityException.h"
#include "LinkedWav.h"
#include "ProjectHistory.h"
#include "ProjectTimeSignature.h"
#include "../ProjectWindow.h"
#include "PluginManager.h"
#include "ProjectFileIO.h"
#include "../TrackWaveformPreview.h"
#include "TimeTrack.h"
#include "MixAndRender.h"
#include <wx/utils.h>
#include "ProjectRate.h"

#include "Export.h"
#include "ExportUtils.h"
#include "ProjectSettings.h"
#include "WaveTrack.h"
#include "WaveClip.h"
#include "LabelTrack.h"
#include "Mix.h"
#include "Prefs.h"
#include "ViewInfo.h"
#include "Project.h"
#include "SelectionState.h"

#include <chrono>
#include <wx/log.h>
#include <wx/checkbox.h>
#include <wx/choice.h>
#include <wx/textctrl.h>
#include <wx/button.h>
#include <wx/radiobut.h>
#include <wx/stattext.h>
#include <wx/event.h>

#include "ShuttleGui.h"
#include "OldassityMessageBox.h"
#include "Theme.h"
#include "HelpSystem.h"
#include "TagsEditor.h"
#include "ExportFilePanel.h"
#include "ExportProgressUI.h"
#include "ImportExport.h"
#include "WindowAccessible.h"

#if wxUSE_ACCESSIBILITY
#include "WindowAccessible.h"
#endif

namespace
{

ChoiceSetting ExportAudioExportRange { L"/ExportAudioDialog/ExportRange",
   {
      { "project", XO("Entire &Project") },
      { "split", XO("M&ultiple Files") },
      { "selection", XO("Curren&t selection") }
      
   },
   0, //project
};

ChoiceSetting ExportAudioSplitMode { L"/ExportAudioDialog/SplitMode",
   {
      { "tracks", XO("Tracks") },
      { "labels", XO("Labels") }
   },
   0
};

ChoiceSetting ExportAudioSplitNamePolicy { L"/ExportAudioDialog/SplitNamePolicy",
   {
      { "name", XO("Using Label/Track Name") },//->"label_track"
      { "num_and_name", XO("Numbering before Label/Track Name") },//->"number_before"
      { "num_and_prefix", XO("Numbering after File name prefix") }//->"number_after"
   },
   0
};

BoolSetting ExportAudioIncludeAudioBeforeFirstLabel { L"/ExportAudioDialog/IncludeAudioBeforeFirstLabel", false };

BoolSetting ExportAudioOverwriteExisting { L"/ExportAudioDialog/OverwriteExisting", false };

BoolSetting ExportAudioSkipSilenceAtBeginning { L"/ExportAudioDialog/SkipSilenceAtBeginning", false };

StringSetting ExportAudioDefaultFormat{ L"/ExportAudioDialog/Format", L"WAV" };

StringSetting ExportAudioDefaultPath{ L"ExportAudioDialog/DefaultPath", L"" };

enum {
   ExportFilePanelID = 10000,//to avoid IDs collision with ExportFilePanel items

   ExportRangeProjectID,
   ExportRangeSelectionID,
   ExportRangeSplitID,

   TrimBlankSpaceBeforeFirstClipID,

   ExportModeTracksID,
   ExportModeLabelsID,

   IncludeAudioBeforeFirstLabelID,

   ExportSplitNamePolicyTrackNameID,
   ExportSplitNamePolicyNumberingBeforeNameID,
   ExportSplitNamePolicyNumberingAfterPrefixID,

   FileNamePrefixID,

   OverwriteExistingFilesID,
   
   EditMetadataID,
};

}

BEGIN_EVENT_TABLE(ExportAudioDialog, wxDialogWrapper)
   EVT_COMMAND(ExportFilePanelID, AUDACITY_EXPORT_FORMAT_CHANGE_EVENT, ExportAudioDialog::OnFormatChange)

   EVT_RADIOBUTTON(ExportRangeProjectID, ExportAudioDialog::OnExportRangeChange)
   EVT_RADIOBUTTON(ExportRangeSelectionID, ExportAudioDialog::OnExportRangeChange)
   EVT_RADIOBUTTON(ExportRangeSplitID, ExportAudioDialog::OnExportRangeChange)

   EVT_RADIOBUTTON(ExportModeTracksID, ExportAudioDialog::OnSplitModeChange)
   EVT_RADIOBUTTON(ExportModeLabelsID, ExportAudioDialog::OnSplitModeChange)

   EVT_RADIOBUTTON(ExportSplitNamePolicyTrackNameID, ExportAudioDialog::OnSplitNamePolicyChange)
   EVT_RADIOBUTTON(ExportSplitNamePolicyNumberingBeforeNameID, ExportAudioDialog::OnSplitNamePolicyChange)
   EVT_RADIOBUTTON(ExportSplitNamePolicyNumberingAfterPrefixID, ExportAudioDialog::OnSplitNamePolicyChange)

   EVT_CHECKBOX(TrimBlankSpaceBeforeFirstClipID, ExportAudioDialog::OnTrimBlankSpaceBeforeFirstClip)
   EVT_CHECKBOX(IncludeAudioBeforeFirstLabelID, ExportAudioDialog::OnIncludeAudioBeforeFirstLabelChange)

   EVT_TEXT(FileNamePrefixID, ExportAudioDialog::OnFileNamePrefixChange)

   EVT_BUTTON(EditMetadataID, ExportAudioDialog::OnEditMetadata)
   EVT_BUTTON(wxID_HELP, ExportAudioDialog::OnHelp)

   EVT_BUTTON(wxID_OK, ExportAudioDialog::OnExport)
END_EVENT_TABLE()

ExportAudioDialog::ExportAudioDialog(wxWindow* parent,
                                     AudacityProject& project,
                                     const wxString& defaultName,
                                     const wxString& defaultFormat)
   : wxDialogWrapper(parent, wxID_ANY, XO("Export Audio"))
   , mProject(project)
{
   assert(!ExportUtils::FindExportWaveTracks(TrackList::Get(project), false).empty());

   ShuttleGui S(this, eIsCreatingFromPrefs);
   PopulateOrExchange(S);
   
   SetMinSize({GetBestSize().GetWidth(), -1});
   
   wxFileName filename;
   FilePath exportPath;
   const auto &projectFile = ProjectFileIO::Get(project);
   if (!projectFile.IsTemporary() && !projectFile.GetFileName().empty()) {
      const wxFileName savedProject{projectFile.GetFileName()};
      const auto projectDirectory = wxFileName::DirName(savedProject.GetPath());
      const auto &directories = projectDirectory.GetDirs();
      if (!directories.empty()) {
         auto matchingFolder = projectDirectory;
         matchingFolder.AppendDir(directories.back());
         if (matchingFolder.DirExists())
            exportPath = matchingFolder.GetPath();
      }
      if (exportPath.empty()) {
         auto destination = projectDirectory;
         destination.AppendDir(savedProject.GetName());
         exportPath = destination.GetPath();
      }
   }
   if (exportPath.empty())
      exportPath = ExportAudioDefaultPath.Read();
   if (exportPath.empty())
      exportPath = FileNames::FindDefaultPath(FileNames::Operation::Export);
   filename.SetPath(exportPath);

   //extension will be set in `ChangeFormat`
   filename.SetEmptyExt();
   if(defaultName.empty())
      //i18n-hint: default exported file name when exporting from unsaved project
      filename.SetName(_("untitled"));
   else
      filename.SetName(defaultName);

   auto sampleRate = ImportExport::Get(project).GetPreferredExportRate();
   if(sampleRate == ImportExport::InvalidRate)
   {
      auto& tracks = TrackList::Get(project);
      for(const auto track : tracks.Any<WaveTrack>())
         sampleRate = std::max(sampleRate, track->GetRate());
   }

   wxString format = defaultFormat;
   if(format.empty())
      ExportAudioDefaultFormat.Read(&format);

   mExportOptionsPanel->Init(filename, sampleRate, format);

   auto& tracks = TrackList::Get(mProject);
   const auto labelTracks = tracks.Any<LabelTrack>();
   const auto hasLabels = !labelTracks.empty() &&
      (*labelTracks.begin())->GetNumLabels() > 0;
   const auto hasMultipleWaveTracks = tracks.Any<WaveTrack>().size() > 1;

   if(ExportUtils::FindExportWaveTracks(tracks, true).empty() ||
      ViewInfo::Get(mProject).selectedRegion.isPoint())
   {
      //All selected audio is muted
      mRangeSelection->Disable();
      if(ExportAudioExportRange.Read() == "selection")
         mRangeProject->SetValue(true);
   }
   else if (!hasLabels && !hasMultipleWaveTracks)
      mRangeSelection->MoveAfterInTabOrder(mRangeProject);
   
   if(!hasLabels)
   {
      mSplitByLabels->Disable();
      if (hasMultipleWaveTracks)
         mSplitByTracks->SetValue(true);
   }

   if (!hasMultipleWaveTracks)
   {
      mSplitByTracks->Disable();
      if (hasLabels)
         mSplitByLabels->SetValue(true);
   }

   if (!hasLabels && !hasMultipleWaveTracks)
   {
      mRangeSplit->Disable();
      if (ExportAudioExportRange.Read() == "split")
         mRangeProject->SetValue(true);
      mSplitsPanel->Hide();
   }

   if (ExportAudioExportRange.Read() != "split")
      mSplitsPanel->Hide();
   
   mExportOptionsPanel->SetCustomMappingEnabled(!mRangeSplit->GetValue());

   const auto extension = wxFileName(mExportOptionsPanel->GetFullName()).GetExt().Lower();
   const bool canReimport =
      (extension == "wav" || extension == "rf64" || extension == "w64" || extension == "flac") &&
      (mRangeSplit->GetValue() ? mSplitByLabels->GetValue()
                              : mExportOptionsPanel->GetChannels() != 0);
   mReimportReference->SetValue(
      canReimport && mExportOptionsPanel->GetExportMacroSelection() != wxNOT_FOUND);

   mIncludeAudioBeforeFirstLabel->Enable(mSplitByLabels->GetValue());
   
   if(ExportAudioSplitNamePolicy.Read() != "num_and_prefix")
      mSplitFileNamePrefix->Disable();

   Layout();
   Fit();
}

ExportAudioDialog::~ExportAudioDialog() = default;

// Fix for issue #4960, which only affects Windows
bool ExportAudioDialog::Show(bool show)
{
   bool ret = wxDialogWrapper::Show(show);

#if defined(__WXMSW__) 
   if (show)
      mExportOptionsPanel->SetInitialFocus();
#endif

   return ret;
}

void ExportAudioDialog::PopulateOrExchange(ShuttleGui& S)
{
   S.SetBorder(5);
   S.StartVerticalLay();
   {
      if(S.GetMode() == eIsCreating)
      {
         mExportMacroNames = MacroCommands::GetNames();
         TranslatableStrings choices;
         for (const auto &name : mExportMacroNames)
            choices.push_back(Verbatim(name));
         mExportOptionsPanel = safenew ExportFilePanel(
            mProject, false, this, ExportFilePanelID, choices);
         S.Id(ExportFilePanelID).AddWindow(mExportOptionsPanel, wxEXPAND);
      }
      mReimportReference = S.AddCheckBox(XO("Re-import as reference"), false);

      S.StartPanel();
      {
         S.SetBorder(5);
         S.StartTwoColumn();
         {
            S.StartHorizontalLay(wxSHRINK | wxALIGN_TOP);
            {
               if(auto prompt = S.AddPrompt(XO("Export Range:")))
                  prompt->SetMinSize({145, -1});
            }
            S.EndHorizontalLay();

            S.StartVerticalLay();
            {
               S.StartRadioButtonGroup(ExportAudioExportRange);
               {
                  mRangeProject = S.Id(ExportRangeProjectID)
                     .Name(XO("Export entire project"))
                     .TieRadioButton();
                  mRangeSplit = S.Id(ExportRangeSplitID)
                     .Name(XO("Export multiple files"))
                     .TieRadioButton();
                  mRangeSelection = S.Id(ExportRangeSelectionID)
                     .Name(XO("Export current selection"))
                     .TieRadioButton();
#if wxUSE_ACCESSIBILITY
                  safenew WindowAccessible(mRangeProject);
                  safenew WindowAccessible(mRangeSelection);
                  safenew WindowAccessible(mRangeSplit);
#endif
               }
               S.EndRadioButtonGroup();
            }
            S.EndVerticalLay();
         }
         S.EndTwoColumn();

         S.AddSpace(10);

         S.StartTwoColumn();
         {
            S.AddSpace(155, 1);
            mSkipSilenceAtBeginning = S
               .Id(TrimBlankSpaceBeforeFirstClipID)
               .TieCheckBox(XO("Trim blank space before first clip"), ExportAudioSkipSilenceAtBeginning);
         }
         S.EndTwoColumn();
      }
      S.EndPanel();
      
      S.SetBorder(5);
      mSplitsPanel = S.StartPanel();
      {
         S.StartMultiColumn(2);
         {
            S.StartStatic(XO("Split files based on:"));
            {
               S.StartVerticalLay();
               {
                  S.StartRadioButtonGroup(ExportAudioSplitMode);
                  {
                     mSplitByTracks = S.Id(ExportModeTracksID).TieRadioButton();
                     mSplitByLabels = S.Id(ExportModeLabelsID).TieRadioButton();
                  }
                  S.EndRadioButtonGroup();
               
                  S.StartHorizontalLay(wxALIGN_TOP);
                  {
                     S.AddSpace(10, 1);
                     mIncludeAudioBeforeFirstLabel = S
                        .Id(IncludeAudioBeforeFirstLabelID)
                        .TieCheckBox(XO("Include audio before first label"), ExportAudioIncludeAudioBeforeFirstLabel);
                  }
                  S.EndHorizontalLay();
               }
               S.EndVerticalLay();
            }
            S.EndStatic();
            
            S.StartStatic(XO("Name files:"));
            {
               S.StartVerticalLay();
               {
                  S.StartRadioButtonGroup(ExportAudioSplitNamePolicy);
                  {
                     mSplitUseName = S.Id(ExportSplitNamePolicyTrackNameID).TieRadioButton();
                     mSplitUseNumAndName = S.Id(ExportSplitNamePolicyNumberingBeforeNameID).TieRadioButton();
                     mSplitUseNumAndPrefix = S.Id(ExportSplitNamePolicyNumberingAfterPrefixID).TieRadioButton();
                  }
                  S.EndRadioButtonGroup();
                  S.StartHorizontalLay(wxALIGN_TOP);
                  {
                     S.AddSpace(10, 1);
                     mSplitFileNamePrefix = S
                        .Id(FileNamePrefixID)
                        .AddTextBox(XO("File name prefix:"), {}, 0);
                  }
                  S.EndHorizontalLay();
               }
               S.EndVerticalLay();
            }
            S.EndStatic();
         }
         S.EndMultiColumn();
         
         mOverwriteExisting = S
            .Id(OverwriteExistingFilesID)
            .TieCheckBox(XO("Overwrite existing files"), ExportAudioOverwriteExisting);
      }
      S.EndPanel();
      
      S.AddSpace(1, 10);
      
      S.SetBorder(5);
      
      S.SetBorder(5);
      S.StartHorizontalLay(wxEXPAND);
      {
         mEditMetadata = S.Id(EditMetadataID).AddButton(XO("Edit &Metadata..."), wxLEFT | wxBOTTOM);
         S.AddSpace(1, 1, wxEXPAND);
         S.Id(wxID_CANCEL).AddButton(XO("&Cancel"), wxBOTTOM);
         S.Id(wxID_OK).AddButton(XO("&Export"), wxRIGHT | wxBOTTOM, true);
      }
      S.EndHorizontalLay();
   }
   S.EndVerticalLay();
}


void ExportAudioDialog::OnExportRangeChange(wxCommandEvent& event)
{
   const auto enableSplits = event.GetId() == ExportRangeSplitID;
   mExportOptionsPanel->SetCustomMappingEnabled(!enableSplits);
   if(mSplitsPanel->IsShown() != enableSplits)
   {
      mExportSettingsDirty = true;
      mSplitsPanel->Show(enableSplits);
      
      Layout();
      Fit();
   }
}
void ExportAudioDialog::OnSplitModeChange(wxCommandEvent& event)
{
   mIncludeAudioBeforeFirstLabel->Enable(event.GetId() == ExportModeLabelsID);
   mExportSettingsDirty = true;
}

void ExportAudioDialog::OnSplitNamePolicyChange(wxCommandEvent& event)
{
   mSplitFileNamePrefix->Enable(event.GetId() == ExportSplitNamePolicyNumberingAfterPrefixID);
   mExportSettingsDirty = true;
}

void ExportAudioDialog::OnTrimBlankSpaceBeforeFirstClip(wxCommandEvent&)
{
   mExportSettingsDirty = true;
}

void ExportAudioDialog::OnIncludeAudioBeforeFirstLabelChange(wxCommandEvent& event)
{
   mExportSettingsDirty = true;
}

void ExportAudioDialog::OnFileNamePrefixChange(wxCommandEvent&)
{
   mExportSettingsDirty = true;
}

void ExportAudioDialog::OnEditMetadata(wxCommandEvent &event)
{
   if(mRangeSplit->GetValue())
   {
      UpdateExportSettings();

      std::vector<Tags*> tags;
      std::vector<wxString> names;
      tags.reserve(mExportSettings.size());
      names.reserve(mExportSettings.size());
      for(auto& spec : mExportSettings)
      {
         tags.push_back(&spec.tags);
         names.push_back(spec.filename.GetFullName());
      }
      TagsEditorDialog dialog(this, XO("Edit Metadata Tags"), tags, names, true, true);
      dialog.ShowModal();
   }
   else
   {
      TagsEditorDialog::EditProjectMetadata(mProject,
         XO("Edit Metadata Tags"), XO("Exported Tags"));
   }
}

void ExportAudioDialog::OnHelp(wxCommandEvent &event)
{
   HelpSystem::ShowHelp(wxGetTopLevelParent(this), L"File_Export_Dialog", true);
}

namespace {

// Apply only configured audio processing effects to the temporary mix.
ExportResult RunOrdinaryExport(ExportTaskBuilder &builder, AudacityProject &project,
   bool selectedOnly, double start, double end, double rate)
{
   const auto &tracks = TrackList::Get(project);
   if (!tracks.Any<const TimeTrack>().empty() ||
       wxGetEnv(wxT("OLDASSITY_DISABLE_SPARSE_EXPORT"), nullptr))
      return ExportProgressUI::Show(builder.Build(project), &project);

   std::unique_ptr<InvisibleTemporaryProject> scratch;
   std::map<const WaveTrack *, std::pair<TrackListHolder, size_t>> prepared;
   for (const auto *track : ExportUtils::FindExportWaveTracks(tracks, selectedOnly)) {
      if (track->GetRate() != rate || start > track->GetStartTime() ||
          end < track->GetEndTime() || track->GetStartTime() >= track->GetEndTime() ||
          GetEffectStages(*track).empty())
         continue;
      if (track->NChannels() == 1 && track->GetNumClips() == 1 &&
          (track->GetStartTime() - start) + (end - track->GetEndTime()) < 10.0)
         continue;
      if (!scratch) {
         scratch = std::make_unique<InvisibleTemporaryProject>();
         if (!ProjectFileIO::Get(scratch->Project()).OpenProject())
            return ExportProgressUI::Show(builder.Build(project), &project);
         ProjectRate::Get(scratch->Project()).SetRate(rate);
      }
      size_t stages{};
      bool cancelled = false;
      std::unique_ptr<BasicUI::ProgressDialog> progress;
      auto audio = TrackWaveformPreview::RenderSparseExportSource(*track,
         WaveTrackFactory::Get(scratch->Project()), start, end, stages,
         [&](size_t done, size_t total) {
            if (!progress)
               progress = ExportProgressUI::MakeProgress(&project, XO("Export Audio"),
                  XO("Processing %s").Format(track->GetName()), BasicUI::ProgressShowCancel);
            cancelled = progress->Poll(done, total) != BasicUI::ProgressResult::Success;
            return !cancelled;
         });
      if (cancelled)
         return ExportResult::Cancelled;
      if (audio)
         prepared.emplace(track, std::make_pair(std::move(audio), stages));
   }
   if (prepared.empty())
      return ExportProgressUI::Show(builder.Build(project), &project);

   const ExportPluginHelpers::PreparedInput input =
      [&](const WaveTrack &track, size_t &stages) -> const WaveTrack * {
         const auto found = prepared.find(&track);
         if (found == prepared.end())
            return nullptr;
         const auto &[audio, count] = found->second;
         stages = count;
         return *audio->Any<const WaveTrack>().begin();
      };
   auto task = [&] {
      const ExportPluginHelpers::PreparedInputScope scope{tracks, input, start, end, rate};
      return builder.Build(project);
   }();
   return ExportProgressUI::Show(std::move(task), &project);
}

ExportResult PrepareExportMacro(AudacityProject &source, AudacityProject &scratch,
   const wxString &name, bool selectedOnly, double t0, double t1,
   unsigned channels, double rate, bool keepPreviews)
{
   MacroCommands macro{scratch};
   if (macro.ReadMacro(name).empty() || !macro.GetCount()) {
      AudacityMessageBox(XO("The export macro is empty or could not be read."), XO("Export Macro"));
      return ExportResult::Error;
   }

   auto &manager = EffectManager::Get();
   std::vector<PluginID> effects;
   for (int index = 0; index < macro.GetCount(); ++index) {
      const auto id = manager.GetEffectByIdentifier(macro.GetCommand(index));
      const auto *plugin = PluginManager::Get().GetPlugin(id);
      if (!plugin || !PluginManager::IsPluginAvailable(*plugin) ||
          plugin->GetPluginType() != PluginTypeEffect ||
          plugin->GetEffectType() != EffectTypeProcess ||
          plugin->GetPath() == NYQUIST_PROMPT_ID ||
          !dynamic_cast<Effect *>(manager.GetEffect(id)) ||
          !manager.GetDefaultSettings(id)) {
         AudacityMessageBox(XO("Export Macro requires audio processing effects. Check step %d.")
            .Format(index + 1), XO("Export Macro"));
         return ExportResult::Error;
      }
      effects.push_back(id);
   }

   if (!(t1 > t0) ||
       ExportUtils::FindExportWaveTracks(TrackList::Get(source), selectedOnly).empty()) {
      AudacityMessageBox(XO("There is no audio in the export range."), XO("Export Macro"));
      return ExportResult::Error;
   }
   auto &file = ProjectFileIO::Get(scratch);
   if (!file.OpenProject())
      return ExportResult::Error;

   ProjectRate::Get(scratch).SetRate(rate);
   auto &tracks = TrackList::Get(scratch);
   auto &factory = WaveTrackFactory::Get(scratch);
   {
      auto output = factory.Create(channels, floatSample, rate);
      auto *mix = *output->Any<WaveTrack>().begin();
      const auto &sourceTracks = TrackList::Get(source);
      std::vector<TrackListHolder> preparedTracks;
      struct Capture {
         wxString signature;
         size_t stages{}, frames{}, expected{};
         TrackListHolder audio;
         std::vector<WaveClip *> clips;
      };
      std::map<TrackId, Capture> captures;
      auto &previewFactory = WaveTrackFactory::Get(source);
      bool cancelled = false;
      const auto prepareStart = std::chrono::steady_clock::now();
      ExportPluginHelpers::PreparedInput prepare;
      if (sourceTracks.Any<const TimeTrack>().empty()) {
         prepare = [&](const WaveTrack &track, size_t &processed) -> const WaveTrack * {
            if (cancelled)
               return nullptr;
            const auto stages = GetEffectStages(track).size();
            if (track.GetRate() != rate) {
               wxLogMessage("Export Macro: %s leaves all %zu stages to the mixer: track and export sample rates differ",
                  track.GetName(), stages);
               return nullptr;
            }
            TrackListHolder prepared;
            if (!wxGetEnv(wxT("OLDASSITY_DISABLE_RENDER_CHECKPOINTS"), nullptr)) {
               prepared = TrackWaveformPreview::FindMixCheckpoint(track, t0, t1, processed);
               // A manually generated Preview ending earlier may omit a tail.
               if (!prepared && t1 == track.GetEndTime())
                  prepared = TrackWaveformPreview::MakeRenderSource(track, t0, processed);
            }
            const auto reusedStages = processed;
            const bool cacheThisTrack = keepPreviews && processed < stages &&
               t0 <= track.GetStartTime() && t1 >= track.GetEndTime() &&
               track.GetEndTime() > track.GetStartTime();
            if (cacheThisTrack) {
               auto &capture = captures[track.GetId()];
               capture.signature = TrackWaveformPreview::RenderCacheSignature(track);
               capture.stages = stages;
            }
            if (processed < stages && !wxGetEnv(wxT("OLDASSITY_DISABLE_SPARSE_EXPORT"), nullptr)) {
               const auto *prefix = prepared ? *prepared->Any<const WaveTrack>().begin() : nullptr;
               size_t preparedStages{};
               std::unique_ptr<BasicUI::ProgressDialog> progress;
               auto sparse = TrackWaveformPreview::RenderSparseExportSource(
                  track, cacheThisTrack ? previewFactory : factory, t0, t1, preparedStages,
                  [&](size_t done, size_t total) {
                     if (!progress)
                        progress = ExportProgressUI::MakeProgress(&source, XO("Export Macro"),
                           XO("Processing %s").Format(track.GetName()),
                           BasicUI::ProgressShowCancel);
                     cancelled = progress->Poll(done, total) != BasicUI::ProgressResult::Success;
                     return !cancelled;
                  }, prefix, processed);
               if (sparse) {
                  prepared = std::move(sparse);
                  processed = preparedStages;
                  if (cacheThisTrack && processed == stages)
                     captures.at(track.GetId()).audio = prepared;
               }
            }
            if (cacheThisTrack && processed < stages) {
               auto &capture = captures.at(track.GetId());
               const auto *input = prepared ? *prepared->Any<const WaveTrack>().begin() : &track;
               const auto frames = std::llround(std::min(t1, input->GetEndTime()) * rate) -
                  std::llround(t0 * rate);
               if (frames > 0) {
                  capture.expected = static_cast<size_t>(frames);
                  capture.audio = previewFactory.Create(track.NChannels(), floatSample, rate);
                  capture.clips.resize(track.NChannels());
               }
            }
            if (cancelled)
               return nullptr;
            if (!prepared) {
               wxLogMessage("Export Macro: %s prepared 0/%zu stages; all %zu run in the mixer",
                  track.GetName(), stages, stages);
               return nullptr;
            }
            wxLogMessage("Export Macro: %s prepared %zu/%zu stages via %s; %zu run in the mixer",
               track.GetName(), processed, stages, processed == reusedStages ? wxT("Preview checkpoint") : wxT("export preparation"),
               stages - std::min(stages, processed));
            preparedTracks.push_back(std::move(prepared));
            return *preparedTracks.back()->Any<const WaveTrack>().begin();
         };
      }
      else
         wxLogMessage("Export Macro: a time track is active; all track effects run in the mixer");
      auto mixer = ExportPluginHelpers::CreateMixer(sourceTracks, selectedOnly,
         t0, t1, channels, 8192, false, rate, floatSample, nullptr, prepare,
         [&](const WaveTrack &track) -> ExportPluginHelpers::EffectObserver {
            const auto found = captures.find(track.GetId());
            if (found == captures.end() || !found->second.audio || !found->second.expected)
               return {};
            auto &capture = found->second;
            auto *audio = *capture.audio->Any<WaveTrack>().begin();
            return [&capture, audio, origin = std::llround(t0 * rate), rate](
               const AudioGraph::Buffers &buffers, size_t count) {
               const double time = (origin + static_cast<double>(capture.frames)) / rate;
               TrackWaveformPreview::AppendMixCheckpointBlock(
                  *audio, capture.clips, time, buffers, count);
               capture.frames += count;
            };
         });
      if (cancelled)
         return ExportResult::Cancelled;
      const auto mixStart = std::chrono::steady_clock::now();
      wxLogMessage("Export Macro: preparation took %.2f s; mixing %.2f s of audio",
         std::chrono::duration<double>(mixStart - prepareStart).count(), t1 - t0);
      auto progress = ExportProgressUI::MakeProgress(&source, XO("Export Macro"), XO("Mixing audio"),
         BasicUI::ProgressShowCancel);
      size_t frames{};
      while (const auto count = mixer->Process()) {
         for (const auto channel : mix->Channels())
            channel->AppendBuffer(mixer->GetBuffer(channel->ReallyGetChannelIndex()),
               floatSample, count, 1, floatSample);
         frames += count;
         if (progress->Poll(mixer->MixGetCurrentTime() - t0, t1 - t0) !=
               BasicUI::ProgressResult::Success)
            return ExportResult::Cancelled;
      }
      if (!frames) {
         AudacityMessageBox(XO("There is no audio in the export range."), XO("Export Macro"));
         return ExportResult::Error;
      }
      mix->Flush();
      for (auto &[id, capture] : captures) {
         if (!capture.audio || capture.frames != capture.expected)
            continue;
         auto *audio = *capture.audio->Any<WaveTrack>().begin();
         auto *track = dynamic_cast<WaveTrack *>(TrackList::Get(source).FindById(id));
         if (!track || !audio->GetNumClips())
            continue;
         audio->Flush();
         TrackWaveformPreview::RememberMixCheckpoint(*track, capture.signature,
            t0, t1, std::move(capture.audio), capture.stages);
      }
      wxLogMessage("Export Macro: mixing finished in %.2f s",
         std::chrono::duration<double>(std::chrono::steady_clock::now() - mixStart).count());
      tracks.Append(std::move(*output));
   }
   file.TrimWriteJournal();

   const auto *initial = *tracks.Any<const WaveTrack>().begin();
   const auto originalSamples = initial->GetVisibleSampleCount();
   const auto duration = initial->GetEndTime();
   auto &selection = ViewInfo::Get(scratch).selectedRegion;
   ++scratch.mBatchMode;
   auto restoreBatch = finally([&]{ --scratch.mBatchMode; });
   const auto skipState = manager.GetSkipStateFlag();
   auto restoreSkipState = finally([&]{ manager.SetSkipStateFlag(skipState); });

   const auto previousProgressFactory = EffectBase::ProgressFactory::Get();
   const EffectBase::ProgressFactory::Scope progressFactory{
      [&](AudacityProject &project, const TranslatableString &title,
          const TranslatableString &message, unsigned flags) {
         if (&project == &scratch)
            return ExportProgressUI::MakeProgress(&source, title, message, flags);
         return previousProgressFactory ? previousProgressFactory(project, title, message, flags)
            : std::unique_ptr<BasicUI::ProgressDialog>{};
      }
   };
   for (size_t index = 0; index < effects.size(); ++index) {
      const auto &id = effects[index];
      auto batch = manager.SetBatchProcessing(id);
      auto *effect = static_cast<Effect *>(manager.GetEffect(id));
      auto settings = *manager.GetDefaultSettings(id);
      const CommandParameters params(macro.GetParams(static_cast<int>(index)));
      const auto parameters = params.HasEntry(wxT("Use Preset"))
         ? params.Read(wxT("Use Preset")) : macro.GetParams(static_cast<int>(index));
      if (!effect->LoadSettingsFromString(parameters, settings)) {
         AudacityMessageBox(XO("Could not load the settings for export macro step %d.")
            .Format(static_cast<int>(index) + 1), XO("Export Macro"));
         return ExportResult::Error;
      }

      auto *track = *tracks.Any<WaveTrack>().begin();
      track->SetSelected(true);
      selection.setTimes(0.0, duration);
      const auto configured = [](EffectSettings &) -> std::optional<EffectPlugin::InstancePointer> {
         return EffectPlugin::InstancePointer{};
      };
      if (!effect->DoEffect(settings, configured, rate, &tracks, &factory, selection,
             EffectManager::kConfigured | EffectManager::kSkipState |
                EffectManager::kDontRepeatLast, {}))
         return ExportResult::Cancelled;

      const auto audio = tracks.Any<WaveTrack>();
      if (audio.size() != 1 || (*audio.begin())->NChannels() != channels ||
          (*audio.begin())->GetRate() != rate || (*audio.begin())->GetStartTime() != 0 ||
          (*audio.begin())->GetVisibleSampleCount() != originalSamples) {
         AudacityMessageBox(XO("Export macro step %d changed the mix layout or duration.")
            .Format(static_cast<int>(index) + 1), XO("Export Macro"));
         return ExportResult::Error;
      }
      // No undo snapshots refer to the previous step in this project.
      file.TrimWriteJournal();
   }
   (*tracks.Any<WaveTrack>().begin())->MoveTo(t0);
   return ExportResult::Success;
}

}

void ExportAudioDialog::OnExport(wxCommandEvent &)
{
   EndModal(wxID_OK);
}

bool ExportAudioDialog::RunExport()
{
   // The application writes lastlog.txt on a normal quit. Save export
   // diagnostics separately so a later crash does not lose the timings.
   const auto saveExportLog = finally([] {
      if (auto *logger = AudacityLogger::Get()) {
         const wxFileName path(FileNames::DataDir(), wxT("last-export-log.txt"));
         logger->SaveLog(path.GetFullPath());
      }
   });
   auto selectedPlugin = mExportOptionsPanel->GetPlugin();
   if(selectedPlugin == nullptr)
      return false;
   auto selectedFormat = mExportOptionsPanel->GetFormat();
   auto parameters = mExportOptionsPanel->GetParameters();

   const auto path = mExportOptionsPanel->GetPath();

   if(!wxDirExists(path))
      wxMkdir(path);
   
   if(!wxDirExists(path))
   {
      AudacityMessageBox(XO("Unable to create destination folder"),
                         XO("Export Audio"),
                         wxOK | wxCENTER,
                         GetParent());
      return false;
   }
   
   const bool reimport = mReimportReference->GetValue();
   if (reimport) {
      const auto extension = wxFileName(mExportOptionsPanel->GetFullName()).GetExt().Lower();
      if ((extension != "wav" && extension != "rf64" && extension != "w64" && extension != "flac") ||
          (mRangeSplit->GetValue() && !mSplitByLabels->GetValue()) ||
          (!mRangeSplit->GetValue() && mExportOptionsPanel->GetChannels() == 0)) {
         AudacityMessageBox(XO("Re-import as reference requires a mono or stereo WAV or FLAC mix, with optional splitting by labels."),
            XO("Export Audio"), wxOK | wxCENTRE, GetParent());
         return false;
      }
   }
   std::vector<LinkedAudioClipPlacement> referenceFiles;
   FilePaths exportedFiles;
   auto result = ExportResult::Error;
   const auto macroIndex = mExportOptionsPanel->GetExportMacroSelection();
   const auto macroName = macroIndex >= 0 ? mExportMacroNames[macroIndex] : wxString{};
   if (!macroName.empty() &&
       ((mRangeSplit->GetValue() && !mSplitByLabels->GetValue()) ||
        (!mRangeSplit->GetValue() && mExportOptionsPanel->GetChannels() == 0))) {
      AudacityMessageBox(XO("Export Macro supports mono or stereo mix export and splitting by labels."),
         XO("Export Macro"));
      return false;
   }

   std::unique_ptr<InvisibleTemporaryProject> scratch;
   const auto prepare = [&](bool selectedOnly, double t0, double t1, unsigned channels) {
      auto prepared = ExportResult::Error;
      ExportProgressUI::ExceptionWrappedCall([&] {
         scratch = std::make_unique<InvisibleTemporaryProject>();
         prepared = PrepareExportMacro(mProject, scratch->Project(), macroName, selectedOnly,
            t0, t1, channels, mExportOptionsPanel->GetSampleRate(),
            mExportOptionsPanel->KeepMacroPreviews());
      });
      return prepared == ExportResult::Success;
   };

   if(mRangeSplit->GetValue())
   {
      UpdateExportSettings();

      if(mSplitByLabels->GetValue()) {
         if (!macroName.empty() && !mExportSettings.empty()) {
            auto start = mExportSettings.front().t0;
            auto end = mExportSettings.front().t1;
            for (const auto &setting : mExportSettings) {
               start = std::min(start, setting.t0);
               end = std::max(end, setting.t1);
            }
            if (!prepare(false, start, end, mExportSettings.front().channels))
               return false;
         }
         result = DoExportSplitByLabels(*selectedPlugin, selectedFormat, parameters,
            exportedFiles, scratch ? &scratch->Project() : nullptr, referenceFiles);
      }
      else if(mSplitByTracks->GetValue())
         result = DoExportSplitByTracks(*selectedPlugin, selectedFormat, parameters, exportedFiles);
   }
   else
   {
      wxFileName filename(path, mExportOptionsPanel->GetFullName());
      
      if (filename.FileExists()) {
         auto result = AudacityMessageBox(
            XO("A file named \"%s\" already exists. Replace?")
              .Format( filename.GetFullPath() ),
            XO("Export Audio"),
            wxYES_NO | wxICON_EXCLAMATION);
         if (result != wxYES) {
            return false;
         }
      }
      
      ExportTaskBuilder builder;
      builder.SetFileName(filename)
         .SetPlugin(selectedPlugin, selectedFormat)
         .SetParameters(parameters)
         .SetSampleRate(mExportOptionsPanel->GetSampleRate());
      
      const auto& viewInfo = ViewInfo::Get(mProject);
      
      const auto selectedOnly = mRangeSelection->GetValue();
      
      auto t0 = selectedOnly
         ? std::max(.0, viewInfo.selectedRegion.t0())
         : .0;
      
      auto t1 = selectedOnly
         ? std::min(TrackList::Get(mProject).GetEndTime(), viewInfo.selectedRegion.t1())
         : TrackList::Get(mProject).GetEndTime();

      auto exportedTracks = ExportUtils::FindExportWaveTracks(TrackList::Get(mProject), selectedOnly);
      if(exportedTracks.empty())
      {
         ShowExportErrorDialog(
            selectedOnly ? XO("All selected audio is muted.") : XO("All audio is muted."), //":576"
            XO("Warning"),
            false);
         return false;
      }

      if(mSkipSilenceAtBeginning->GetValue())
         t0 = std::max(t0, exportedTracks.min(&Track::GetStartTime));

      builder.SetRange(t0, t1, selectedOnly);
      
      std::unique_ptr<MixerOptions::Downmix> tempMixerSpec;
      const auto channels = mExportOptionsPanel->GetChannels();
      if(channels == 0)
      {
         //Figure out the final channel mapping: mixer dialog shows
         //all tracks regardless of their mute/solo state, but
         //muted channels should not be present in exported file - 
         //apply channel mask to exclude them
         auto tracks = TrackList::Get(mProject).Any<WaveTrack>();
         std::vector<bool> channelMask(
            tracks.sum([](const auto track) { return track->NChannels(); }),
            false);
         unsigned trackIndex = 0;
         for(const auto track : tracks)
         {
            if(track->GetSolo())
            {
               channelMask.assign(channelMask.size(), false);
               for(unsigned i = 0; i < track->NChannels(); ++i)
                  channelMask[trackIndex++] = true;
               break;
            }
            if(!track->GetMute() && (!selectedOnly || track->GetSelected()))
            {
               for(unsigned i = 0; i < track->NChannels(); ++i)
                  channelMask[trackIndex++] = true;
            }
            else
               trackIndex += track->NChannels();
         }
         
         tempMixerSpec = std::make_unique<MixerOptions::Downmix>(*mExportOptionsPanel->GetMixerSpec(), channelMask);
         builder.SetMixerSpec(tempMixerSpec.get());
      }
      else
         builder.SetNumChannels(channels);
      
      if (!macroName.empty()) {
         if (!prepare(selectedOnly, t0, t1, channels))
            return false;
         builder.SetRange(t0, t1, false).SetTags(&Tags::Get(mProject));
      }
      ExportProgressUI::ExceptionWrappedCall([&]
      {
         result = scratch
            ? ExportProgressUI::Show(builder.Build(scratch->Project()), &mProject)
            : RunOrdinaryExport(builder, mProject, selectedOnly, t0, t1,
                 mExportOptionsPanel->GetSampleRate());
      });
      if (result == ExportResult::Success && reimport)
         referenceFiles.push_back({filename.GetFullPath(), t0});
   }
   
   if (result == ExportResult::Success && reimport && !referenceFiles.empty()) {
      // Release the export macro's scratch database before linking the files.
      scratch.reset();
      GuardedCall([&] {
         std::stable_sort(referenceFiles.begin(), referenceFiles.end(),
            [](const auto &a, const auto &b) { return a.start < b.start; });
         auto progress = ExportProgressUI::MakeProgress(&mProject, XO("Export Reference"),
            XO("Linking exported audio"), BasicUI::ProgressShowCancel);
         auto imported = ImportLinkedAudioClips(mProject, referenceFiles, {}, [&](double fraction) {
            return progress->Poll(fraction, 1.0) == BasicUI::ProgressResult::Success;
         });
         if (!imported)
            return;
         auto *track = *imported->Any<WaveTrack>().begin();
         const auto referenceName = XO("Export").Translation();
         if (mRangeSplit->GetValue() && mSplitByLabels->GetValue()) {
            const auto clips = track->SortedClipArray();
            const auto rate = track->GetRate();
            std::vector<std::pair<double, double>> joins;
            for (size_t first = 0; first < clips.size();) {
               auto next = first + 1;
               // Join only adjacent clips. Keep any real gaps at their
               // original positions without adding stored silence.
               while (next < clips.size() &&
                      std::llround(clips[next - 1]->GetPlayEndTime() * rate) ==
                      std::llround(clips[next]->GetPlayStartTime() * rate))
                  ++next;
               if (next > first + 1)
                  joins.emplace_back(clips[first]->GetPlayStartTime(),
                     clips[next - 1]->GetPlayEndTime());
               first = next;
            }
            for (const auto &[start, end] : joins)
               track->Join(start, end, {});
            for (auto *clip : track->SortedClipArray())
               clip->SetName(referenceName);
         }
         track->SetName(referenceName);
         track->SetMute(true);
         track->OnProjectTempoChange(ProjectTimeSignature::Get(mProject).GetTempo());

         auto &tracks = TrackList::Get(mProject);
         const Track *lastLabels = nullptr;
         for (const auto *labels : tracks.Any<const LabelTrack>())
            lastLabels = labels;
         const auto *before = !tracks.empty() && *tracks.rbegin() == lastLabels
            ? lastLabels : nullptr;
         tracks.Insert(before, std::move(*imported));
         ProjectHistory::Get(mProject).PushState(XO("Added exported audio reference"), XO("Export Reference"));
         ProjectWindow::Get(mProject).RedrawProject();
      });
   }

   if (result == ExportResult::Success || result == ExportResult::Stopped ||
       result == ExportResult::Cancelled)
   {
      ImportExport::Get(mProject).SetPreferredExportRate(mExportOptionsPanel->GetSampleRate());

      ExportAudioDefaultFormat.Write(selectedPlugin->GetFormatInfo(selectedFormat).format);
      ExportAudioDefaultPath.Write(mExportOptionsPanel->GetPath());

      ShuttleGui S(this, eIsSavingToPrefs);
      PopulateOrExchange(S);
      gPrefs->Flush();
   }

   if (mRangeSplit->GetValue()) {
      auto msg = (result == ExportResult::Success
         ? XO("Successfully exported the following %lld file(s).")
         : result == ExportResult::Error
            ? XO("Something went wrong after exporting the following %lld file(s).")
            : result == ExportResult::Cancelled
               ? XO("Export canceled after exporting the following %lld file(s).")
               : result == ExportResult::Stopped
                  ? XO("Export stopped after exporting the following %lld file(s).")
                  : XO("Something went really wrong after exporting the following %lld file(s).")
         ).Format((long long) exportedFiles.size());

      wxString fileList;
      for (auto& path : exportedFiles)
         fileList += path + '\n';

      // TODO: give some warning dialog first, when only some files exported
      // successfully.

      HelpSystem::ShowInfoDialog( GetParent(),
                                 XO("Export Audio"),
                                 msg,
                                 fileList,
                                 450,400);
   }
   return result == ExportResult::Success || result == ExportResult::Stopped;
}

void ExportAudioDialog::OnFormatChange(wxCommandEvent& event)
{
   Layout();
   Fit();
   
   auto enableMeta = false;
   if(auto plugin = mExportOptionsPanel->GetPlugin())
      enableMeta = plugin->GetFormatInfo(mExportOptionsPanel->GetFormat()).canMetaData;
   mEditMetadata->Enable(enableMeta);
   mExportSettingsDirty = true;
}

void ExportAudioDialog::UpdateExportSettings()
{
   if(!mExportSettingsDirty)
      return;

   const auto selectedPlugin = mExportOptionsPanel->GetPlugin();
   if(selectedPlugin == nullptr)
      return;

   const auto selectedFormat = mExportOptionsPanel->GetFormat();

   if(mRangeSplit->GetValue())
   {
      const auto byName = mSplitUseName->GetValue() || mSplitUseNumAndName->GetValue();
      const auto addNumber = mSplitUseNumAndName->GetValue();
      const auto prefix = mSplitFileNamePrefix->GetValue();

      if(mSplitByLabels->GetValue())
         UpdateLabelExportSettings(*selectedPlugin, selectedFormat, byName, addNumber, prefix);
      else if(mSplitByTracks->GetValue())
         UpdateTrackExportSettings(*selectedPlugin, selectedFormat, byName, addNumber, prefix);

      mExportSettingsDirty = false;
   }
}

namespace {

unsigned GetNumExportChannels( const TrackList &tracks )
{
   bool anySolo =
      !((tracks.Any<const WaveTrack>() + &WaveTrack::GetSolo).empty());

   // Want only unmuted wave tracks.
   const auto range = tracks.Any<const WaveTrack>() -
      (anySolo ? &WaveTrack::GetNotSolo : &WaveTrack::GetMute);
   return std::all_of(range.begin(), range.end(),
      [](auto *pTrack){ return IsMono(*pTrack); }
   )
      ? 1
      : 2;
}

}


void ExportAudioDialog::UpdateLabelExportSettings(const ExportPlugin& plugin, int formatIndex, bool byName, bool addNumber, const wxString& prefix)
{
   const auto& tracks = TrackList::Get(mProject);
   const auto& labels = (*tracks.Any<const LabelTrack>().begin());
   const auto numLabels = labels->GetNumLabels();
   
   auto numFiles = numLabels;
   auto fileIndex = 0;        // counter for files done
   std::vector<ExportSetting> exportSettings; // dynamic array for settings.
   exportSettings.reserve(numFiles); // Allocate some guessed space to use.

   // Account for exporting before first label
   if( mIncludeAudioBeforeFirstLabel->GetValue() ) {
      fileIndex = -1;
      numFiles++;
   }
   
   const auto formatInfo = plugin.GetFormatInfo(formatIndex);
   
   FilePaths otherNames;  // keep track of file names we will use, so we
   // don't duplicate them
   ExportSetting setting;   // the current batch of settings
   setting.filename.SetPath(mExportOptionsPanel->GetPath());
   setting.channels = GetNumExportChannels(tracks);
   setting.filename.SetFullName(mExportOptionsPanel->GetFullName());
   
   wxString name;    // used to hold file name whilst we mess with it
   wxString title;   // un-messed-with title of file for tagging with
   
   const LabelStruct *info = NULL;
   /* Examine all labels a first time, sort out all data but don't do any
    * exporting yet (so this run is quick but interactive) */
   while( fileIndex < numLabels ) {

      // Get file name and starting time
      if( fileIndex < 0 ) {
         // create wxFileName for output file
         name = setting.filename.GetName();
         setting.t0 = 0.0;
      } else {
         info = labels->GetLabel(fileIndex);
         name = (info->title);
         setting.t0 = info->selectedRegion.t0();
      }

      // Figure out the ending time
      if( info && !info->selectedRegion.isPoint() ) {
         setting.t1 = info->selectedRegion.t1();
      } else if( fileIndex < numLabels - 1 ) {
         // Use start of next label as end
         const LabelStruct *info1 = labels->GetLabel(fileIndex+1);
         setting.t1 = info1->selectedRegion.t0();
      } else {
         setting.t1 = tracks.GetEndTime();
      }

      if( name.empty() )
         name = _("untitled");

      // store title of label to use in tags
      title = name;

      // Numbering files...
      if( !byName ) {
         name.Printf(wxT("%s%02d"), prefix, fileIndex + 1);
      } else if( addNumber ) {
         // Following discussion with GA, always have 2 digits
         // for easy file-name sorting (on Windows)
         name.Prepend(wxString::Format(wxT("%02d-"), fileIndex + 1));
      }
      Internat::SanitiseFilename(name, wxT("_"));

      setting.filename.SetName(name);
      {
         // FIXME: TRAP_ERR User could have given an illegal filename prefix.
         // in that case we should tell them, not fail silently.
         wxASSERT(setting.filename.IsOk());     // burp if file name is broke

         // Make sure the (final) file name is unique within the set of exports
         FileNames::MakeNameUnique(otherNames, setting.filename);

         /* do the metadata for this file */
         // copy project metadata to start with
         if (exportSettings.empty())
         {
            setting.tags = Tags::Get( mProject );
            setting.tags.LoadDefaults();
         }
         else
            setting.tags = exportSettings.back().tags;
         // over-ride with values
         setting.tags.SetTag(TAG_TITLE, title);
         setting.tags.SetTag(TAG_TRACK, fileIndex+1);
      }

      /* add the settings to the array of settings to be used for export */
      exportSettings.push_back(setting);

      fileIndex++;  // next label, count up one
   }
   std::swap(mExportSettings, exportSettings);
}

void ExportAudioDialog::UpdateTrackExportSettings(const ExportPlugin& plugin, int formatIndex, bool byName, bool addNumber,
   const wxString& prefix)
{
   auto& tracks = TrackList::Get(mProject);
   
   bool anySolo = !(( tracks.Any<const WaveTrack>() + &WaveTrack::GetSolo ).empty());
   
   auto waveTracks = tracks.Any<WaveTrack>() -
      (anySolo ? &WaveTrack::GetNotSolo : &WaveTrack::GetMute);
   
   const auto numWaveTracks = waveTracks.size();
   
   auto fileIndex = 0;     // track counter
   FilePaths otherNames;
   auto formatInfo = plugin.GetFormatInfo(formatIndex);
   std::vector<ExportSetting> exportSettings; // dynamic array we will use to store the
                                  // settings needed to do the exports with in
   exportSettings.reserve(numWaveTracks);   // Allocate some guessed space to use.
   ExportSetting setting;   // the current batch of settings
   setting.filename.SetPath(mExportOptionsPanel->GetPath());
   setting.filename.SetExt(wxFileName{mExportOptionsPanel->GetFullName()}.GetExt());

   wxString name;    // used to hold file name whilst we mess with it
   wxString title;   // un-messed-with title of file for tagging with

   const auto skipSilenceAtBeginning = mSkipSilenceAtBeginning->GetValue();

   /* Examine all tracks in turn, collecting export information */
   for (auto tr : waveTracks) {

      // Get the times for the track
      setting.t0 = skipSilenceAtBeginning ? tr->GetStartTime() : 0;
      setting.t1 = tr->GetEndTime();

      // number of export channels?
      // It's 1 only for a center-panned mono track
      setting.channels = (IsMono(*tr) && tr->GetPan() == 0.0) ? 1 : 2;
      // Get name and title
      title = tr->GetName();
      if( title.empty() )
         title = _("untitled");

      if (byName) {
         name = title;
         if (addNumber) {
            name.Prepend(
               wxString::Format(wxT("%02d-"), fileIndex+1));
         }
      }
      else {
         name = (wxString::Format(wxT("%s%02d"), prefix, fileIndex+1));
      }

      Internat::SanitiseFilename(name, wxT("_"));
      // store sanitised and user checked name in object
      setting.filename.SetName(name);
      
      // FIXME: TRAP_ERR User could have given an illegal track name.
      // in that case we should tell them, not fail silently.
      wxASSERT(setting.filename.IsOk());     // burp if file name is broke

      // Make sure the (final) file name is unique within the set of exports
      FileNames::MakeNameUnique(otherNames, setting.filename);

      /* do the metadata for this file */
      // copy project metadata to start with

      if(exportSettings.empty())
      {
         setting.tags = Tags::Get( mProject );
         setting.tags.LoadDefaults();
      }
      else
         setting.tags = exportSettings.back().tags;
      
      // over-ride with values
      setting.tags.SetTag(TAG_TITLE, title);
      setting.tags.SetTag(TAG_TRACK, fileIndex + 1);

      exportSettings.push_back(setting);

      fileIndex++;  // next track, count up one
   }
   std::swap(mExportSettings, exportSettings);
}

ExportResult ExportAudioDialog::DoExportSplitByLabels(const ExportPlugin& plugin,
                                                      int formatIndex,
                                                      const ExportProcessor::Parameters& parameters,
                                                      FilePaths& exporterFiles,
                                                      AudacityProject *processedProject,
                                                      std::vector<LinkedAudioClipPlacement> &referenceFiles)
{
   auto ok = ExportResult::Success;   // did it work?
   bool allComplete = true;
   /* Go round again and do the exporting (so this run is slow but
    * non-interactive) */
   for(auto& activeSetting : mExportSettings)
   {
      /* get the settings to use for the export from the array */
      // Bug 1440 fix.
      if( activeSetting.filename.GetName().empty() )
         continue;

      // Export it
      ok = DoExport(plugin, formatIndex, parameters, activeSetting.filename, activeSetting.channels,
         activeSetting.t0, activeSetting.t1, false, activeSetting.tags, exporterFiles,
         processedProject);

      if (allComplete && ok == ExportResult::Success && mReimportReference->GetValue())
         referenceFiles.push_back({exporterFiles.back(), activeSetting.t0});
      if (ok == ExportResult::Stopped) {
         referenceFiles.clear();
         // Continue exporting if requested, but there is no full reference.
         allComplete = false;
         AudacityMessageDialog dlgMessage(
            nullptr,
            XO("Continue to export remaining files?"),
            XO("Export"),
            wxYES_NO | wxNO_DEFAULT | wxICON_WARNING);
         if (dlgMessage.ShowModal() != wxID_YES ) {
            // User decided not to continue - bail out!
            break;
         }
      }
      else if (ok != ExportResult::Success) {
         break;
      }
   }

   return ok;
}

ExportResult ExportAudioDialog::DoExportSplitByTracks(const ExportPlugin& plugin,
                                                      int formatIndex,
                                                      const ExportProcessor::Parameters& parameters,
                                                      FilePaths& exporterFiles)
{
   auto& tracks = TrackList::Get(mProject);
   
   bool anySolo =
      !((tracks.Any<const WaveTrack>() + &WaveTrack::GetSolo).empty());
   
   auto waveTracks = tracks.Any<WaveTrack>() -
      (anySolo ? &WaveTrack::GetNotSolo : &WaveTrack::GetMute);

   auto& selectionState = SelectionState::Get( mProject );
   
   /* Remember which tracks were selected, and set them to deselected */
   SelectionStateChanger changer{ selectionState, tracks };
   for (auto tr : tracks.Selected<WaveTrack>())
      tr->SetSelected(false);

   auto ok = ExportResult::Success;

   int count = 0;
   for (auto tr : waveTracks) {

      wxLogDebug( "Get setting %i", count );
      /* get the settings to use for the export from the array */
      auto& activeSetting = mExportSettings[count];
      if( activeSetting.filename.GetName().empty() ){
         count++;
         continue;
      }

      /* Select the track */
      SelectionStateChanger changer2{ selectionState, tracks };
      tr->SetSelected(true);

      // Export the data. "channels" are per track.
      ok = DoExport(plugin, formatIndex, parameters, activeSetting.filename, activeSetting.channels,
         activeSetting.t0, activeSetting.t1, true, activeSetting.tags, exporterFiles);
      
      if (ok == ExportResult::Stopped) {
         AudacityMessageDialog dlgMessage(
            nullptr,
            XO("Continue to export remaining files?"),
            XO("Export"),
            wxYES_NO | wxNO_DEFAULT | wxICON_WARNING);
         if (dlgMessage.ShowModal() != wxID_YES ) {
            // User decided not to continue - bail out!
            break;
         }
      }
      
      else if (ok != ExportResult::Success) {
         break;
      }
      // increment export counter
      count++;
   }
   
   
   return ok ;
}

ExportResult ExportAudioDialog::DoExport(const ExportPlugin& plugin,
                                         int formatIndex,
                                         const ExportProcessor::Parameters& parameters,
                                         const wxFileName& filename,
                                         int channels,
                                         double t0, double t1, bool selectedOnly,
                                         const Tags& tags,
                                         FilePaths& exportedFiles,
                                         AudacityProject *processedProject)
{
   wxFileName name;

   wxLogDebug(wxT("Doing multiple Export: File name \"%s\""), (filename.GetFullName()));
   wxLogDebug(wxT("Channels: %i, Start: %lf, End: %lf "), channels, t0, t1);
   if (selectedOnly)
      wxLogDebug(wxT("Selected Region Only"));
   else
      wxLogDebug(wxT("Whole Project"));

   wxFileName backup;
   if (mOverwriteExisting->GetValue() && filename.FileExists()) {
      name = filename;
      backup.Assign(name);

      int suffix = 0;
      do {
         backup.SetName(name.GetName() +
                           wxString::Format(wxT("%d"), suffix));
         ++suffix;
      }
      while (backup.FileExists());
      if (!::wxRenameFile(filename.GetFullPath(), backup.GetFullPath(), false))
         return ExportResult::Error;
   }
   else {
      name = filename;
      int i = 2;
      wxString base(name.GetName());
      while (name.FileExists()) {
         name.SetName(wxString::Format(wxT("%s-%d"), base, i++));
      }
   }

   bool success{false};
   const wxString fullPath{name.GetFullPath()};

   auto cleanup = finally( [&] {
      if (backup.IsOk()) {
         if ( success )
            // Remove backup
            ::wxRemoveFile(backup.GetFullPath());
         else {
            // Restore original
            ::wxRemoveFile(fullPath);
            ::wxRenameFile(backup.GetFullPath(), fullPath);
         }
      }
      else {
         if ( ! success )
            // Remove any new, and only partially written, file.
            ::wxRemoveFile(fullPath);
      }
   } );
   
   auto result = ExportResult::Error;
   ExportProgressUI::ExceptionWrappedCall([&]
   {
      const auto rate = mExportOptionsPanel->GetSampleRate();
      ExportTaskBuilder builder;
      builder.SetPlugin(&plugin, formatIndex)
         .SetParameters(parameters)
         .SetRange(t0, t1, selectedOnly)
         .SetTags(&tags)
         .SetNumChannels(channels)
         .SetFileName(fullPath)
         .SetSampleRate(rate);
      result = processedProject
         ? ExportProgressUI::Show(builder.Build(*processedProject), &mProject)
         : RunOrdinaryExport(builder, mProject, selectedOnly, t0, t1, rate);
   });

   success = result == ExportResult::Success || result == ExportResult::Stopped;

   if(success)
      exportedFiles.push_back(fullPath);
   
   return result;
}


