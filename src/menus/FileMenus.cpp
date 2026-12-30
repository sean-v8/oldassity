#include "../export/ExportStems.h"
#include "../CommonCommandFlags.h"
#include "FileNames.h"
#include "../LabelTrack.h"
#include "PluginManager.h"
#include "Prefs.h"
#include "Project.h"
#include "ProjectSettings.h"
#include "../ProjectFileManager.h"
#include "ProjectHistory.h"
#include "../ProjectManager.h"
#include "../ProjectWindows.h"
#include "../ProjectWindow.h"
#include "SelectFile.h"
#include "../TagsEditor.h"
#include "../SelectUtilities.h"
#include "UndoManager.h"
#include "ViewInfo.h"
#include "WaveTrack.h"
#include "../commands/CommandContext.h"
#include "../commands/CommandManager.h"
#include "RealtimeEffectList.h"
#include "RealtimeEffectState.h"
#include "Import.h"
#include "LinkedWav.h"
#include "toolbars/OperationsToolBar.h"
#include "BasicUI.h"
#include "ProjectFileIO.h"
#include "TrackWaveformPreview.h"
#include "SampleBlock.h"
#include <set>
#include "ProjectTimeSignature.h"
#include "AudacityException.h"
#include "../import/ImportRaw.h"
#include "AudacityMessageBox.h"
#include "../widgets/FileHistory.h"
#include "../widgets/MissingPluginsErrorDialog.h"
#include "wxPanelWrapper.h"

#include "ExportUtils.h"
#include "export/ExportProgressUI.h"
#include "export/ExportAudioDialog.h"

#include <wx/app.h>
#include <wx/checkbox.h>
#include <wx/choicdlg.h>
#include <wx/filedlg.h>
#include "wxArrayStringEx.h"
#include <wx/dialog.h>
#include <wx/spinctrl.h>
#include <wx/sizer.h>
#include <wx/filename.h>
#include <wx/menu.h>

#include "ExportPluginRegistry.h"
#include "ProjectRate.h"

