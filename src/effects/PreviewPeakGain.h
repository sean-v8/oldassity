// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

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
std::optional<Normalization> ReadNormalization(const EffectSettings &settings);
void SetNormalization(EffectSettings &settings, const Normalization &normalization);
void SetGain(EffectSettings &settings, double decibels);
std::optional<double> Read(const EffectSettings &settings);
void InitializeBypassed(EffectSettingsAccess &access, double decibels);
}
