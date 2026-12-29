// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <cmath>
#include <optional>

struct EffectSettings;
class EffectSettingsAccess;

namespace PreviewPeakGain {
// Match the two-decimal gain display without quantizing audible changes.
constexpr double NormalizationGain(double db)
{
   return db > -0.005 && db < 0.005 ? 0.0 : db;
}

struct Normalization {
   int mode{}; // 0: legacy fixed gain, 1: peak, 2: loudness
   double peakTarget{-0.02};
   double loudnessTarget{-22.0};
};
// Peak is amplitude, loudness is integrated power. Always measure the
// parent, never the already scaled output or the previous gain.
inline std::optional<double> RequiredGain(
   const Normalization &target, double peak, double loudness)
{
   const bool byPeak = target.mode == 1;
   const double input = byPeak ? peak : loudness;
   if (!(input > 0) || (target.mode != 2 && !byPeak))
      return {};
   const double gain = (byPeak ? target.peakTarget : target.loudnessTarget)
      - (byPeak ? 20.0 : 10.0) * std::log10(input);
   if (!std::isfinite(gain) || std::abs(gain) > 300.0)
      return {};
   return NormalizationGain(gain);
}

// Saved effect parameters have eight significant digits. Don't invalidate
// downstream previews for serialization roundoff on reopening a project.
inline bool NeedsRefresh(double stored, double required)
{
   return required == 0.0 || !std::isfinite(stored) ||
      std::abs(stored - required) > 0.00001;
}

std::optional<Normalization> ReadNormalization(const EffectSettings &settings);
void SetNormalization(EffectSettings &settings, const Normalization &normalization);
void SetGain(EffectSettings &settings, double decibels);
std::optional<double> Read(const EffectSettings &settings);
void InitializeBypassed(EffectSettingsAccess &access, double decibels);
}
