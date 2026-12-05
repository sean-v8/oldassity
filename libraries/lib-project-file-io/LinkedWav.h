#ifndef __AUDACITY_LINKED_WAV__
#define __AUDACITY_LINKED_WAV__

#include "FileNames.h"
#include "Track.h"

#include <functional>

class AudacityProject;

// Returns newly imported tracks, or an empty holder on cancellation.
// The callback returns false to cancel before the tracks enter the project.
PROJECT_FILE_IO_API TrackListHolder ImportLinkedWav(AudacityProject &project,
   const FilePath &path, const std::function<bool(double)> &progress);

#endif
