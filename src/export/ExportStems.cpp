#include "ExportStems.h"
#include "../TrackPanel.h"
#include <wx/panel.h>
#include <wx/stattext.h>

#include "../LabelTrack.h"
#include "../ProjectWindows.h"
#include "../ProjectWindow.h"
#include "../ProjectFileManager.h"
#include "Project.h"
#include "ProjectHistory.h"
#include "UndoManager.h"
#include "XMLAttributeValueView.h"
#include "XMLWriter.h"
#include "LinkedWav.h"
#include "../toolbars/OperationsToolBar.h"
#include "../effects/EBUR128.h"
#include "../effects/Invert.h"
#include "RealtimeEffectList.h"
#include "RealtimeEffectState.h"
#include "AudacityException.h"
#include "OldassityMessageBox.h"
#include "AudioIOBase.h"
#include "BasicUI.h"
#include "FileFormats.h"
#include "FileNames.h"
#include "Mix.h"
#include "ProjectFileIO.h"
#include "ProjectRate.h"
#include "Prefs.h"
#include "StretchingSequence.h"
#include "WaveTrack.h"
#include "WaveClip.h"
#include "SampleBlock.h"
#include "Sequence.h"

#include <wx/base64.h>
#include <wx/textctrl.h>
#include <wx/utils.h>
#include <wx/file.h>
#include <wx/log.h>
#include <wx/filename.h>
#include <wx/frame.h>
#include <wx/button.h>
#include <wx/checkbox.h>
#include <wx/choice.h>
#include <wx/filepicker.h>
#include <wx/regex.h>
#include <wx/sizer.h>
#include <wx/spinctrl.h>
#include <wx/stattext.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <vector>

#ifndef _WIN32
#include <sys/stat.h>
#endif

namespace {
using Frame = long long;
struct Span { Frame begin, end; };
constexpr size_t blockSize = 8192;

struct SyncNotes final : ClientData::Base
{
   wxString text, clockHistory;

