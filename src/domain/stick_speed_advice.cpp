// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "domain/stick_speed_advice.hpp"

namespace seabass::domain
{

StickSpeedAdvice stickSpeedAdviceFor(const StickSpeedFacts &facts)
{
    if (facts.slowerThanItWas || facts.linkMbps <= 0.0) {
        return StickSpeedAdvice::None;
    }
    const bool savesAreSlow = facts.saves >= kSlowSaveMinSaves && facts.medianBytesPerSec
                              && *facts.medianBytesPerSec < kSlowSaveBytesPerSec;
    const bool fasterPort = facts.computerHasFasterPort.value_or(false);
    if (facts.linkMbps >= kUsbThreeLinkMbps) {
        return savesAreSlow ? StickSpeedAdvice::SlowStick : StickSpeedAdvice::None;
    }
    // A USB 2 connection from here on.
    if (!fasterPort) {
        return StickSpeedAdvice::None;
    }
    switch (facts.stick) {
    case StickSpeedFacts::StickGeneration::UsbThreeCapable:
        return StickSpeedAdvice::SlowPort;
    case StickSpeedFacts::StickGeneration::UsbTwoOnly:
        return savesAreSlow ? StickSpeedAdvice::UsbTwoStick : StickSpeedAdvice::None;
    case StickSpeedFacts::StickGeneration::Unknown:
        break;
    }
    return StickSpeedAdvice::None;
}

}  // namespace seabass::domain
