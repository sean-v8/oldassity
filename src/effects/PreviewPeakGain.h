// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <optional>

struct EffectSettings;
class EffectSettingsAccess;

namespace PreviewPeakGain {
std::optional<double> Read(const EffectSettings &settings);
void InitializeBypassed(EffectSettingsAccess &access, double decibels);
}