   static SyncNotes &Get(AudacityProject &project)
   {
      static const AttachedProjectObjects::RegisteredFactory key{
         [](AudacityProject &) { return std::make_shared<SyncNotes>(); }};
      return project.AttachedObjects::Get<SyncNotes &>(key);
   }
};

static ProjectFileIORegistry::AttributeWriterEntry syncNotesWriter{
   [](const AudacityProject &project, XMLWriter &writer) {
      const auto &notes = SyncNotes::Get(const_cast<AudacityProject &>(project)).text;
      const auto &history = SyncNotes::Get(const_cast<AudacityProject &>(project)).clockHistory;
      if (!history.empty()) {
         const auto bytes = history.utf8_str();
         writer.WriteAttr("oldassity-recorder-sync", wxBase64Encode(bytes.data(), bytes.length()));
      }
      if (!notes.empty()) {
         const auto utf8 = notes.utf8_str();
         writer.WriteAttr("oldassity-sync-notes", wxBase64Encode(utf8.data(), utf8.length()));
      }
   }};

static ProjectFileIORegistry::AttributeReaderEntries syncNotesReader{
   &SyncNotes::Get, {
      {"oldassity-recorder-sync", [](SyncNotes &notes, auto value) {
         const auto utf8 = wxBase64Decode(value.ToWString());
         notes.clockHistory = utf8.IsEmpty() ? wxString{} : wxString::FromUTF8(
            static_cast<const char *>(utf8.GetData()), utf8.GetDataLen());
      }},
      {"oldassity-sync-notes", [](SyncNotes &notes, auto value) {
         const auto utf8 = wxBase64Decode(value.ToWString());
         notes.text = utf8.IsEmpty() ? wxString{} : wxString::FromUTF8(
            static_cast<const char *>(utf8.GetData()), utf8.GetDataLen());
      }}
   }};

struct SyncNotesRestorer final : UndoStateExtension
{
   explicit SyncNotesRestorer(AudacityProject &project)
      : text{SyncNotes::Get(project).text}, history{SyncNotes::Get(project).clockHistory} {}
   void RestoreUndoRedoState(AudacityProject &project) override
   {
      SyncNotes::Get(project).text = text;
      SyncNotes::Get(project).clockHistory = history;
   }
   wxString text, history;
};

static UndoRedoExtensionRegistry::Entry syncNotesUndo{
   [](AudacityProject &project) { return std::make_shared<SyncNotesRestorer>(project); }};

struct StemSection
{
   Span source;
   Span fadeRun;
   Frame destination{};
   std::vector<wxString> paths;
};

struct StemOptions
{
   bool cut{}, normalize{}, balance{};
   double peakDb{};
   Frame fadeFrames{};
   int rate{}, encoding{};
   wxString directory;
   bool replace{}, trash{};
   bool exportStereo{}, bySection{};
   std::vector<StemSection> sections;
   bool projectEffectsEnabled{true};
};

StemOptions GetStemOptions(wxWindow &parent, int defaultRate,
   const wxString &directory, bool hasLabels, size_t stereoTracks)
{
   const bool hasStereo = stereoTracks != 0;
   wxDialog dialog(&parent, wxID_ANY, XO("Export Stems").Translation());
   auto *layout = new wxBoxSizer(wxVERTICAL);
   auto *grid = new wxFlexGridSizer(2, 8, 10);
   grid->AddGrowableCol(1);
   const auto checkbox = [&](const TranslatableString &label, const wxString &key) {
      auto *control = new wxCheckBox(&dialog, wxID_ANY, label.Translation());
      control->SetValue(gPrefs->ReadBool("/StemExport/" + key, true));
      grid->Add(control, 0, wxALIGN_CENTER_VERTICAL);
      return control;
   };
   const auto label = [&](const TranslatableString &text) {
      grid->Add(new wxStaticText(&dialog, wxID_ANY, text.Translation()),
         0, wxALIGN_CENTER_VERTICAL);
   };
   const auto decimal = [&](const TranslatableString &name, double minimum,
      double maximum, double value) {
      auto *control = new wxSpinCtrlDouble(&dialog, wxID_ANY, {}, wxDefaultPosition,
         wxDefaultSize, wxSP_ARROW_KEYS, minimum, maximum, value, 0.01);
      control->SetName(name.Translation());
      control->SetDigits(2);
      grid->Add(control, 0, wxEXPAND);
      return control;
   };

   auto *cut = checkbox(XO("Cut at label boundaries"), "Cut");
   if (!hasLabels)
      cut->SetValue(false);
   cut->Enable(hasLabels);
   grid->AddSpacer(1);
   auto *bySection = checkbox(XO("Export numbered sections, skipping empty stems"), "BySection");
   bySection->SetValue(hasLabels && gPrefs->ReadBool("/StemExport/BySection", false));
   bySection->Enable(hasLabels);
   grid->AddSpacer(1);
   auto *fades = checkbox(XO("Apply fades (seconds)"), "Fades");
   auto *seconds = decimal(XO("Fade duration (seconds)"), 0.0, 3600.0,
      gPrefs->ReadDouble("/StemExport/FadeSeconds", 3.0));
   auto *normalize = checkbox(XO("Normalize peaks (dBFS)"), "Normalize");
   auto *peak = decimal(XO("Peak target (dBFS)"), -145.0, 0.0,
      gPrefs->ReadDouble("/StemExport/PeakDb", -0.02));
   auto *balance = checkbox(XO("Balance stereo pairs"), "Balance");
   grid->AddSpacer(1);
   auto *exportStereo = new wxCheckBox(&dialog, wxID_ANY, XO("Export stereo tracks").Translation());
   exportStereo->SetValue(stereoTracks == 1);
   exportStereo->Enable(hasStereo);
   grid->Add(exportStereo, 0, wxALIGN_CENTER_VERTICAL);
   grid->AddSpacer(1);
   label(XO("Export location"));
   auto *location = new wxDirPickerCtrl(&dialog, wxID_ANY, directory,
      XO("Choose the stem export folder").Translation(), wxDefaultPosition,
      wxSize(360, -1), wxDIRP_USE_TEXTCTRL | wxDIRP_DIR_MUST_EXIST);
   location->SetName(XO("Export location").Translation());
   if (auto *text = location->GetTextCtrl())
      text->ChangeValue(directory);
   grid->Add(location, 0, wxEXPAND);
   label(XO("Sample rate (Hz)"));
   std::vector<int> rates(AudioIOBase::StandardRates,
      AudioIOBase::StandardRates + AudioIOBase::NumStandardRates);
   if (!std::binary_search(rates.begin(), rates.end(), defaultRate))
      rates.insert(std::lower_bound(rates.begin(), rates.end(), defaultRate), defaultRate);
   wxArrayString rateChoices;
   for (auto value : rates)
      rateChoices.Add(wxString::Format("%d", value));
   auto *rate = new wxChoice(&dialog, wxID_ANY, wxDefaultPosition, wxDefaultSize, rateChoices);
   rate->SetSelection(std::lower_bound(rates.begin(), rates.end(), defaultRate) - rates.begin());
   rate->SetName(XO("Sample rate (Hz)").Translation());
   grid->Add(rate, 0, wxEXPAND);
   label(XO("Sample encoding"));
   const wxString encodings[]{XO("24-bit PCM").Translation(), XO("32-bit float").Translation()};
   auto *encoding = new wxChoice(&dialog, wxID_ANY, wxDefaultPosition, wxDefaultSize, 2, encodings);
   encoding->SetName(XO("Sample encoding").Translation());
   encoding->SetSelection(gPrefs->ReadBool("/StemExport/Float", false) ? 1 : 0);
   grid->Add(encoding, 0, wxEXPAND);
   auto *replace = checkbox(XO("Replace project audio with linked stems"), "Replace");
   replace->SetValue(gPrefs->ReadBool("/StemExport/Replace", false));
   grid->AddSpacer(1);
#ifdef __linux__
   auto *trash = new wxCheckBox(&dialog, wxID_ANY,
      XO("Offer to move original audio to Trash after saving").Translation());
   grid->Add(trash, 0, wxALIGN_CENTER_VERTICAL);
   grid->AddSpacer(1);
#endif
   layout->Add(grid, 1, wxEXPAND | wxALL, 12);
   layout->Add(dialog.CreateSeparatedButtonSizer(wxOK | wxCANCEL), 0, wxEXPAND | wxALL, 12);
   const auto refresh = [&] {
      seconds->Enable(fades->GetValue());
      peak->Enable(normalize->GetValue());
      balance->Enable(normalize->GetValue() && hasStereo);
#ifdef __linux__
      trash->Enable(replace->GetValue());
#endif
   };
   for (auto *control : {cut, fades, normalize, replace})
      control->Bind(wxEVT_CHECKBOX, [&](wxCommandEvent &) { refresh(); });
   refresh();
   dialog.SetSizerAndFit(layout);
   if (dialog.ShowModal() != wxID_OK)
      return {};
   const auto outputRate = rates[rate->GetSelection()];
   if (hasLabels)
      gPrefs->Write("/StemExport/Cut", cut->GetValue());
   if (hasLabels)
      gPrefs->Write("/StemExport/BySection", bySection->GetValue());
   gPrefs->Write("/StemExport/Fades", fades->GetValue());
   gPrefs->Write("/StemExport/FadeSeconds", seconds->GetValue());
   gPrefs->Write("/StemExport/Normalize", normalize->GetValue());
   gPrefs->Write("/StemExport/PeakDb", peak->GetValue());
   if (hasStereo && normalize->GetValue())
      gPrefs->Write("/StemExport/Balance", balance->GetValue());
   gPrefs->Write("/StemExport/Float", encoding->GetSelection() == 1);
   gPrefs->Write("/StemExport/Replace", replace->GetValue());
   gPrefs->Flush();
   return {cut->GetValue(), normalize->GetValue(),
      normalize->GetValue() && hasStereo && balance->GetValue(), peak->GetValue(),
      fades->GetValue() ? std::llround(seconds->GetValue() * outputRate) : 0,
      outputRate, encoding->GetSelection() == 1 ? SF_FORMAT_FLOAT : SF_FORMAT_PCM_24,
      location->GetTextCtrl() ? location->GetTextCtrl()->GetValue() : location->GetPath(),
      replace->GetValue(),
#ifdef __linux__
      replace->GetValue() && trash->GetValue(),
#else
      false,
#endif
      exportStereo->GetValue(), bySection->GetValue(), {}
   };
}

struct Cancelled {};
struct ExportError { TranslatableString message; };

class OutputFiles
{
public:
   explicit OutputFiles(const std::set<wxString> &replace) : mReplace{replace} {}

   ~OutputFiles()
   {
      for (auto it = mFiles.rbegin(); it != mFiles.rend(); ++it) {
         if (it->installed && !mDone)
            wxRemoveFile(it->path);
         if (!it->backup.empty()) {
            if (mDone)
               wxRemoveFile(it->backup);
            else if (!wxRenameFile(it->backup, it->path, false))
               wxLogWarning(XO("Could not restore %s. The previous file is at %s.")
                  .Format(it->path, it->backup).Translation());
         }
         if (wxFileExists(it->staged))
            wxRemoveFile(it->staged);
      }
   }

   void Create(wxFile &file, const wxString &path)
   {
      auto &entry = mFiles.emplace_back();
      entry.path = path;
      entry.staged = TempFile(path);
      if (!file.Open(entry.staged, wxFile::write))
         throw ExportError{XO("Could not create %s.").Format(path)};
   }

