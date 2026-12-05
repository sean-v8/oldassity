#include "ExportStems.h"

#include "../LabelTrack.h"
#include "../ProjectWindows.h"
#include "../effects/EBUR128.h"
#include "AudacityException.h"
#include "AudacityMessageBox.h"
#include "BasicUI.h"
#include "FileFormats.h"
#include "FileNames.h"
#include "Mix.h"
#include "ProjectFileIO.h"
#include "ProjectRate.h"
#include "StretchingSequence.h"
#include "WaveTrack.h"

#include <wx/choicdlg.h>
#include <wx/dirdlg.h>
#include <wx/file.h>
#include <wx/filename.h>
#include <wx/frame.h>
#include <wx/textdlg.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <memory>
#include <vector>

namespace {
using Frame = long long;
struct Span { Frame begin, end; };
constexpr size_t blockSize = 8192;

struct Cancelled {};
struct ExportError { TranslatableString message; };

class OutputFiles
{
public:
   ~OutputFiles()
   {
      if (!mDone)
         for (const auto &path : mCreated)
            wxRemoveFile(path);
   }

   void Create(wxFile &file, const wxString &path)
   {
      if (!file.Create(path, false))
         throw ExportError{XO("Could not create %s.").Format(path)};
      mCreated.push_back(path);
   }

