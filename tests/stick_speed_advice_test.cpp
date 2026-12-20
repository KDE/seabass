// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// What a slow stick is told (#351): each badge case, and each case that says
// nothing because the user can do nothing about it or Seabass cannot tell.

#include <iostream>
#include <string>

#include "domain/stick_speed_advice.hpp"

using namespace seabass::domain;
using Gen = StickSpeedFacts::StickGeneration;

namespace
{

int failures = 0;

const char *nameOf(StickSpeedAdvice advice)
{
    switch (advice) {
    case StickSpeedAdvice::None:
        return "none";
    case StickSpeedAdvice::SlowStick:
        return "slow stick";
    case StickSpeedAdvice::UsbTwoStick:
        return "USB 2 stick";
    case StickSpeedAdvice::SlowPort:
        return "slow port";
    }
    return "?";
}

void expect(const std::string &what, const StickSpeedFacts &facts, StickSpeedAdvice want)
{
    const StickSpeedAdvice got = stickSpeedAdviceFor(facts);
    if (got != want) {
        ++failures;
        std::cerr << "FAIL: " << what << ": " << nameOf(got) << ", wanted " << nameOf(want) << "\n";
    }
}

StickSpeedFacts facts(double link, Gen stick, std::optional<bool> faster, std::optional<double> median, int saves,
                      bool slowerThanItWas = false)
{
    StickSpeedFacts f;
    f.linkMbps = link;
    f.stick = stick;
    f.computerHasFasterPort = faster;
    f.medianBytesPerSec = median;
    f.saves = saves;
    f.slowerThanItWas = slowerThanItWas;
    return f;
}

}  // namespace

int main()
{
    const double slow = 10.0e6;
    const double fine = 30.0e6;

    // Slow stick: a USB 3 connection and slow saves, after enough of them.
    expect("slow stick on USB 3", facts(5000, Gen::UsbThreeCapable, false, slow, 3), StickSpeedAdvice::SlowStick);
    expect("slow stick, computer has nothing faster, still its own", facts(5000, Gen::Unknown, std::nullopt, slow, 5),
           StickSpeedAdvice::SlowStick);
    expect("10 Gbit/s link counts as USB 3", facts(10000, Gen::Unknown, std::nullopt, slow, 3), StickSpeedAdvice::SlowStick);
    expect("two saves are too few", facts(5000, Gen::UsbThreeCapable, false, slow, 2), StickSpeedAdvice::None);
    expect("a fine stick on USB 3", facts(5000, Gen::UsbThreeCapable, false, fine, 6), StickSpeedAdvice::None);
    expect("exactly the threshold is not slow", facts(5000, Gen::Unknown, std::nullopt, kSlowSaveBytesPerSec, 4),
           StickSpeedAdvice::None);
    expect("no saves measured", facts(5000, Gen::Unknown, std::nullopt, std::nullopt, 0), StickSpeedAdvice::None);

    // USB 2 stick: it only does USB 2, saves are slow, and a faster port exists.
    expect("USB 2 stick with a faster port", facts(480, Gen::UsbTwoOnly, true, slow, 3), StickSpeedAdvice::UsbTwoStick);
    expect("USB 2 stick, no faster port: nothing to do", facts(480, Gen::UsbTwoOnly, false, slow, 3), StickSpeedAdvice::None);
    expect("USB 2 stick, faster port not known", facts(480, Gen::UsbTwoOnly, std::nullopt, slow, 3), StickSpeedAdvice::None);
    expect("USB 2 stick that saves fast enough", facts(480, Gen::UsbTwoOnly, true, fine, 5), StickSpeedAdvice::None);
    expect("USB 2 stick, too few saves", facts(480, Gen::UsbTwoOnly, true, slow, 2), StickSpeedAdvice::None);

    // Slow port: USB 2 connection, a stick that can do USB 3, a faster port.
    expect("slow port", facts(480, Gen::UsbThreeCapable, true, std::nullopt, 0), StickSpeedAdvice::SlowPort);
    expect("slow port needs no saves, whatever they measured", facts(480, Gen::UsbThreeCapable, true, fine, 8),
           StickSpeedAdvice::SlowPort);
    expect("slow port, no faster port on the computer", facts(480, Gen::UsbThreeCapable, false, slow, 4), StickSpeedAdvice::None);
    expect("slow port, faster port not known", facts(480, Gen::UsbThreeCapable, std::nullopt, slow, 4), StickSpeedAdvice::None);
    expect("USB 2 link, stick generation not known: nothing said", facts(480, Gen::Unknown, true, slow, 5), StickSpeedAdvice::None);

    // The stick's own past wins; an unknown link says nothing.
    expect("slower than it was wins over a slow stick", facts(5000, Gen::UsbThreeCapable, false, slow, 5, true),
           StickSpeedAdvice::None);
    expect("slower than it was wins over a slow port", facts(480, Gen::UsbThreeCapable, true, slow, 5, true),
           StickSpeedAdvice::None);
    expect("link not known", facts(0, Gen::UsbThreeCapable, true, slow, 5), StickSpeedAdvice::None);

    if (failures != 0) {
        return 1;
    }
    std::cout << "stick_speed_advice_test: ok\n";
    return 0;
}