   void Install()
   {
      for (auto &entry : mFiles) {
         if (wxFileExists(entry.path)) {
            if (!mReplace.count(entry.path))
               throw ExportError{XO("%s appeared during export.").Format(entry.path)};
            const auto backup = TempFile(entry.path);
            if (!wxRenameFile(entry.path, backup, true)) {
               wxRemoveFile(backup);
               throw ExportError{XO("Could not set aside %s.").Format(entry.path)};
            }
            entry.backup = backup;
         }
         if (!wxRenameFile(entry.staged, entry.path, false))
            throw ExportError{XO("Could not install %s.").Format(entry.path)};
         entry.installed = true;
      }
   }

   void Commit() { mDone = true; }

private:
   static wxString TempFile(const wxString &path)
   {
      const auto prefix = wxFileName(wxFileName(path).GetPath(), ".oldassity-stems-").GetFullPath();
      const auto temporary = wxFileName::CreateTempFileName(prefix);
      if (temporary.empty())
         throw ExportError{XO("Could not create a temporary file for %s.").Format(path)};
      return temporary;
   }

   struct Entry { wxString path, staged, backup; bool installed{}; };
   std::vector<Entry> mFiles;
   const std::set<wxString> &mReplace;
   bool mDone{};
};

wxString StemName(wxString name, size_t channel, size_t channels)
{
   for (const auto ch : wxString{"/\\:*?\"<>|"})
      name.Replace(wxString(ch), "_");
   name.Replace("\n", " ");
   name.Replace("\r", " ");
   name.Trim().Trim(false);
   if (name.empty())
      name = XO("Track").Translation();
   if (channels == 2) {
      wxRegEx numberedPair(wxT("^([0-9]+)-([0-9]+)[[:space:]]+([^[:space:]].*)$"));
      if (numberedPair.Matches(name)) {
         const auto number = numberedPair.GetMatch(name, channel + 1);
         name = number + " " + numberedPair.GetMatch(name, 3);
      }
      name += channel == 0 ? " L" : " R";
   }
   return name + ".wav";
}

std::vector<Span> KeptSpans(const std::vector<Frame> &cuts, Frame end)
{
   std::vector<Span> spans;
   for (size_t index = 0; index < cuts.size(); index += 2) {
      const auto stop = index + 1 < cuts.size() ? cuts[index + 1] : end;
      if (cuts[index] < stop)
         spans.push_back({cuts[index], stop});
   }
   return spans;
}

wxString SyncText(const std::vector<Span> &spans, const wxString &alignments)
{
   wxString text = alignments;
   if (!text.empty() && !spans.empty())
      text += "\n~~~~~~~~~~\n\n";
   int startWidth{}, endWidth{};
   for (const auto span : spans) {
      startWidth = std::max(startWidth, static_cast<int>(wxString::Format("%lld", span.begin).length()));
      endWidth = std::max(endWidth, static_cast<int>(wxString::Format("%lld", span.end).length()));
   }
   const auto setWidth = wxString::Format("s%llu",
      static_cast<unsigned long long>(spans.size())).length();
   for (size_t index = 0; index < spans.size(); ++index) {
      if (spans.size() > 1) {
         const auto set = wxString::Format("s%llu", static_cast<unsigned long long>(index + 1));
         text += set + wxString(' ', setWidth - set.length() + 1);
      }
      text += wxString::Format("cuts %*lld - %*lld\n",
         startWidth, spans[index].begin, endWidth, spans[index].end);
   }

   if (spans.size() > 1) {
      text += "\nsetbreaks @ ";
      Frame elapsed{};
      for (size_t index = 0; index + 1 < spans.size(); ++index) {
         elapsed += spans[index].end - spans[index].begin;
         if (index)
            text += ", ";
         text += wxString::Format("%lld", elapsed);
      }
      text += "\n";
   }
   return text;
}

double Fade(Frame frame, Frame spanLength, Frame fadeLength)
{
   const auto length = std::min(fadeLength, spanLength / 2);
   if (fadeLength <= 0)
      return 1.0;
   if (length < 1)
      return spanLength <= 1 ? 0.0 : 1.0;
   return std::min({1.0, static_cast<double>(frame) / length,
      static_cast<double>(spanLength - 1 - frame) / length});
}

std::set<wxString> LinkedSources(const WaveTrack &track)
{
   std::set<wxString> paths;
   for (const auto &channel : track.Channels())
      for (const auto *clip : channel->GetTrack().GetAllClips())
         for (const auto &block : clip->GetSequence(0)->GetBlockArray()) {
            const auto path = block.sb->GetExternalAudioPath();
            if (!path.empty())
               paths.insert(path);
         }
   return paths;
}

#ifdef __linux__
void OfferToTrashSources(AudacityProject &project, const std::vector<ExternalAudioSource> &sources)
{
   if (sources.empty())
      return;

   std::set<wxString> stillLinked;
   for (const auto &open : AllProjects{})
      for (const auto *track : TrackList::Get(*open).Any<WaveTrack>())
         stillLinked.merge(LinkedSources(*track));

   const auto unchanged = [](const ExternalAudioSource &source) {
      const wxFileName file(source.path);
      const auto bytes = file.GetSize();
      const auto modified = file.GetModificationTime();
      return file.IsAbsolute() && source.bytes > 0 && bytes != wxInvalidSize &&
         bytes.GetValue() == static_cast<unsigned long long>(source.bytes) &&
         modified.IsValid() && modified.GetValue().GetValue() == source.modified;
   };
   std::vector<ExternalAudioSource> eligible;
   wxString paths;
   for (const auto &source : sources)
      if (unchanged(source) &&
          std::none_of(stillLinked.begin(), stillLinked.end(), [&](const auto &path) {
             return wxFileName(source.path).SameAs(wxFileName(path));
          })) {
         eligible.push_back(source);
         paths += "\n" + source.path;
      }
   if (eligible.empty())
      return;
   const auto answer = AudacityMessageBox(
      XO("Save this project and move these original files to Trash? Restore them to their "
         "original locations before undoing the relink or opening another project that uses them.\n%s")
         .Format(paths), XO("Trash Original Audio"), wxYES_NO | wxNO_DEFAULT | wxICON_QUESTION);
   if (answer != wxYES || !ProjectFileManager::Get(project).Save())
      return;

   wxString failed;
   for (const auto &source : eligible) {
      const wxChar *argv[]{wxT("gio"), wxT("trash"), wxT("--"), source.path.c_str(), nullptr};
      if (!unchanged(source) || wxExecute(argv, wxEXEC_SYNC | wxEXEC_NOEVENTS) != 0)
         failed += "\n" + source.path;
   }
   if (!failed.empty())
      AudacityMessageBox(XO("These files could not be moved to Trash and were left in place.\n%s")
         .Format(failed), XO("Trash Original Audio"));
}
#endif

wxString AlignmentText(const std::vector<WaveTrack *> &tracks, int rate)
{
   const auto anchor = [rate](const WaveTrack &track) -> std::optional<Frame> {
      const auto *clip = track.GetLeftmostClip();
      if (!clip)
         return {};
      return std::llround(clip->GetPlayStartTime() * rate);
   };
   const auto reference = anchor(*tracks.front());
   if (!reference)
      return {};

   struct Row { wxString source, destination; Frame offset; };
   std::vector<Row> rows;
   size_t sourceWidth{}, destinationWidth{};
   const auto singleLine = [](wxString &name) {
      name.Replace("\n", " ");
      name.Replace("\r", " ");
   };
   int offsetWidth{};
   for (const auto *track : tracks) {
      if (const auto origin = anchor(*track)) {
         std::set<wxString> sourceNames;
         for (const auto &path : LinkedSources(*track))
            sourceNames.insert(wxFileName(path).GetFullName());
         for (const auto channel : track->Channels())
            for (const auto &clip : channel->GetTrack().GetClips()) {
               const auto &name = clip->GetSequence(0)->GetImportedFileName();
               if (!name.empty())
                  sourceNames.insert(name);
            }
         wxString sources;
         for (const auto &name : sourceNames) {
            if (!sources.empty())
               sources += " / ";
            sources += name;
         }
         auto name = track->GetName();
         singleLine(sources);
         singleLine(name);
         const auto offset = *origin - *reference;
         sourceWidth = std::max(sourceWidth, sources.length());
         destinationWidth = std::max(destinationWidth, name.length());
         offsetWidth = std::max(offsetWidth,
            static_cast<int>(wxString::Format("%lld", std::abs(offset)).length()));
         rows.push_back({std::move(sources), std::move(name), offset});
      }
   }
   wxString text;
   for (const auto &[source, destination, offset] : rows) {
      if (sourceWidth)
         text += source + wxString(' ', sourceWidth - source.length()) +
            (source.empty() ? "      " : "  ->  ");
      text += destination + wxString(' ', destinationWidth - destination.length() + 4) +
         (offset < 0 ? "-" : "+") + wxString::Format("%*lld\n", offsetWidth, std::abs(offset));
   }
   return text;
}

// Render at the common project rate, with clip gain and envelopes. Track
// gain, pan, mute/solo, time warp and the realtime processing chain are excluded.
template<typename Function>
void ReadSpan(const WaveTrack &track, Span span, int rate,
   BasicUI::ProgressDialog *progress, unsigned long long &done,
   unsigned long long total, Function consume)
{
   Mixer::Inputs inputs;
   inputs.emplace_back(StretchingSequence::Create(track, track.GetClipInterfaces()));
   const auto count = track.NChannels();
   Mixer mixer{std::move(inputs), true, Mixer::WarpOptions{0.0, 0.0},
      static_cast<double>(span.begin) / rate, static_cast<double>(span.end) / rate,
      static_cast<unsigned>(count), blockSize, false, static_cast<double>(rate),
      floatSample, true, nullptr, false};
   std::array<float, blockSize> silence{};
   bool exhausted = false;
   for (Frame offset = 0; offset < span.end - span.begin;) {
      const auto wanted = static_cast<size_t>(std::min<Frame>(
         blockSize, span.end - span.begin - offset));
      const auto mixed = exhausted ? 0 : mixer.Process(std::min(wanted, mixer.BufferSize()));
      if (!mixed)
         exhausted = true;
      const auto length = mixed ? mixed : wanted;
      std::array<const float *, 2> buffers{};
      for (size_t channel = 0; channel < count; ++channel)
         buffers[channel] = mixed
            ? reinterpret_cast<const float *>(mixer.GetBuffer(channel)) : silence.data();
      consume(buffers, offset, length);
      offset += length;
      done += length;
      if (progress && progress->Poll(done, total) != BasicUI::ProgressResult::Success)
         throw Cancelled{};
   }
}

struct StemFile
{
   wxFile file;
   SFFile encoder; // close before its descriptor
};

void WriteStemFiles(const WaveTrack &track, const std::vector<Span> &fileSpans,
   Frame outputFrames, const StemOptions &options, const std::vector<wxString> &paths,
   const std::array<double, 2> &gain, std::optional<Span> fadeRun,
   OutputFiles &outputs, BasicUI::ProgressDialog *progress,
   unsigned long long &done, unsigned long long total)
{
   const auto channels = track.NChannels();
   const auto rate = options.rate;
   const auto fileChannels = channels / paths.size();
   std::array<StemFile, 2> files;
   for (size_t index = 0; index < paths.size(); ++index) {
      auto &file = files[index];
      outputs.Create(file.file, paths[index]);
      SF_INFO info{};
      info.samplerate = rate;
      info.channels = static_cast<int>(fileChannels);
      const auto bytesPerSample = options.encoding == SF_FORMAT_FLOAT ? 4 : 3;
      const auto bytesPerFrame = bytesPerSample * static_cast<Frame>(fileChannels);
      info.format = options.encoding |
         (outputFrames > (0xffffffffLL - 4096) / bytesPerFrame ? SF_FORMAT_RF64 : SF_FORMAT_WAV);
      file.encoder.reset(sf_open_fd(file.file.fd(), SFM_WRITE, &info, SF_FALSE));
      if (!file.encoder)
         throw ExportError{XO("Could not open the WAV encoder for %s.").Format(paths[index])};
      if (options.encoding == SF_FORMAT_PCM_24)
         sf_command(file.encoder.get(), SFC_SET_CLIPPING, nullptr, SF_TRUE);
   }

   std::array<float, 2 * blockSize> samples{};
   for (const auto span : fileSpans)
      ReadSpan(track, span, rate, progress, done, total,
         [&](const auto &buffers, Frame offset, size_t count) {
            for (size_t index = 0; index < paths.size(); ++index) {
               for (size_t frame = 0; frame < count; ++frame) {
                  const auto run = fadeRun.value_or(span);
                  const auto fade = Fade(span.begin - run.begin + offset + frame,
                     run.end - run.begin, options.fadeFrames);
                  for (size_t local = 0; local < fileChannels; ++local) {
                     const auto channel = index * fileChannels + local;
                     samples[frame * fileChannels + local] =
                        gain[channel] * buffers[channel][frame] * fade;
                  }
               }
               if (sf_writef_float(files[index].encoder.get(), samples.data(), count) !=
                     static_cast<sf_count_t>(count))
                  throw ExportError{XO("Could not write %s.").Format(paths[index])};
            }
         });

   for (size_t index = 0; index < paths.size(); ++index) {
      auto &file = files[index];
      if (file.encoder.close() != 0)
         throw ExportError{XO("Could not finish writing %s.").Format(paths[index])};
#ifndef _WIN32
      if (::fchmod(file.file.fd(), 0644) != 0)
         throw ExportError{XO("Could not set permissions for %s.").Format(paths[index])};
#endif
      if (!file.file.Close())
         throw ExportError{XO("Could not finish writing %s.").Format(paths[index])};
   }
}

void ExportTrack(const WaveTrack &track, const std::vector<Span> &spans,
   Frame outputFrames, const StemOptions &options,
   const std::vector<wxString> &paths,
   OutputFiles &outputs, BasicUI::ProgressDialog *progress,
   unsigned long long &done, unsigned long long total,
   std::vector<size_t> &bakedInvertRows)
{
   const auto channels = track.NChannels();
   const auto rate = options.rate;
   const auto owner = track.GetOwner();
   const auto *project = owner ? owner->GetOwner() : nullptr;
   const auto &chain = RealtimeEffectList::Get(track);
   if (options.projectEffectsEnabled && chain.IsActive() &&
       (!project || RealtimeEffectList::Get(*project).AreProjectEffectsEnabled())) {
      for (size_t row = 0; row < chain.GetStatesCount(); ++row) {
         const auto state = chain.GetStateAt(row);
         if (state && state->IsEnabled() &&
             dynamic_cast<const EffectInvert *>(state->GetEffect()))
            bakedInvertRows.push_back(row);
      }
   }
   const bool invert = bakedInvertRows.size() % 2 != 0;
   const bool balance = options.balance && channels == 2;
   std::array<double, 2> gain{1.0, 1.0};
   if (options.normalize) {
      std::array<std::unique_ptr<EBUR128>, 2> meters;
      if (balance)
         for (auto &meter : meters)
            meter = std::make_unique<EBUR128>(rate, 1);
      std::array<double, 2> peak{};
      for (const auto span : spans)
         ReadSpan(track, span, rate, progress, done, total,
            [&](const auto &buffers, Frame offset, size_t count) {
               for (size_t frame = 0; frame < count; ++frame) {
                  const auto fade = Fade(offset + frame, span.end - span.begin, options.fadeFrames);
                  for (size_t channel = 0; channel < channels; ++channel) {
                     const float sample = buffers[channel][frame] * fade;
                     peak[channel] = std::max(peak[channel], std::abs(double(sample)));
                     if (balance) {
                        meters[channel]->ProcessSampleFromChannel(sample, 0);
                        meters[channel]->NextSample();
                     }
                  }
               }
            });

      if (balance) {
         const auto left = meters[0]->IntegrativeLoudness();
         const auto right = meters[1]->IntegrativeLoudness();
         if (left > 0.0 && right > 0.0 && std::isfinite(left) && std::isfinite(right)) {
            // Only attenuate the louder channel before the shared peak adjustment.
            gain[left > right ? 0 : 1] = std::sqrt(std::min(left, right) / std::max(left, right));
         }
      }
      double groupPeak{};
      for (size_t channel = 0; channel < channels; ++channel)
         groupPeak = std::max(groupPeak, peak[channel] * gain[channel]);
      if (groupPeak > 0.0 && std::isfinite(groupPeak)) {
         const auto scale = std::pow(10.0, options.peakDb / 20.0) / groupPeak;
         for (auto &value : gain)
            value *= scale;
      }
   }

   // Polarity leaves the peak and loudness measurements unchanged.
   if (invert)
      for (auto &value : gain)
         value = -value;

   if (!options.bySection)
      WriteStemFiles(track, spans, outputFrames, options, paths, gain, {},
         outputs, progress, done, total);
   else
      for (const auto &section : options.sections)
         WriteStemFiles(track, {section.source}, section.source.end - section.source.begin,
            options, section.paths, gain, section.fadeRun, outputs, progress, done, total);
}
}

