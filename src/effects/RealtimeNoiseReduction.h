// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <cstddef>

class WaveTrack;
struct EffectSettings;

namespace RealtimeNoiseReduction {
enum class ProfileStatus { Missing, Current, Stale, Unknown };
ProfileStatus Status(const EffectSettings &settings, const WaveTrack &track, size_t row);
void ClearProfile(EffectSettings &settings);
bool IsNoiseReduction(const EffectSettings &settings);
bool Learn(EffectSettings &settings, const WaveTrack &track, size_t row,
   double start, double end);
}
