#ifndef __AUDACITY_LINKED_WAV__
#define __AUDACITY_LINKED_WAV__

#include "FileNames.h"
#include "Track.h"

#include <functional>
#include <optional>
#include <utility>
#include <vector>

class AudacityProject;

// The application supplies its own streaming R128 implementation. The file
// library stays independent of the effects module. A null buffer finishes.
using LinkedMeter = std::function<double(const float *, size_t)>;
using LinkedMeterFactory = LinkedMeter (*)(double, size_t);
PROJECT_FILE_IO_API void SetLinkedMeterFactory(LinkedMeterFactory factory);

// Returns newly imported tracks, or an empty holder on cancellation.
// The callback returns false to cancel before the tracks enter the project.
PROJECT_FILE_IO_API TrackListHolder ImportLinkedWav(AudacityProject &project,
   const FilePath &path, std::optional<double> peakTargetDb,
   const std::function<bool(double)> &progress, LinkedMeter customMeter = {});

struct LinkedAudioClipPlacement
{
   FilePath path;
   // Empty places the clip immediately after the previous one.
   std::optional<double> start;
};

PROJECT_FILE_IO_API TrackListHolder ImportLinkedAudioClips(AudacityProject &project,
   const std::vector<LinkedAudioClipPlacement> &files, std::optional<double> peakTargetDb,
   const std::function<bool(double)> &progress);

PROJECT_FILE_IO_API FilePaths GetLinkedAudioPaths(const AudacityProject &project);

// On success installs replacements together. On cancellation or an invalid
// replacement leaves the original clips in place. Caller records undo history.
PROJECT_FILE_IO_API bool RelinkAudioSources(AudacityProject &project,
   const std::vector<std::pair<FilePath, FilePath>> &replacements,
   const std::function<bool(double)> &progress);

#endif