namespace {
constexpr auto notesPanelName = wxT("OldassityStemSyncNotes");

class StemSyncNotesPanel final : public wxPanel
{
public:
   StemSyncNotesPanel(AudacityProject &project, wxWindow *parent)
      : wxPanel(parent, wxID_ANY), mProject(project)
   {
      SetName(notesPanelName);
      SetMinSize(wxSize(FromDIP(260), -1));
      auto *layout = new wxBoxSizer(wxVERTICAL);
      auto *heading = new wxBoxSizer(wxHORIZONTAL);
      heading->Add(new wxStaticText(this, wxID_ANY, XO("Show Notes").Translation()),
         1, wxALIGN_CENTER_VERTICAL);
      auto *close = new wxButton(this, wxID_CLOSE);
      heading->Add(close);
      layout->Add(heading, 0, wxEXPAND | wxALL, FromDIP(6));
      mEditor = new wxTextCtrl(this, wxID_ANY, {}, wxDefaultPosition, wxDefaultSize,
         wxTE_MULTILINE);
      mEditor->SetName(XO("Show notes").Translation());
      layout->Add(mEditor, 1, wxEXPAND | wxLEFT | wxRIGHT | wxBOTTOM, FromDIP(6));
      SetSizer(layout);
      Hide();

      close->Bind(wxEVT_BUTTON, [this](wxCommandEvent &) { Toggle(); });
      mEditor->Bind(wxEVT_TEXT, [this](wxCommandEvent &) {
         mPendingEdit = true;
         CommitEdit();
      });
      mEditor->Bind(wxEVT_KILL_FOCUS, [this](wxFocusEvent &event) {
         UndoManager::Get(mProject).StopConsolidating();
         event.Skip();
      });
      mUndoSubscription = UndoManager::Get(mProject).Subscribe([this](UndoRedoMessage message) {
         if (!mPendingEdit && (message.type == UndoRedoMessage::UndoOrRedo ||
             message.type == UndoRedoMessage::Reset))
            mEditor->ChangeValue(SyncNotes::Get(mProject).text);
      });
   }

