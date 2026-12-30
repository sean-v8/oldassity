#ifndef __OLDASSITY_TRACK_WAVEFORM_PREVIEW__
#define __OLDASSITY_TRACK_WAVEFORM_PREVIEW__

#include <wx/string.h>
#include <wx/colour.h>
#include <cstddef>
#include <functional>
#include <memory>
#include <optional>
#include <vector>
#include <utility>

class TrackList;
class WaveTrack;
class RealtimeEffectState;
class WaveClip;
namespace AudioGraph { class Buffers; }
class AudacityProject;
class WaveTrackFactory;

struct TrackWaveformPreview
{
   struct Peak {
      float minimum{}, maximum{};
      double sumSquares{};
      size_t samples{};
      float Rms() const;
   };
   using Levels = std::vector<std::vector<Peak>>;

   static constexpr size_t defaultResolution = 256;
   static const TrackWaveformPreview *Find(const WaveTrack &track);
   static const TrackWaveformPreview *FindRow(const WaveTrack &track, size_t row);
   enum class Color { Automatic, Rose, Gold, Lilac, Green };
   static Color GetColor(const WaveTrack &track);
   static void SetColor(WaveTrack &track, Color color);
   static wxColour StageColor(const WaveTrack &track, size_t stage);
   static const std::vector<size_t> &StageRows(const WaveTrack &track);
   static bool StagesStale(const WaveTrack &track);
   static size_t StageCount(const WaveTrack &track);
   static size_t SelectedStage(const WaveTrack &track);
   static void SelectStage(WaveTrack &track, size_t stage);
   static void ShowBeforeClipNormalization(WaveTrack &track);
   static bool IsShowingBeforeClipNormalization(const WaveTrack &track);
   static void Clear(WaveTrack &track);
   static size_t ClearIntermediateAudio(AudacityProject &project);
   static void ClearAudioCache(AudacityProject &project);
   static bool HasAudioCache(AudacityProject &project);
   static size_t InspectStorage(AudacityProject &project,
      const std::function<void(long long)> &addBlock);
   static bool HasSavedAudio(AudacityProject &project);
   static bool SaveProjectWithCache(AudacityProject &project,
      const wxString &fileName, const TrackList *lastSaved);
   static bool SaveAudioCacheOnClose(AudacityProject &project, bool keep);
   struct Diagnostics {
      size_t reused{}, built{}, pcmBytes{};
      double audioSeconds{};
      wxString reason;
      bool cancelled{};
   };
   static bool Generate(WaveTrack &track, size_t resolution,
      std::optional<size_t> throughRow = {}, const std::function<void()> &onUpdate = {},
      Diagnostics *report = nullptr);
private:
   static bool GenerateMeasured(WaveTrack &, size_t, std::optional<size_t>,
      const std::function<void()> &, Diagnostics &);
public:
   static std::vector<size_t> AvailableRows(const WaveTrack &track);
   struct Progress {
      size_t firstRow{}, lastRow{};
      double fraction{};
      int etaSeconds{-1};
   };
   static std::optional<Progress> GetProgress(const WaveTrack &track);

   static void RefreshNormalizationStage(WaveTrack &track, size_t row);
   static void RemovedStage(WaveTrack &track, size_t row,
      const std::shared_ptr<RealtimeEffectState> &removed);
   static std::shared_ptr<TrackList> PlaybackSource(const WaveTrack &track,
      double end, std::vector<std::shared_ptr<const RealtimeEffectState>> &frozen);
   static std::shared_ptr<TrackList> MakeRenderSource(
      const WaveTrack &track, double mixStart, size_t &processedStages);
   static std::shared_ptr<TrackList> RenderSparseExportSource(
      const WaveTrack &track, WaveTrackFactory &factory, double start, double end,
      size_t &processedStages, const std::function<bool(size_t, size_t)> &progress,
      const WaveTrack *checkpoint = nullptr, size_t checkpointStages = 0);
   static void AppendMixCheckpointBlock(WaveTrack &audio, std::vector<WaveClip *> &clips,
      double time, const AudioGraph::Buffers &buffers, size_t count);
   static bool AllowLspOfflineWorker(const WaveTrack &track, size_t row);
   static wxString RenderCacheSignature(const WaveTrack &track);
   static std::shared_ptr<TrackList> FindMixCheckpoint(const WaveTrack &track,
      double start, double end, size_t &processedStages);
   static void RememberMixCheckpoint(WaveTrack &track, const wxString &signature,
      double start, double end, std::shared_ptr<TrackList> audio, size_t processedStages);
   static void InsertedBypassedStage(WaveTrack &track, size_t row);

   bool IsStale(const WaveTrack &track) const;
   float AbsolutePeak() const;
   float AbsolutePeak(double first, double last) const;
   Peak Range(size_t channel, double first, double last) const;

   struct Detail;
   std::shared_ptr<Detail> detail;
   double detailScale{1.0};
   size_t resolution{defaultResolution};
   double rate{};
   double start{}, end{};
   size_t frames{};
   std::vector<Levels> channels;
   double loudness{};
   float fullPeak{};
   size_t row{};
   wxString signature;
   bool sourceInverted{};
};

#endif