// private helper classes and functions
namespace {

void DoExport(AudacityProject &project, const FileExtension &format)
{
   auto &tracks = TrackList::Get( project );

   wxString projectName = project.GetProjectName();

   // Prompt for file name and/or extension?
   bool bPromptingRequired = !project.mBatchMode ||
                             projectName.empty() ||
                             format.empty();

   if (bPromptingRequired) {
      if(ExportUtils::FindExportWaveTracks(tracks, false).empty())
      {
         ShowExportErrorDialog(
            XO("All audio is muted."), //":576"
            XO("Warning"),
            false);
         return;
      }
      ExportAudioDialog dialog(&ProjectWindow::Get(project),
                               project,
                               project.GetProjectName(),
                               format);
      while (dialog.ShowModal() == wxID_OK && !dialog.RunExport()) {
         // Keep the settings available if an export is cancelled or fails.
      }
   }
   else {
      // We either use a configured output path,
      // or we use the default documents folder - just as for exports.
      FilePath pathName = FileNames::FindDefaultPath(FileNames::Operation::MacrosOut);

      if (!FileNames::WritableLocationCheck(pathName, XO("Cannot proceed to export.")))
      {
          return;
      }
/*
      // If we've gotten to this point, we are in batch mode, have a file format,
      // and the project has either been saved or a file has been imported. So, we
      // want to use the project's path if it has been saved, otherwise use the
      // initial import path.
      FilePath pathName = !projectFileIO.IsTemporary() ?
                           wxPathOnly(projectFileIO.GetFileName()) :
                           project.GetInitialImportPath();
*/
      wxFileName fileName(pathName, projectName, format.Lower());

      // Append the "macro-output" directory to the path
      const wxString macroDir( "macro-output" );
      if (fileName.GetDirs().empty() || fileName.GetDirs().back() != macroDir) {
         fileName.AppendDir(macroDir);
      }

      wxString justName = fileName.GetName();
      wxString extension = fileName.GetExt();
      FilePath fullPath = fileName.GetFullPath();

      if (wxFileName::FileExists(fileName.GetPath())) {
         AudacityMessageBox(
            XO("Cannot create directory '%s'. \n"
               "File already exists that is not a directory"),
            Verbatim(fullPath));
         return;
      }
      fileName.Mkdir(0777, wxPATH_MKDIR_FULL); // make sure it exists

      int nChannels = tracks.Any().max(&Track::NChannels);
      auto [plugin, formatIndex] = ExportPluginRegistry::Get().FindFormat(format);
      if(plugin != nullptr)
      {
         auto editor = plugin->CreateOptionsEditor(formatIndex, nullptr);
         editor->Load(*gPrefs);
         
         auto builder = ExportTaskBuilder {}
            .SetParameters(ExportUtils::ParametersFromEditor(*editor))
            .SetSampleRate(ProjectRate::Get(project).GetRate())
            .SetPlugin(plugin)
            .SetFileName(fullPath)
            .SetNumChannels(nChannels)
            .SetRange(0.0, tracks.GetEndTime(), false);
         
         bool success = false;
         ExportProgressUI::ExceptionWrappedCall([&]
         {
            // We're in batch mode, the file does not exist already.
            // We really can proceed without prompting.
            const auto result = ExportProgressUI::Show(builder.Build(project));
            success = result == ExportResult::Success || result == ExportResult::Stopped;
         });
         
         if (success && !project.mBatchMode) {
            FileHistory::Global().Append(fullPath);
         }
      }
   }
}

void DoImport(const CommandContext &context, bool isRaw)
{
   auto &project = context.project;
   auto &trackFactory = WaveTrackFactory::Get( project );
   auto &window = ProjectWindow::Get( project );

   auto selectedFiles = ProjectFileManager::ShowOpenDialog(FileNames::Operation::Import);
   if (selectedFiles.size() == 0) {
      Importer::SetLastOpenType({});
      return;
   }

   // PRL:  This affects FFmpegImportPlugin::Open which resets the preference
   // to false.  Should it also be set to true on other paths that reach
   // AudacityProject::Import ?
   NewImportingSession.Write(false);

   selectedFiles.Sort(FileNames::CompareNoCase);

   auto cleanup = finally( [&] {

      Importer::SetLastOpenType({});
      window.DoZoomFit();
      window.HandleResize(); // Adjust scrollers for NEW track sizes.
   } );

   for (size_t ff = 0; ff < selectedFiles.size(); ff++) {
      wxString fileName = selectedFiles[ff];

      FileNames::UpdateDefaultPath(FileNames::Operation::Import, ::wxPathOnly(fileName));

      if (isRaw) {
         TrackHolders newTracks;

         ::ImportRaw(project, &window, fileName, &trackFactory, newTracks);

         if (newTracks.size() > 0) {
            ProjectFileManager::Get( project )
               .AddImportedTracks(fileName, std::move(newTracks));
         }
      }
      else {
         ProjectFileManager::Get( project ).Import(fileName);
      }
   }
}

// Menu handler functions

void OnNew(const CommandContext & )
{
   ( void ) ProjectManager::New();
}

void OnOpen(const CommandContext &context )
{
   auto &project = context.project;
   ProjectManager::OpenFiles(&project);

   int unavailablePlugins = 0;

   auto &trackList = TrackList::Get(project);
   for (auto track : trackList.Any<WaveTrack>())
   {
      auto& effects = RealtimeEffectList::Get(*track);
      effects.Visit([&unavailablePlugins](auto& state, bool)
         {
            const auto& ID = state.GetID();
            const PluginDescriptor* plug = PluginManager::Get().GetPlugin(ID);

            if (plug)
            {
               if (!PluginManager::IsPluginAvailable(*plug))
                  unavailablePlugins++;
            }
            else
            {
               unavailablePlugins++;
            }
         });
   }

   if (unavailablePlugins > 0)
   {
      MissingPluginsErrorDialog dlg(nullptr);
      dlg.ShowModal();
   }
}

// JKC: This is like OnClose, except it empties the project in place,
// rather than creating a new empty project (with new toolbars etc).
// It does not test for unsaved changes.
// It is not in the menus by default.  Its main purpose is/was for 
// developers checking functionality of ResetProjectToEmpty().
void OnProjectReset(const CommandContext &context)
{
   auto &project = context.project;
   ProjectManager::Get( project ).ResetProjectToEmpty();
}

void OnClose(const CommandContext &context )
{
   auto &project = context.project;
   auto &window = ProjectWindow::Get( project );
   ProjectFileManager::Get( project ).SetMenuClose(true);
   window.Close();
}

void OnStorageOptions(const CommandContext &context)
{
   wxArrayString choices;
   choices.Add(_("Compress embedded audio"));
   choices.Add(_("Compress preview and mix checkpoint audio"));
   choices.Add(_("Compress detailed sample block summaries"));
   choices.Add(_("Reclaim up to 16 MiB of free pages per save when supported"));
   wxMultiChoiceDialog dialog(&ProjectWindow::Get(context.project),
      _("Applies to future writes in saved OLP projects. Compressed projects require this version or newer, even after disabling compression."),
      _("Storage Options"), choices);
   const wxString keys[]{"/OLP/Audio", "/OLP/Preview", "/OLP/Summaries", "/OLP/Reclaim"};
   wxArrayInt selected;
   for (int i = 0; i < 4; ++i)
      if (gPrefs->ReadBool(keys[i], false))
         selected.Add(i);
   dialog.SetSelections(selected);
   if (dialog.ShowModal() != wxID_OK)
      return;
   selected = dialog.GetSelections();
   for (int i = 0; i < 4; ++i)
      gPrefs->Write(keys[i], selected.Index(i) != wxNOT_FOUND);
   gPrefs->Flush();
}

void OnClearIntermediate(const CommandContext &context)
{
   auto &project = context.project;
   if (auto *toolbar = OperationsToolBar::Get(project); toolbar && toolbar->IsRunning())
      return;
   const auto count = TrackWaveformPreview::ClearIntermediateAudio(project);
   AudacityMessageBox(XO("Released %zu preview stages. Waveforms and the last valid audio stage per track were kept. Save to release previously saved references.").Format(count),
      XO("Clear Intermediate Preview Audio"));
}

void OnReclaim(const CommandContext &context)
{
   if (auto *toolbar = OperationsToolBar::Get(context.project); toolbar && toolbar->IsRunning())
      return;
   int64_t released{};
   if (!ProjectFileIO::Get(context.project).ReclaimPages(&released))
      AudacityMessageBox(XO("Incremental reclamation is unavailable. Use a saved OLP created or rebuilt with incremental vacuum enabled."), XO("Project Storage"));
   else
      AudacityMessageBox(XO("Reclaimed %.2f MiB of free pages. File size can lag until the journal is checkpointed.").Format(released / 1048576.),
         XO("Project Storage"));
}

void OnProjectStorage(const CommandContext &context)
{
   auto &project = context.project;
   if (auto *toolbar = OperationsToolBar::Get(project); toolbar && toolbar->IsRunning()) {
      AudacityMessageBox(XO("Wait for the current operation to finish."), XO("Project Storage"));
      return;
   }
   BlockIDs tracks, preview, history;
   std::set<wxString> paths;
   int64_t linked{};
   InspectBlocks(TrackList::Get(project), [&](const SampleBlock &block) {
      const auto external = block.GetExternalAudioSource();
      if (!external.path.empty() && paths.insert(external.path).second)
         linked += external.bytes;
   }, &tracks);
   const auto ram = TrackWaveformPreview::InspectStorage(project,
      [&](long long id) { preview.insert(id); });
   UndoManager::Get(project).VisitStates([&](const UndoStackElem &entry) {
      if (auto list = TrackList::FindUndoTracks(entry))
         InspectBlocks(*list, [](const SampleBlock &) {}, &history);
   }, true);
   const auto info = ProjectFileIO::Get(project).MeasureStorage(tracks, preview, history);
   if (!info) {
      AudacityMessageBox(XO("Could not read project storage statistics."), XO("Project Storage"));
      return;
   }
   const auto size = [](int64_t n) {
      if (n >= 1073741824)
         return wxString::Format("%.2f GiB", n / 1073741824.0);
      if (n >= 1048576)
         return wxString::Format("%.2f MiB", n / 1048576.0);
      return wxString::Format("%.1f KiB", n / 1024.0);
   };
   const auto metadata = info->database - info->freePages - info->source - info->preview -
      info->history - info->other - info->summaries;
   const auto line = [&](const TranslatableString &label, int64_t value) {
      return label.Translation() + wxT("    ") + size(value) + wxT("\n");
   };
   const auto message = line(XO("Project database"), info->database) + wxT("\n") +
      line(XO("Embedded track audio"), info->source) +
      line(XO("Preview and mix audio (including saved previews)"), info->preview) +
      line(XO("Additional undo and redo audio"), info->history) +
      line(XO("Other retained audio"), info->other) +
      line(XO("Sample block summaries"), info->summaries) +
      line(XO("Project data and database overhead"), metadata) +
      line(XO("Free pages available for reuse"), info->freePages) + wxT("\n") +
      line(XO("Linked files on disk (whole files)"), linked) +
      line(XO("Preview waveform buffers in memory"), ram) + wxT("\n") +
      line(XO("PCM saved by compression"), info->pcmSavings) +
      line(XO("Summary data saved by compression"), info->summarySavings) +
      ProjectFileIO::PackingReport() + wxT("\n") +
      XO("Shared blocks count once. Database size excludes the separate journal.").Translation();
   AudacityMessageBox(Verbatim(message), XO("Project Storage"));
}

void OnCompact(const CommandContext &context)
{
   ProjectFileManager::Get(context.project).Compact();
}

void OnSave(const CommandContext &context )
{
   auto &project = context.project;
   auto &projectFileManager = ProjectFileManager::Get( project );
   projectFileManager.Save();
}

void OnSaveAs(const CommandContext &context )
{
   auto &project = context.project;
   auto &projectFileManager = ProjectFileManager::Get( project );
   projectFileManager.SaveAs();
}

void OnSaveCopy(const CommandContext &context )
{
   auto &project = context.project;
   auto &projectFileManager = ProjectFileManager::Get( project );
   projectFileManager.SaveCopy();
}

void OnExportMp3(const CommandContext &context)
{
   auto &project = context.project;
   DoExport(project, "MP3");
}

void OnExportWav(const CommandContext &context)
{
   auto &project = context.project;
   DoExport(project, "WAV");
}

void OnExportOgg(const CommandContext &context)
{
   auto &project = context.project;
   DoExport(project, "OGG");
}

void OnEditStemSyncNotes(const CommandContext &context)
{
   EditStemSyncNotes(context.project);
}

void OnExportStems(const CommandContext &context)
{
   ExportStems(context.project);
}

void OnExportAudio(const CommandContext &context)
{
   auto &project = context.project;
   DoExport(project, "");
}

void OnExportLabels(const CommandContext &context)
{
   auto &project = context.project;
   auto &tracks = TrackList::Get( project );
   auto &window = GetProjectFrame( project );

   /* i18n-hint: filename containing exported text from label tracks */
   wxString fName = _("labels.txt");
   auto trackRange = tracks.Any<const LabelTrack>();
   auto numLabelTracks = trackRange.size();

   if (numLabelTracks == 0) {
      AudacityMessageBox( XO("There are no label tracks to export.") );
      return;
   }
   else
      fName = (*trackRange.rbegin())->GetName();

   fName = SelectFile(FileNames::Operation::Export,
      XO("Export Labels As:"),
      wxEmptyString,
      fName,
      wxT("txt"),
      { FileNames::TextFiles },
      wxFD_SAVE | wxFD_OVERWRITE_PROMPT | wxRESIZE_BORDER,
      &window);

   if (fName.empty())
      return;

   // Move existing files out of the way.  Otherwise wxTextFile will
   // append to (rather than replace) the current file.

   if (wxFileExists(fName)) {
#ifdef __WXGTK__
      wxString safetyFileName = fName + wxT("~");
#else
      wxString safetyFileName = fName + wxT(".bak");
#endif

      if (wxFileExists(safetyFileName))
         wxRemoveFile(safetyFileName);

      wxRename(fName, safetyFileName);
   }

   wxTextFile f(fName);
   f.Create();
   f.Open();
   if (!f.IsOpened()) {
      AudacityMessageBox(
         XO( "Couldn't write to file: %s" ).Format( fName ) );
      return;
   }

   for (auto lt : trackRange)
      lt->Export(f);

   f.Write();
   f.Close();
}

class LinkedImportOptions final : public wxPanel
{
public:
   explicit LinkedImportOptions(wxWindow *parent) : wxPanel(parent)
   {
      mReference = new wxCheckBox(this, wxID_ANY, XO("Import WAV or FLAC by reference").Translation());
      mReference->SetValue(true);
      mOneTrack = new wxCheckBox(this, wxID_ANY, XO("Put files on one track").Translation());
      mLabelStarts = new wxCheckBox(this, wxID_ANY, XO("Use label starts").Translation());
      mLabelStarts->Enable(false);
      mNormalize = new wxCheckBox(this, wxID_ANY, XO("Peak normalize on import (dBFS)").Translation());
      mNormalize->SetValue(true);
      mTarget = new wxSpinCtrlDouble(this, wxID_ANY, {}, wxDefaultPosition,
         wxDefaultSize, wxSP_ARROW_KEYS, -145.0, 0.0, -0.02, 0.01);
      mTarget->SetDigits(2);
      mTarget->SetName(XO("Peak target (dBFS)").Translation());
      const auto refresh = [this](wxCommandEvent &) {
         mNormalize->Enable(mReference->GetValue());
         mOneTrack->Enable(mReference->GetValue());
         mLabelStarts->Enable(mReference->GetValue() && mOneTrack->GetValue());
         mTarget->Enable(mReference->GetValue() && mNormalize->GetValue());
      };
      mReference->Bind(wxEVT_CHECKBOX, refresh);
      mNormalize->Bind(wxEVT_CHECKBOX, refresh);
      mOneTrack->Bind(wxEVT_CHECKBOX, [this, refresh](wxCommandEvent &event) {
         if (event.IsChecked())
            mNormalize->SetValue(false);
         refresh(event);
      });
      auto *row = new wxBoxSizer(wxHORIZONTAL);
      row->Add(mReference, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 12);
      row->Add(mNormalize, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 8);
      row->Add(mTarget, 0, wxALIGN_CENTER_VERTICAL);
      auto *placement = new wxBoxSizer(wxHORIZONTAL);
      placement->Add(mOneTrack, 0, wxALIGN_CENTER_VERTICAL | wxRIGHT, 12);
      placement->Add(mLabelStarts, 0, wxALIGN_CENTER_VERTICAL);
      auto *layout = new wxBoxSizer(wxVERTICAL);
      layout->Add(row, 0, wxBOTTOM, 6);
      layout->Add(placement, 0);
      SetSizerAndFit(layout);
   }