   void CommitEdit()
   {
      if (!mPendingEdit)
         return;
      const auto *operations = OperationsToolBar::Get(mProject);
      if (operations && operations->HasEffectProgress())
         return;

      mPendingEdit = false;
      auto &text = SyncNotes::Get(mProject).text;
      if (text != mEditor->GetValue()) {
         text = mEditor->GetValue();
         ProjectHistory::Get(mProject).PushState(
            XO("Edited show notes"), XO("Show Notes"), UndoPush::CONSOLIDATE);
      }
   }

   void CommitAfterOperation()
   {
      // The effect's caller may still need to commit its undo state.
      if (mPendingEdit)
         CallAfter([this] { CommitEdit(); });
   }

   void Toggle()
   {
      const bool show = !IsShown();
      if (show && !mPendingEdit)
         mEditor->ChangeValue(SyncNotes::Get(mProject).text);
      Show(show);
      GetParent()->Layout();
      if (show)
         mEditor->SetFocus();
      else
         TrackPanel::Get(mProject).SetFocus();
   }

private:
   AudacityProject &mProject;
   wxTextCtrl *mEditor{};
   bool mPendingEdit{};
   Observer::Subscription mUndoSubscription;
};
}

wxWindow *CreateStemSyncNotesPanel(AudacityProject &project, wxWindow *parent)
{
   return new StemSyncNotesPanel(project, parent);
}

