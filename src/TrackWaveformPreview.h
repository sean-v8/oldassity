#ifndef __OLDASSITY_TRACK_WAVEFORM_PREVIEW__
#define __OLDASSITY_TRACK_WAVEFORM_PREVIEW__

#include <wx/string.h>
#include <cstddef>
#include <vector>
#include <utility>

class WaveTrack;

struct TrackWaveformPreview
{
   using Peak = std::pair<float, float>;
   using Levels = std::vector<std::vector<Peak>>;

   static constexpr size_t defaultResolution = 256;
   static const TrackWaveformPreview *Find(const WaveTrack &track);
   static void Clear(WaveTrack &track);
   static void Generate(WaveTrack &track, size_t resolution);

   bool IsStale(const WaveTrack &track) const;
   Peak Range(size_t channel, double first, double last) const;

   size_t resolution{defaultResolution};
   double rate{};
   double start{}, end{};
   size_t frames{};
   std::vector<Levels> channels;
   wxString signature;
};

#endif