   void Commit() { mDone = true; }

private:
   std::vector<wxString> mCreated;
   bool mDone{};
};

wxString StemName(wxString name, size_t number, size_t channel, size_t channels)
{
   size_t digits = 0;
   while (digits < name.length() && name[digits] >= '0' && name[digits] <= '9')
      ++digits;
   if (digits && digits < name.length() && name[digits] == ' ')
      name = name.Mid(digits + 1);
   for (const auto ch : wxString{"/\\:*?\"<>|"})
      name.Replace(wxString(ch), "_");
   name.Replace("\n", " ");
   name.Replace("\r", " ");
   name.Trim().Trim(false);
   if (name.empty())
      name = XO("Track").Translation();
   if (channels == 2)
      name += channel == 0 ? " L" : " R";
   return wxString::Format("%02llu ", static_cast<unsigned long long>(number)) + name + ".wav";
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

wxString SyncText(const std::vector<Span> &spans)
{
   wxString text;
   for (size_t index = 0; index < spans.size(); ++index)
      text += wxString::Format("s%llu cuts %lld - %lld\n",
         static_cast<unsigned long long>(index + 1), spans[index].begin, spans[index].end);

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
   if (length < 1)
      return spanLength <= 1 ? 0.0 : 1.0;
   return std::min({1.0, static_cast<double>(frame) / length,
      static_cast<double>(spanLength - 1 - frame) / length});
}

// Render at the common project rate, with clip gain and envelopes. Track
// gain, pan, mute/solo, time warp and realtime effects are excluded.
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

void ExportTrack(const WaveTrack &track, Frame end, const std::vector<Span> &spans,
   Frame outputFrames, int rate, double targetLufs, const std::vector<wxString> &paths,
   OutputFiles &outputs, BasicUI::ProgressDialog *progress,
   unsigned long long &done, unsigned long long total)
{
   const auto channels = track.NChannels();
   const double targetPeak = std::pow(10.0, -0.02 / 20.0);
   double originalPeak{};
   ReadSpan(track, {0, end}, rate, progress, done, total,
      [&](const auto &buffers, Frame, size_t count) {
         for (size_t channel = 0; channel < channels; ++channel)
            for (size_t frame = 0; frame < count; ++frame)
               originalPeak = std::max(originalPeak, std::abs(double(buffers[channel][frame])));
      });
   const double initialGain = originalPeak > 0.0 ? targetPeak / originalPeak : 1.0;
   std::array<double, 2> gain{initialGain, initialGain};

   if (channels == 2) {
      std::array<EBUR128, 2> meters{{{static_cast<double>(rate), 1}, {static_cast<double>(rate), 1}}};
      std::array<double, 2> peak{};
      for (const auto span : spans)
         ReadSpan(track, span, rate, progress, done, total,
            [&](const auto &buffers, Frame offset, size_t count) {
               for (size_t frame = 0; frame < count; ++frame) {
                  const auto fade = Fade(offset + frame, span.end - span.begin, Frame{3} * rate);
                  for (size_t channel = 0; channel < channels; ++channel) {
                     const float sample = buffers[channel][frame] * fade * initialGain;
                     meters[channel].ProcessSampleFromChannel(sample, 0);
                     meters[channel].NextSample();
                     peak[channel] = std::max(peak[channel], std::abs(double(sample)));
                  }
               }
            });
      const auto power = std::pow(10.0, targetLufs / 10.0);
      double pairPeak{};
      for (size_t channel = 0; channel < channels; ++channel) {
         const auto loudness = meters[channel].IntegrativeLoudness();
         const auto multiplier = loudness > 0.0 ? std::sqrt(power / (2.0 * loudness)) : 1.0;
         gain[channel] *= multiplier;
         pairPeak = std::max(pairPeak, peak[channel] * multiplier);
      }
      if (pairPeak > 0.0)
         for (auto &value : gain)
            value *= targetPeak / pairPeak;
   }

   std::array<StemFile, 2> files;
   for (size_t channel = 0; channel < channels; ++channel) {
      auto &file = files[channel];
      outputs.Create(file.file, paths[channel]);
      SF_INFO info{};
      info.samplerate = rate;
      info.channels = 1;
      info.format = SF_FORMAT_PCM_24 |
         (outputFrames > (0xffffffffLL - 4096) / 3 ? SF_FORMAT_RF64 : SF_FORMAT_WAV);
      file.encoder.reset(sf_open_fd(file.file.fd(), SFM_WRITE, &info, SF_FALSE));
      if (!file.encoder)
         throw ExportError{XO("Could not open the WAV encoder for %s.").Format(paths[channel])};
   }

   std::array<float, blockSize> samples{};
   for (const auto span : spans)
      ReadSpan(track, span, rate, progress, done, total,
         [&](const auto &buffers, Frame offset, size_t count) {
            for (size_t channel = 0; channel < channels; ++channel) {
               for (size_t frame = 0; frame < count; ++frame)
                  samples[frame] = gain[channel] * buffers[channel][frame] *
                     Fade(offset + frame, span.end - span.begin, Frame{3} * rate);
               if (sf_writef_float(files[channel].encoder.get(), samples.data(), count) !=
                     static_cast<sf_count_t>(count))
                  throw ExportError{XO("Could not write %s.").Format(paths[channel])};
            }
         });

   for (size_t channel = 0; channel < channels; ++channel)
      if (files[channel].encoder.close() != 0 || !files[channel].file.Close())
         throw ExportError{XO("Could not finish writing %s.").Format(paths[channel])};
}
}

void ExportStems(AudacityProject &project)
{
   auto &window = GetProjectFrame(project);
   auto &trackList = TrackList::Get(project);
   std::vector<WaveTrack *> tracks;
   Frame end{};
   const auto rate = static_cast<int>(std::llround(ProjectRate::Get(project).GetRate()));
   unsigned long long passes{};
   bool stereo = false;
   for (auto track : trackList.Any<WaveTrack>()) {
      if (track->GetEndTime() <= 0.0)
         continue;
      if (track->NChannels() < 1 || track->NChannels() > 2) {
         AudacityMessageBox(XO("Stem export supports mono and stereo tracks."));
         return;
      }
      tracks.push_back(track);
      end = std::max(end, std::llround(track->GetEndTime() * rate));
      stereo |= track->NChannels() == 2;
      passes += track->NChannels() == 2 ? 2 : 1;
   }
   if (tracks.empty() || end <= 0)
      return;

   std::vector<const LabelTrack *> labelTracks;
   wxArrayString labelNames;
   for (auto track : trackList.Any<LabelTrack>())
      if (track->GetNumLabels()) {
         labelTracks.push_back(track);
         labelNames.Add(track->GetName());
      }
   if (labelTracks.empty()) {
      AudacityMessageBox(XO("Add point labels for the stem export cuts. The first label starts a kept set."));
      return;
   }
   int labelIndex = 0;
   if (labelTracks.size() > 1) {
      wxSingleChoiceDialog choose{&window, XO("Choose the label track containing cut points.").Translation(),
         XO("Export Stems").Translation(), labelNames};
      if (choose.ShowModal() != wxID_OK)
         return;
      labelIndex = choose.GetSelection();
   }

   std::vector<Frame> cuts;
   for (const auto &label : labelTracks[labelIndex]->GetLabels()) {
      const auto frame = std::llround(label.getT0() * rate);
      if (label.getT0() != label.getT1() || frame < 0 || frame > end) {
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
   const auto spans = KeptSpans(cuts, end);
   Frame outputFrames{};
   for (const auto span : spans)
      outputFrames += span.end - span.begin;
   if (spans.empty()) {
      AudacityMessageBox(XO("No audio lies in a kept set."));
      return;
   }

   double targetLufs = -23.0;
   if (stereo) {
      wxTextEntryDialog target{&window,
         XO("Target loudness (LUFS), measured after the set fades:").Translation(),
         XO("Export Stems").Translation(), "-23"};
      if (target.ShowModal() != wxID_OK)
         return;
      if (!target.GetValue().ToDouble(&targetLufs) ||
          !std::isfinite(targetLufs) || targetLufs < -70.0 || targetLufs > 0.0) {
         AudacityMessageBox(XO("Enter a loudness target from -70 to 0 LUFS."));
         return;
      }
   }

   const auto &fileIO = ProjectFileIO::Get(project);
   const wxFileName projectFile{fileIO.GetFileName()};
   wxDirDialog folder{&window, XO("Choose the stem export folder").Translation(),
      fileIO.IsTemporary() ? FileNames::FindDefaultPath(FileNames::Operation::Export)
         : projectFile.GetPath(), wxDD_DEFAULT_STYLE | wxDD_DIR_MUST_EXIST};
   if (folder.ShowModal() != wxID_OK)
      return;

   std::vector<std::vector<wxString>> paths;
   size_t number = 1;
   const auto directory = folder.GetPath();
   const auto syncPath = wxFileName(directory, "sync.txt").GetFullPath();
   const auto exists = [](const wxString &path) { return wxFileExists(path) || wxDirExists(path); };
   try {
      if (exists(syncPath))
         throw ExportError{XO("%s already exists. Choose a different export folder.").Format(syncPath)};
      for (auto track : tracks) {
         auto &group = paths.emplace_back();
         for (size_t channel = 0; channel < track->NChannels(); ++channel) {
            const auto path = wxFileName(directory, StemName(track->GetName(), number++,
               channel, track->NChannels())).GetFullPath();
            if (exists(path))
               throw ExportError{XO("%s already exists. Choose a different export folder.").Format(path)};
            group.push_back(path);
         }
      }

      OutputFiles outputs;
      auto progress = BasicUI::MakeProgress(XO("Exporting stems"), {},
         BasicUI::ProgressShowCancel);
      unsigned long long done{};
      const auto total = static_cast<unsigned long long>(end) * tracks.size()
         + static_cast<unsigned long long>(outputFrames) * passes;
      for (size_t index = 0; index < tracks.size(); ++index) {
         if (progress)
            progress->SetMessage(Verbatim(tracks[index]->GetName()));
         ExportTrack(*tracks[index], end, spans, outputFrames, rate, targetLufs,
            paths[index], outputs, progress.get(), done, total);
      }
      wxFile sync;
      outputs.Create(sync, syncPath);
      if (!sync.Write(SyncText(spans), wxConvUTF8) || !sync.Close())
         throw ExportError{XO("Could not write %s.").Format(syncPath)};
      outputs.Commit();
   }
   catch (const Cancelled &) {}
   catch (const ExportError &error) {
      AudacityMessageBox(error.message, XO("Export Stems"));
   }
   catch (const SimpleMessageBoxException &error) {
      AudacityMessageBox(error.ErrorMessage(), XO("Export Stems"));
   }
}
