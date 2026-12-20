// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <optional>

#include "domain/stick_performance.hpp"
#include "domain/stick_write_speed.hpp"

namespace seabass::domain
{

// What the user can do about a slow stick (#351), told only where they can
// do something about it: "the stick is slow", "this is a USB 2 stick and a
// USB 3 one would be faster here", "this port is slow and another is
// faster". Where Seabass cannot tell, it says nothing. The "Writes slowly"
// warning (a stick compared with its own past) comes first: when it shows,
// none of these does.
enum class StickSpeedAdvice
{
    None,
    // A USB 3 connection and saves that are slow all the same.
    SlowStick,
    // The stick itself only does USB 2, saves are slow, and this computer
    // has a faster port.
    UsbTwoStick,
    // Connected at USB 2 speed, the stick can do USB 3, and this computer
    // has a faster port.
    SlowPort,
};

// What is known of a stick and the computer it is in. Every field says
// "unknown" when it is: no guess is made from it.
struct StickSpeedFacts
{
    // The negotiated link in Mbps (480, 5000, ...); 0 when not known.
    double linkMbps = 0.0;
    enum class StickGeneration
    {
        Unknown,
        UsbTwoOnly,
        UsbThreeCapable,
    };
    StickGeneration stick = StickGeneration::Unknown;
    // Whether this computer has a faster USB socket than the one in use:
    // nullopt when it cannot be told (a controller may have no socket on
    // the outside), which is no badge.
    std::optional<bool> computerHasFasterPort;
    // The median write speed of the stick's real saves in this port, and
    // how many saves it is taken over; nullopt with none.
    std::optional<double> medianBytesPerSec;
    int saves = 0;
    // The "Writes slowly" warning (the stick against its own past) shows.
    bool slowerThanItWas = false;
};

// Real saves slower than this are slow for a stick whose link is fast
// enough: bytes per second. 15 MB/s is a starting point taken from plain
// file copies on two sticks (see #351: a good 64 GB stick wrote 26 to 51
// MB/s, a no-name one 9 to 12), not a measurement of Seabass saves; it is
// to be set from saves on real sticks in USB 2 and USB 3 ports.
constexpr double kSlowSaveBytesPerSec = 15.0e6;
// Saves needed before a stick's median says anything.
constexpr int kSlowSaveMinSaves = 3;
StickSpeedAdvice stickSpeedAdviceFor(const StickSpeedFacts &facts);

// What the stick card is told of a stick's speed: the stick against its own
// past (the "Writes slowly" warning), else the advice, with the median the
// saves wrote at for its text.
struct StickSpeedAnswer
{
    std::optional<SlowWriteWarning> warning;
    StickSpeedAdvice advice = StickSpeedAdvice::None;
    double medianBytesPerSec = 0.0;
};

}  // namespace seabass::domain