   bool Reference() const { return mReference->GetValue(); }
   bool OneTrack() const { return Reference() && mOneTrack->GetValue(); }
   bool LabelStarts() const { return OneTrack() && mLabelStarts->GetValue(); }

   std::optional<double> Target() const
   {
      return mNormalize->GetValue() ? std::optional<double>{mTarget->GetValue()} : std::nullopt;
   }

private:
   wxCheckBox *mReference{};
   wxCheckBox *mOneTrack{};
   wxCheckBox *mLabelStarts{};
   wxCheckBox *mNormalize{};
   wxSpinCtrlDouble *mTarget{};
};

void ImportAudioWithOptions(AudacityProject &project, wxArrayString paths)
{
   auto &parent = GetProjectFrame(project);
   std::unique_ptr<FileDialogWrapper> filePicker;
   LinkedImportOptions *options = nullptr;
   if (paths.empty()) {
      const auto fileTypes = Importer::Get().GetFileTypes(
         {XO("WAV, RF64, Wave64 and FLAC"), {wxT("wav"), wxT("rf64"), wxT("w64"), wxT("flac")}, true});
      filePicker = std::make_unique<FileDialogWrapper>(
         &parent, XO("Select one or more files"),
         FileNames::FindDefaultPath(FileNames::Operation::Import), wxString{},
         fileTypes, wxFD_OPEN | wxFD_MULTIPLE | wxRESIZE_BORDER);
      auto &picker = *filePicker;
      picker.SetFilterIndex(Importer::SelectDefaultOpenType(fileTypes));
      picker.SetUserPaneCreator([](wxWindow *window, wxUIntPtr data) {
         auto &panel = *reinterpret_cast<LinkedImportOptions **>(data);
         panel = new LinkedImportOptions(window);
         auto *layout = new wxBoxSizer(wxVERTICAL);
         layout->Add(panel, 0, wxALL, 6);
         window->SetSizerAndFit(layout);
      }, reinterpret_cast<wxUIntPtr>(&options));
      if (picker.ShowModal() != wxID_OK)
         return;
      picker.GetPaths(paths);
      if (paths.empty())
         return;

      const auto &type = fileTypes[picker.GetFilterIndex()];
      Importer::SetDefaultOpenType(type);
      Importer::SetLastOpenType(type);
   }

   bool reference = true;
   bool oneTrack = false, labelStarts = false;
   std::optional<double> peakTarget;
   if (options) {
      reference = options->Reference();
      oneTrack = options->OneTrack();
      labelStarts = options->LabelStarts();
      peakTarget = options->Target();
   }
   else {
      wxDialog settings(&parent, wxID_ANY, XO("Audio Import Options").Translation());
      auto *optionsPanel = new LinkedImportOptions(&settings);
      auto *layout = new wxBoxSizer(wxVERTICAL);
      layout->Add(optionsPanel, 0, wxALL, 10);
      layout->Add(settings.CreateSeparatedButtonSizer(wxOK | wxCANCEL), 0, wxEXPAND | wxALL, 10);
      settings.SetSizerAndFit(layout);
      if (settings.ShowModal() != wxID_OK)
         return;
      reference = optionsPanel->Reference();
      oneTrack = optionsPanel->OneTrack();
      labelStarts = optionsPanel->LabelStarts();
      peakTarget = optionsPanel->Target();
   }
   filePicker.reset();
   auto resetType = finally([] { Importer::SetLastOpenType({}); });
   NewImportingSession.Write(false);
   auto &window = ProjectWindow::Get(project);
   const auto updateImportView = [&] {
      const auto &view = ViewInfo::Get(project);
      const auto fit = window.GetZoomOfToFit();
      if (fit > 0 && fit < view.GetZoom())
         window.DoZoomFit();
      else
         window.FixScrollbars();
      window.HandleResize();
   };
   paths.Sort(FileNames::CompareNoCase);
   if (oneTrack) {
      auto &tracks = TrackList::Get(project);
      const auto *labels = *tracks.Any<const LabelTrack>().begin();
      if (labelStarts && (!labels || static_cast<size_t>(labels->GetNumLabels()) != paths.size())) {
         AudacityMessageBox(XO("Use label starts requires one file per label on the first label track."),
            XO("Import Linked Audio"));
         return;
      }
      std::vector<LinkedAudioClipPlacement> files;
      for (size_t index = 0; index < paths.size(); ++index) {
         files.push_back({paths[index], labelStarts
            ? std::optional<double>{labels->GetLabel(index)->getT0()} : std::nullopt});
      }
      GuardedCall([&] {
         auto progress = BasicUI::MakeProgress(XO("Import Linked Audio"),
            XO("Linking audio files"), BasicUI::ProgressShowCancel);
         auto imported = ImportLinkedAudioClips(project, files, peakTarget, [&](double fraction) {
            return progress->Poll(fraction, 1.0) == BasicUI::ProgressResult::Success;
         });
         if (!imported)
            return;
         auto *track = *imported->Any<WaveTrack>().begin();
         track->SetName((labelStarts ? XO("Export Reference") : XO("Linked Audio")).Translation());
         track->OnProjectTempoChange(ProjectTimeSignature::Get(project).GetTempo());
         SelectUtilities::SelectNone(project);
         track->SetSelected(true);
         if (labelStarts || !(tracks.Any<PlayableTrack>() + &PlayableTrack::GetSolo).empty())
            track->SetMute(true);
         tracks.Append(std::move(*imported));
         ProjectHistory::Get(project).PushState(XO("Imported linked clips into one track"), XO("Import"));
         FileNames::UpdateDefaultPath(FileNames::Operation::Import, wxFileName(paths[0]).GetPath());
         updateImportView();
      });
      return;
   }
   for (const auto &path : paths) {
      const wxFileName source(path);
      const auto extension = source.GetExt().Lower();
      FileNames::UpdateDefaultPath(FileNames::Operation::Import, source.GetPath());
      if (!reference || (extension != "wav" && extension != "rf64" && extension != "w64" && extension != "flac")) {
         if (ProjectFileManager::Get(project).Import(path))
            updateImportView();
         continue;
      }

      TrackListHolder tracks;
      try {
         auto *toolbar = OperationsToolBar::Get(project);
         auto progress = toolbar ? toolbar->StartEffectProgress(XO("Importing Audio by Reference"),
            Verbatim(source.GetFullName()), BasicUI::ProgressShowCancel, true) : nullptr;
         if (!progress) {
            AudacityMessageBox(XO("The Operations toolbar is busy. Try again when the current operation finishes."));
            break;
         }
         tracks = ImportLinkedWav(project, path, peakTarget, [&](double fraction) {
            constexpr unsigned steps = 1000;
            return progress->Poll(fraction * steps, steps) == BasicUI::ProgressResult::Success;
         });
      }
      catch (const SimpleMessageBoxException &error) {
         AudacityMessageBox(error.ErrorMessage(), XO("Linked WAV"),
            wxOK | wxCENTRE | wxICON_ERROR);
         break;
      }

      if (!tracks)
         break;
      const auto tempo = ProjectTimeSignature::Get(project).GetTempo();
      for (auto track : *tracks)
         track->OnProjectTempoChange(tempo);

      ProjectFileManager::Get(project).AddImportedTracks(path, {std::move(tracks)});
      updateImportView();
      const auto directory = wxFileName(path).GetPath();
      FileNames::UpdateDefaultPath(FileNames::Operation::Import, directory);
      gPrefs->Write(wxT("/Directories/LastLinkedWavImport"), directory);
      gPrefs->Flush();
   }
}

void OnImport(const CommandContext &context)
{
   ImportAudioWithOptions(context.project, {});
}

void OnLocateLinkedAudio(const CommandContext &context)
{
   auto &project = context.project;
   auto &parent = GetProjectFrame(project);
   auto sources = GetLinkedAudioPaths(project);
   sources.Sort(FileNames::CompareNoCase);
   if (sources.empty()) {
      AudacityMessageBox(XO("This project has no linked audio."), XO("Locate Linked Audio"));
      return;
   }

   wxMultiChoiceDialog choose(&parent, _("Choose the linked sources to replace."),
      _("Locate Linked Audio"), sources);
   wxArrayInt missing;
   for (size_t index = 0; index < sources.size(); ++index)
      if (!wxFileExists(sources[index]))
         missing.Add(static_cast<int>(index));
   choose.SetSelections(missing);
   if (choose.ShowModal() != wxID_OK || choose.GetSelections().empty())
      return;

   auto selected = choose.GetSelections();
   std::sort(selected.begin(), selected.end());
   const auto directory = wxFileName{ProjectFileIO::Get(project).GetFileName()}.GetPath();
   std::vector<std::pair<FilePath, FilePath>> replacements;
   wxArrayString proposed;
   for (const auto index : selected) {
      const auto &source = sources[index];
      const auto sibling = wxFileName{directory, wxFileName{source}.GetFullName()}.GetFullPath();
      if (directory.empty() || wxFileExists(source) || !wxFileExists(sibling) ||
          proposed.Index(sibling) != wxNOT_FOUND) {
         replacements.clear();
         break;
      }
      proposed.Add(sibling);
      replacements.emplace_back(source, sibling);
   }

   auto describe = [&] {
      wxString mapping;
      for (const auto &[source, replacement] : replacements)
         mapping += wxFileName(source).GetFullName() + wxT(" → ") +
            replacement + wxT("\n");
      return mapping;
   };

   if (!replacements.empty() &&
       AudacityMessageBox(XO("Use these audio files beside the project?\n\n%s").Format(describe()),
          XO("Locate Linked Audio"), wxYES_NO | wxNO_DEFAULT, &parent) != wxYES)
      replacements.clear();

   if (replacements.empty()) {
      wxFileDialog picker(&parent, _("Choose replacement audio files"), directory, {},
         _("Linked audio files (*.wav;*.rf64;*.w64;*.flac)|*.wav;*.rf64;*.w64;*.flac|All files|*"),
         wxFD_OPEN | wxFD_MULTIPLE | wxFD_FILE_MUST_EXIST);
      if (picker.ShowModal() != wxID_OK)
         return;

      wxArrayString paths;
      picker.GetPaths(paths);
      if (paths.size() != selected.size()) {
         AudacityMessageBox(XO("Choose one replacement file for each selected linked source."),
            XO("Locate Linked Audio"));
         return;
      }

      paths.Sort(FileNames::CompareNoCase);
      for (size_t index = 0; index < paths.size(); ++index)
         replacements.emplace_back(sources[selected[index]], paths[index]);
      if (AudacityMessageBox(XO("Use these replacements?\n\n%s").Format(describe()),
             XO("Locate Linked Audio"), wxYES_NO | wxNO_DEFAULT, &parent) != wxYES)
         return;
   }

   GuardedCall([&] {
      auto progress = BasicUI::MakeProgress(XO("Locate Linked Audio"),
         XO("Checking replacement files"),
         BasicUI::ProgressShowCancel | BasicUI::ProgressHideTime);
      if (!RelinkAudioSources(project, replacements, [&](double fraction) {
             return progress->Poll(fraction, 1.0) == BasicUI::ProgressResult::Success;
          }))
         return;
      ProjectHistory::Get(project).PushState(XO("Relinked audio sources"), XO("Relink Audio"));
      ProjectWindow::Get(project).RedrawProject();
   });
}

void OnImportLabels(const CommandContext &context)
{
   auto &project = context.project;
   auto &trackFactory = WaveTrackFactory::Get( project );
   auto &tracks = TrackList::Get( project );
   auto &window = ProjectWindow::Get( project );

   wxString fileName =
       SelectFile(FileNames::Operation::Open,
         XO("Select a text file containing labels"),
         wxEmptyString,     // Path
         wxT(""),       // Name
         wxT("txt"),   // Extension
         { FileNames::TextFiles, FileNames::AllFiles },
         wxRESIZE_BORDER,        // Flags
         &window);    // Parent

   if (!fileName.empty()) {
      wxTextFile f;

      f.Open(fileName);
      if (!f.IsOpened()) {
         AudacityMessageBox(
            XO("Could not open file: %s").Format( fileName ) );
         return;
      }

      auto newTrack = std::make_shared<LabelTrack>();
      wxString sTrackName;
      wxFileName::SplitPath(fileName, NULL, NULL, &sTrackName, NULL);
      newTrack->SetName(sTrackName);

      newTrack->Import(f);

      SelectUtilities::SelectNone( project );
      newTrack->SetSelected(true);
      tracks.Add( newTrack );

      ProjectHistory::Get( project ).PushState(
         XO("Imported labels from '%s'").Format( fileName ),
            XO("Import Labels"));

      window.DoZoomFit();
   }
}

void OnImportRaw(const CommandContext &context)
{
   DoImport(context, true);
}

void OnExit(const CommandContext &WXUNUSED(context) )
{
   // Simulate the application Exit menu item
   wxCommandEvent evt{ wxEVT_MENU, wxID_EXIT };
   wxTheApp->ProcessEvent( evt );
}

void OnExportFLAC(const CommandContext &context)
{
   DoExport(context.project, "FLAC");
}

// Menu definitions

using namespace MenuTable;

BaseItemSharedPtr FileMenu()
{
   using Options = CommandManager::Options;

   static BaseItemSharedPtr menu{
   Menu( wxT("File"), XXO("&File"),
      Section( "Basic",
         /*i18n-hint: "New" is an action (verb) to create a NEW project*/
         Command( wxT("New"), XXO("&New"), OnNew,
            AudioIONotBusyFlag(), wxT("Ctrl+N") ),

         /*i18n-hint: (verb)*/
         Command( wxT("Open"), XXO("&Open..."), OnOpen,
            AudioIONotBusyFlag(), wxT("Ctrl+O") ),

   #ifdef EXPERIMENTAL_RESET
         // Empty the current project and forget its name and path.  DANGEROUS
         // It's just for developers.
         // Do not translate this menu item (no XXO).
         // It MUST not be shown to regular users.
         Command( wxT("Reset"), XXO("&Dangerous Reset..."), OnProjectReset,
            AudioIONotBusyFlag() ),
   #endif

   /////////////////////////////////////////////////////////////////////////////

         Menu( wxT("Recent"),
   #ifdef __WXMAC__
            /* i18n-hint: This is the name of the menu item on Mac OS X only */
            XXO("Open Recent")
   #else
            /* i18n-hint: This is the name of the menu item on Windows and Linux */
            XXO("Recent &Files")
   #endif
            ,
            Special( wxT("PopulateRecentFilesStep"),
            [](AudacityProject &, wxMenu &theMenu){
               // Recent Files and Recent Projects menus
               auto &history = FileHistory::Global();
               history.UseMenu( &theMenu );

               wxWeakRef<wxMenu> recentFilesMenu{ &theMenu };
               wxTheApp->CallAfter( [=] {
                  // Bug 143 workaround.
                  // The bug is in wxWidgets.  For a menu that has scrollers,
                  // the scrollers have an ID of 0 (not wxID_NONE which is -3).
                  // Therefore wxWidgets attempts to find a help string. See
                  // wxFrameBase::ShowMenuHelp(int menuId)
                  // It finds a bogus automatic help string of "Recent &Files"
                  // from that submenu.
                  // So we set the help string for command with Id 0 to empty.
                  if ( recentFilesMenu )
                     recentFilesMenu->GetParent()->SetHelpString( 0, "" );
               } );
            } )
         ),

   /////////////////////////////////////////////////////////////////////////////

         Command( wxT("Close"), XXO("&Close"), OnClose,
            AudioIONotBusyFlag(), wxT("Ctrl+W") )
      ),

      Section( "Save",
         Menu( wxT("Save"), XXO("&Save Project"),
            Command( wxT("Save"), XXO("&Save Project"), OnSave,
               AudioIONotBusyFlag(), wxT("Ctrl+S") ),
            Command( wxT("SaveAs"), XXO("Save Project &As..."), OnSaveAs,
               AudioIONotBusyFlag() ),
            Command( wxT("SaveCopy"), XXO("&Backup Project..."), OnSaveCopy,
               AudioIONotBusyFlag() )
         ),
         Command( wxT("ProjectStorage"), XXO("Project Storage..."), OnProjectStorage,
            AudioIONotBusyFlag() ),
         Command( wxT("StorageOptions"), XXO("Storage Options..."), OnStorageOptions,
            AudioIONotBusyFlag() ),
         Command( wxT("ClearIntermediate"), XXO("Clear Intermediate Preview Audio"), OnClearIntermediate,
            AudioIONotBusyFlag() ),
         Command( wxT("ReclaimPages"), XXO("Reclaim Free Space (16 MiB)"), OnReclaim,
            AudioIONotBusyFlag() ),
         Command( wxT("Compact"), XXO("Co&mpact Project..."), OnCompact,
            AudioIONotBusyFlag() )
      ),

      Section( "Import-Export",
         Command( wxT("Export"), XXO("&Export Audio..."), OnExportAudio,
            AudioIONotBusyFlag() | WaveTracksExistFlag(), wxT("Ctrl+Shift+E") ),
              
         Command(wxT("EditStemSyncNotes"), XXO("Show &Notes Panel"),
            OnEditStemSyncNotes, AudioIONotBusyFlag()),
         Command(wxT("ExportStems"), XXO("Export Stems..."),
            OnExportStems,
            AudioIONotBusyFlag() | WaveTracksExistFlag()),

         Menu( wxT("ExportOther"), XXO("Export Other"),
            Command( wxT("ExportLabels"), XXO("Export &Labels..."),
               OnExportLabels,
               AudioIONotBusyFlag() | LabelTracksExistFlag() )
         ),

         Menu( wxT("Import"), XXO("&Import"),
            Command( wxT("ImportAudio"), XXO("&Audio..."), OnImport,
               AudioIONotBusyFlag(), wxT("Ctrl+Shift+I") ),
            Command( wxT("LocateLinkedAudio"), XXO("Locate Linked Audio..."), OnLocateLinkedAudio,
               AudioIONotBusyFlag() | WaveTracksExistFlag() ),
            Command( wxT("ImportLabels"), XXO("&Labels..."), OnImportLabels,
               AudioIONotBusyFlag() ),
            Command( wxT("ImportRaw"), XXO("&Raw Data..."), OnImportRaw,
               AudioIONotBusyFlag() )
         )
      ),

      Section( "Exit",
         // On the Mac, the Exit item doesn't actually go here...wxMac will
         // pull it out
         // and put it in the Audacity menu for us based on its ID.
         /* i18n-hint: (verb) It's item on a menu. */
         Command( wxT("Exit"), XXO("E&xit"), OnExit,
            AlwaysEnabledFlag, wxT("Ctrl+Q") )
      )
   ) };
   return menu;
}

AttachedItem sAttachment1{
   wxT(""),
   Indirect(FileMenu())
};

BaseItemSharedPtr HiddenFileMenu()
{
   static BaseItemSharedPtr menu
   {
      ConditionalItems( wxT("HiddenFileItems"),
         []()
         {
            // Ensures that these items never appear in a menu, but
            // are still available to scripting
            return false;
         },
         Menu( wxT("HiddenFileMenu"), XXO("Hidden File Menu"),
            Command( wxT("ExportFLAC"), XXO("Export as FLAC"),
               OnExportFLAC,
               AudioIONotBusyFlag() )
         )
      )
   };
   return menu;
}

AttachedItem sAttachment2{
   wxT(""),
   Indirect(HiddenFileMenu())
};

BaseItemSharedPtr ExtraExportMenu()
{
   static BaseItemSharedPtr menu{
      Section( "Import-Export",
         Menu( wxT("Export"), XXO("&Export"),
            // Enable Export audio commands only when there are audio tracks.
            Command( wxT("ExportMp3"), XXO("Export as MP&3"), OnExportMp3,
               AudioIONotBusyFlag() | WaveTracksExistFlag() ),
            Command( wxT("ExportWav"), XXO("Export as &WAV"), OnExportWav,
               AudioIONotBusyFlag() | WaveTracksExistFlag() ),
            Command( wxT("ExportOgg"), XXO("Export as &OGG"), OnExportOgg,
               AudioIONotBusyFlag() | WaveTracksExistFlag() ),
            Command( wxT("ExportFLAC"), XXO("Export as FLAC"),
               OnExportFLAC,
               AudioIONotBusyFlag() )
        ))};
   return menu;
}

AttachedItem sAttachment3{
   wxT("Optional/Extra/Part1"),
   Indirect( ExtraExportMenu() )
};

}

void ProjectFileManager::ImportAudioWithOptions(AudacityProject &project, wxArrayString paths)
{
   if (!paths.empty())
      ::ImportAudioWithOptions(project, std::move(paths));
}
