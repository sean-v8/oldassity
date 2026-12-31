# Oldassity

Oldassity is a waveform editor for recording, mixing, and exporting live shows.
It builds on [Audacity 3.4.2](https://github.com/audacity/audacity/tree/Audacity-3.4.2)
and retains the original project’s credits, source notices, and [licensing](LICENSE.txt).

- Record armed inputs to RF64 files or bring in a set of audio files together.
- Keep show notes and labels alongside the waveforms. Inspect peaks, line up
  clips on the sample grid, and extract passages with fades.
- Save and reuse track and master effects. Preview intermediate stages,
  compare levels, and normalize by peak or loudness.
- Export aligned stems, save timing notes, and use macros during export.

Oldassity projects use the **.olp** extension. They can include embedded audio
and references to external WAV files. Keep referenced audio with the project
when moving or backing it up. A small project file can point to hours of audio.
Use exported stems when sharing with another editor.

See [BUILDING.md](BUILDING.md) for Linux build instructions and
[the monthly release guide](RELEASING.md) for packaging and publication.