bool IsStemSyncNotesWindow(const wxWindow &window)
{
   for (auto *ancestor = &window; ancestor; ancestor = ancestor->GetParent())
      if (dynamic_cast<const StemSyncNotesPanel *>(ancestor))
         return true;
   return false;
}

wxTextCtrl *GetFocusedStemSyncNotesEditor()
{
   auto *editor = dynamic_cast<wxTextCtrl *>(wxWindow::FindFocus());
   return editor && dynamic_cast<StemSyncNotesPanel *>(editor->GetParent()) ? editor : nullptr;
}

void FinishStemSyncNotesEdit(AudacityProject &project)
{
   if (auto *panel = dynamic_cast<StemSyncNotesPanel *>(
         wxWindow::FindWindowByName(notesPanelName, &GetProjectFrame(project))))
      panel->CommitAfterOperation();
}

void EditStemSyncNotes(AudacityProject &project)
{
   if (auto *panel = dynamic_cast<StemSyncNotesPanel *>(
         wxWindow::FindWindowByName(notesPanelName, &GetProjectFrame(project))))
      panel->Toggle();
}

void RecordStemClockChange(AudacityProject &project, const wxString &entry)
{
   SyncNotes::Get(project).clockHistory += entry;
}

void ExportStems(AudacityProject &project)
{
   auto &window = GetProjectFrame(project);
   auto &trackList = TrackList::Get(project);
   std::vector<WaveTrack *> tracks;
   double endTime{};
   double startTime{};
   double defaultRate = ProjectRate::Get(project).GetRate();
   size_t stereoTracks{};
   for (auto track : trackList.Any<WaveTrack>()) {
      if (track->GetEndTime() <= track->GetStartTime())
         continue;
      if (track->NChannels() < 1 || track->NChannels() > 2) {
         AudacityMessageBox(XO("Stem export supports mono and stereo tracks."));
         return;
      }
      tracks.push_back(track);
      startTime = std::min(startTime, track->GetStartTime());
      endTime = std::max(endTime, track->GetEndTime());
      defaultRate = std::max(defaultRate, track->GetRate());
      stereoTracks += track->NChannels() == 2;
   }
   if (tracks.empty())
      return;

   // The pinned Labels lane is the sole source of stem cut points.
   auto *labelLane = dynamic_cast<LabelTrack *>(
      TrackPanel::Get(project).GetLabelLane());
   const bool hasLabels = labelLane && labelLane->GetNumLabels() > 0;

   const auto &fileIO = ProjectFileIO::Get(project);
   const wxFileName projectFile{fileIO.GetFileName()};
   auto directory = fileIO.IsTemporary()
      ? gPrefs->Read(wxT("/Directories/LastLinkedWavImport"), wxEmptyString)
      : projectFile.GetPath();
   if (!wxDirExists(directory))
      directory = FileNames::FindDefaultPath(FileNames::Operation::Export);

   const auto options = GetStemOptions(window, static_cast<int>(std::llround(defaultRate)),
      directory, hasLabels, stereoTracks);
   if (!options.rate)
      return;
   directory = options.directory;
   if (!wxDirExists(directory)) {
      AudacityMessageBox(XO("Choose an existing export folder."));
      return;
   }

   const auto rate = options.rate;
   const auto begin = std::llround(startTime * rate);
   const auto end = std::llround(endTime * rate);
   std::vector<Span> spans{{begin, end}};
   std::vector<Span> sectionSpans;
   if (options.cut || options.bySection) {
      if (!hasLabels)
         return;
      std::vector<Frame> cuts;
      for (const auto &label : labelLane->GetLabels()) {
         const auto frame = std::llround(label.getT0() * rate);
         if (label.getT0() != label.getT1() || frame < begin || frame > end) {
            AudacityMessageBox(XO("Use point labels within the project audio for stem export cuts."));
            return;
         }
         cuts.push_back(frame);
      }
      std::sort(cuts.begin(), cuts.end());
      if (std::adjacent_find(cuts.begin(), cuts.end()) != cuts.end()) {
         AudacityMessageBox(XO("Two cut labels land on the same sample."));
         return;
      }
      if (options.cut) {
         spans = KeptSpans(cuts, end);
         sectionSpans = spans;
         if (options.bySection) {
            // A point divider with no removed audio must not cause a fade.
            std::vector<Span> runs;
            for (const auto span : spans) {
               if (!runs.empty() && runs.back().end == span.begin)
                  runs.back().end = span.end;
               else
                  runs.push_back(span);
            }
            spans = std::move(runs);
         }
      }
      else {
         auto previous = begin;
         for (const auto boundary : cuts) {
            if (boundary > previous)
               sectionSpans.push_back({previous, boundary});
            previous = boundary;
         }
         if (previous < end)
            sectionSpans.push_back({previous, end});
      }
   }
   Frame outputFrames{};
   for (const auto span : spans)
      outputFrames += span.end - span.begin;
   if (spans.empty()) {
      AudacityMessageBox(XO("No audio lies in a kept set."));
      return;
   }

   std::vector<std::vector<wxString>> paths(tracks.size());
   std::vector<std::vector<StemSection>> sections(tracks.size());
   std::set<wxString> plannedPaths;
   const auto syncPath = wxFileName(directory, "sync.txt").GetFullPath();
   auto syncText = SyncText(options.cut
      ? (options.bySection ? sectionSpans : spans) : std::vector<Span>{},
      AlignmentText(tracks, rate));
   if (options.bySection) {
      syncText += wxString::Format("\nStem sections at %d Hz (start, length in samples):\n", rate);
      Frame offset{};
      for (size_t i = 0; i < sectionSpans.size(); ++i) {
         const auto length = sectionSpans[i].end - sectionSpans[i].begin;
         syncText += wxString::Format("%02llu  %lld  %lld\n",
            static_cast<unsigned long long>(i + 1), offset, length);
         offset += length;
      }
   }
   const auto &history = SyncNotes::Get(project).clockHistory;
   if (!history.empty())
      syncText = "Recorder sync history (original timeline samples):\n" + history +
         (syncText.empty() ? "" : "\n") + syncText;
   const auto &notes = SyncNotes::Get(project).text;
   if (!notes.empty()) {
      if (!syncText.empty())
         syncText += "\n";
      syncText += "Notes:\n" + notes + "\n";
   }
   try {
      if (!syncText.empty())
         plannedPaths.insert(syncPath);
      for (size_t index = 0; index < tracks.size(); ++index) {
         const auto *track = tracks[index];
         const size_t fileCount = options.exportStereo ? 1 : track->NChannels();
         const auto plan = [&](const wxString &prefix) {
            std::vector<wxString> group;
            for (size_t file = 0; file < fileCount; ++file) {
               const auto name = prefix + StemName(track->GetName(), file, fileCount);
               const auto path = wxFileName(directory, name).GetFullPath();
               if (!plannedPaths.insert(path).second)
                  throw ExportError{XO("More than one stem would be named %s. Rename the tracks before exporting.")
                     .Format(name)};
               group.push_back(path);
            }
            return group;
         };
         if (!options.bySection) {
            paths[index] = plan({});
            continue;
         }

         Frame offset{};
         auto run = spans.begin();
         for (size_t section = 0; section < sectionSpans.size(); ++section) {
            const auto span = sectionSpans[section];
            while (run != spans.end() && run->end <= span.begin)
               ++run;
            if (run == spans.end() || run->begin > span.begin || run->end < span.end)
               throw ExportError{XO("The stem section is outside the kept audio.")};

            const auto left = static_cast<double>(span.begin) / rate;
            const auto right = static_cast<double>(span.end) / rate;
            bool hasAudio = false;
            for (const auto channel : track->Channels())
               if (!channel->GetTrack().IsEmpty(left, right)) {
                  hasAudio = true;
                  break;
               }
            if (hasAudio) {
               const auto prefix = wxString::Format("%02llu_%02llu ",
                  static_cast<unsigned long long>(section + 1),
                  static_cast<unsigned long long>(index + 1));
               sections[index].push_back({span, *run, offset, plan(prefix)});
            }
            offset += span.end - span.begin;
         }
      }

      if (options.bySection && std::none_of(sections.begin(), sections.end(),
            [](const auto &group) { return !group.empty(); }))
         throw ExportError{XO("No stem has audio in the kept sections.")};

      const auto checkLinkedDestinations = [&] {
         for (const auto &open : AllProjects{})
            for (const auto *track : TrackList::Get(*open).Any<WaveTrack>())
               for (const auto &source : LinkedSources(*track))
                  if (std::any_of(plannedPaths.begin(), plannedPaths.end(), [&](const auto &path) {
                        return wxFileName(source).SameAs(wxFileName(path));
                     }))
                     throw ExportError{XO("%s is linked to an open project. Choose a different export location.")
                        .Format(source)};
      };
      checkLinkedDestinations();

      std::set<wxString> replace;
      wxString replacementsList;
      for (const auto &path : plannedPaths) {
         if (wxDirExists(path))
            throw ExportError{XO("%s is a folder. Choose a different export location.").Format(path)};
         if (wxFileExists(path)) {
            replace.insert(path);
            replacementsList += "\n" + wxFileName(path).GetFullName();
         }
      }
      if (!replace.empty() && AudacityMessageBox(
            XO("Replace these files in the export folder?\n%s").Format(replacementsList),
            XO("Replace Exported Stems"), wxYES_NO | wxNO_DEFAULT | wxICON_QUESTION) != wxYES)
         return;

      if (options.replace)
         if (const auto *audio = AudioIOBase::Get(); audio && audio->IsBusy())
            throw ExportError{XO("Stop audio playback or recording before replacing project audio.")};
#ifdef __linux__
      std::vector<ExternalAudioSource> originalSources;
      if (options.trash) {
         std::map<wxString, ExternalAudioSource> candidates;
         const auto remember = [&](const ExternalAudioSource &source) {
            if (source.path.empty() || source.bytes <= 0)
               return;
            auto [entry, inserted] = candidates.emplace(source.path, source);
            if (!inserted && !(entry->second == source))
               entry->second.bytes = 0; // Conflicting identities for one path.
         };
         for (const auto *track : tracks)
            for (const auto channel : track->Channels()) {
               for (const auto *clip : channel->GetTrack().GetAllClips())
                  for (const auto &block : clip->GetSequence(0)->GetBlockArray())
                     remember(block.sb->GetExternalAudioSource());
               for (const auto &clip : channel->GetTrack().GetClips())
                  remember(clip->GetSequence(0)->GetImportedAudioSource());
            }
         for (const auto &[path, source] : candidates)
            if (source.bytes > 0 &&
                std::none_of(plannedPaths.begin(), plannedPaths.end(), [&](const auto &output) {
                   return wxFileName(path).SameAs(wxFileName(output));
                }))
               originalSources.push_back(source);
      }
#endif
      // Duplicates freeze the export inputs and retain the same sample blocks.
      const auto originals = tracks;
      auto sources = TrackList::Create(nullptr);
      for (const auto *track : tracks)
         sources->Append(std::move(*track->Duplicate()));
      tracks.clear();
      for (auto *track : sources->Any<WaveTrack>())
         tracks.push_back(track);

      OutputFiles outputs{replace};
      auto *toolbar = OperationsToolBar::Get(project);
      auto progress = toolbar ? toolbar->StartEffectProgress(XO("Exporting stems"), {},
         BasicUI::ProgressShowCancel, !options.replace) : nullptr;
      if (!progress)
         throw ExportError{XO("The Operations toolbar is busy. Try again when the current operation finishes.")};
      unsigned long long done{};
      std::vector<std::vector<size_t>> bakedInvertRows(tracks.size());
      auto total = static_cast<unsigned long long>(outputFrames) * tracks.size() *
         ((options.normalize ? 2 : 1) + (options.replace ? 1 : 0));
      if (options.bySection) {
         total = options.normalize ? static_cast<unsigned long long>(outputFrames) * tracks.size() : 0;
         for (const auto &group : sections)
            for (const auto &section : group)
               total += (section.source.end - section.source.begin) * (options.replace ? 2 : 1);
      }
      for (size_t index = 0; index < tracks.size(); ++index) {
         if (progress)
            progress->SetMessage(Verbatim(tracks[index]->GetName()));
         auto trackOptions = options;
         trackOptions.sections = sections[index];
         trackOptions.projectEffectsEnabled = RealtimeEffectList::Get(project).AreProjectEffectsEnabled();
         ExportTrack(*tracks[index], spans, outputFrames, trackOptions,
            paths[index], outputs, progress.get(), done, total, bakedInvertRows[index]);
      }
      if (!syncText.empty()) {
         wxFile sync;
         outputs.Create(sync, syncPath);
         if (!sync.Write(syncText, wxConvUTF8))
            throw ExportError{XO("Could not write %s.").Format(syncPath)};
#ifndef _WIN32
         // The staged file starts at 0600. Publish sync notes as readable.
         if (::fchmod(sync.fd(), 0644) != 0)
            throw ExportError{XO("Could not set permissions for %s.").Format(syncPath)};
#endif
         if (!sync.Close())
            throw ExportError{XO("Could not write %s.").Format(syncPath)};
      }
      checkLinkedDestinations();
      outputs.Install();

      std::vector<TrackListHolder> replacements;
      if (options.replace) {
         for (size_t index = 0; index < tracks.size(); ++index) {
            auto replacement = tracks[index]->Duplicate();
            auto *leader = *replacement->Any<WaveTrack>().begin();
            auto &chain = RealtimeEffectList::Get(*leader);
            const auto &rows = bakedInvertRows[index];
            for (auto row = rows.rbegin(); row != rows.rend(); ++row)
               chain.RemoveState(chain.GetStateAt(*row));
            for (auto channel : leader->Channels()) {
               auto &track = channel->GetTrack();
               while (!track.GetClips().empty())
                  track.RemoveAndReturnClip(track.GetClips().back().get());
            }
            leader->SetRate(rate);
            leader->ConvertToSampleFormat(floatSample);
            progress->SetMessage(XO("Linking %s").Format(leader->GetName()));
            const auto link = [&](const std::vector<wxString> &group,
               Frame frames, Frame offset) {
               const auto fileChannels = leader->NChannels() / group.size();
               // Split stems share one stereo gate. Feed the decoded left
               // samples alongside the right import, including WAV rounding.
               std::shared_ptr<WaveClip> left;
               std::unique_ptr<EBUR128> stereo;
               Frame position{};
               double peak{};
               std::vector<float> buffer;
               for (size_t file = 0; file < group.size(); ++file) {
                  const auto base = done;
                  const auto fileFrames = frames / static_cast<Frame>(group.size()) +
                     (file == 0 ? frames % static_cast<Frame>(group.size()) : 0);
                  LinkedMeter meter;
                  if (left && rate >= 8000) {
                     stereo = std::make_unique<EBUR128>(rate, 2);
                     meter = [&](const float *right, size_t count) {
                        // Do not store a joint reading as a mono measurement.
                        if (!right)
                           return -1.0;
                        buffer.resize(count);
                        if (!left->GetSamples(0, reinterpret_cast<samplePtr>(buffer.data()),
                              floatSample, position, count))
                           throw ExportError{XO("Could not read the left stem.")};
                        for (size_t i = 0; i < count; ++i) {
                           peak = std::max({peak, std::abs(double(buffer[i])),
                              std::abs(double(right[i]))});
                           stereo->ProcessSampleFromChannel(buffer[i], 0);
                           stereo->ProcessSampleFromChannel(right[i], 1);
                           stereo->NextSample();
                        }
                        position += count;
                        return 0.0;
                     };
                  }
                  auto imported = ImportLinkedWav(project, group[file], {},
                     [&](double fraction) {
                        return progress->Poll(base + static_cast<unsigned long long>(
                           fraction * fileFrames), total) == BasicUI::ProgressResult::Success;
                     }, std::move(meter));
                  if (!imported)
                     throw Cancelled{};
                  auto *stem = *imported->Any<WaveTrack>().begin();
                  const auto verifyError = [&] {
                     return ExportError{XO("The exported stem could not be verified: %s.")
                        .Format(group[file])};
                  };
                  if (stem->NChannels() != fileChannels || stem->GetRate() != rate)
                     throw verifyError();
                  for (size_t local = 0; local < fileChannels; ++local) {
                     auto &source = stem->GetChannel(local)->GetTrack();
                     const auto &clips = source.GetClips();
                     if (clips.size() != 1 ||
                         clips.front()->GetVisibleSampleCount().as_long_long() != frames)
                        throw verifyError();
                     auto clip = source.RemoveAndReturnClip(clips.front().get());
                     if (group.size() == 2 && file == 0)
                        left = clip;
                     else if (stereo && position == frames && frames > 0) {
                        const WaveClip::ImportMeasurement pair{
                           left->GetSequence(0)->GetBlockArray().front().sb->GetBlockID(),
                           clip->GetSequence(0)->GetBlockArray().front().sb->GetBlockID(),
                           frames, rate, peak, stereo->IntegrativeLoudness()};
                        left->SetImportMeasurement(pair);
                        clip->SetImportMeasurement(pair);
                     }
                     clip->SetName(leader->GetName());
                     clip->ShiftBy(static_cast<double>(offset) / rate);
                     if (!leader->GetChannel(file * fileChannels + local)->GetTrack().AddClip(clip))
                        throw ExportError{XO("The exported stem could not be linked: %s.")
                           .Format(group[file])};
                  }
                  done += fileFrames;
               }
            };
            if (options.bySection)
               for (const auto &section : sections[index])
                  link(section.paths, section.source.end - section.source.begin, section.destination);
            else
               link(paths[index], outputFrames, 0);
            replacements.push_back(std::move(replacement));
         }
      }

      // Once the project can refer to the stems, the output guard must keep them.
      outputs.Commit();
      for (size_t index = 0; index < replacements.size(); ++index)
         trackList.ReplaceOne(*originals[index], std::move(*replacements[index]));
      if (options.replace) {
         const auto mapTime = [&](double time) {
            const auto sample = std::llround(time * rate);
            Frame offset{};
            for (const auto span : spans) {
               if (sample <= span.end)
                  return static_cast<double>(offset + std::max<Frame>(0, sample - span.begin)) / rate;
               offset += span.end - span.begin;
            }
            return static_cast<double>(offset) / rate;
         };
         for (auto *labels : trackList.Any<LabelTrack>()) {
            if (options.cut && labels == labelLane) {
               for (int index = labels->GetNumLabels(); index > 0; --index)
                  labels->DeleteLabel(index - 1);
               Frame offset{};
               for (size_t index = 0; index + 1 < spans.size(); ++index) {
                  offset += spans[index].end - spans[index].begin;
                  const double time = static_cast<double>(offset) / rate;
                  labels->AddLabel(SelectedRegion{time, time}, {});
               }
               continue;
            }
            for (int index = 0; index < labels->GetNumLabels(); ++index) {
               const auto &old = *labels->GetLabel(index);
               labels->SetLabel(index, LabelStruct{old.getSelectedRegion(),
                  mapTime(old.getT0()), mapTime(old.getT1()), old.title});
            }
            labels->SortLabels();
         }
         ProjectHistory::Get(project).PushState(
            XO("Replaced project audio with linked stems"), XO("Link Exported Stems"));
         auto &projectWindow = ProjectWindow::Get(project);
         projectWindow.DoZoomFit();
         projectWindow.HandleResize();
         projectWindow.Refresh();
      }
      FileNames::UpdateDefaultPath(FileNames::Operation::Export, directory);
      progress.reset();
#ifdef __linux__
      if (options.trash)
         OfferToTrashSources(project, originalSources);
#endif
   }
   catch (const Cancelled &) {}
   catch (const ExportError &error) {
      AudacityMessageBox(error.message, XO("Export Stems"));
   }
   catch (const SimpleMessageBoxException &error) {
      AudacityMessageBox(error.ErrorMessage(), XO("Export Stems"));
   }
}
