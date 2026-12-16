// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace seabass::domain
{

// One thing that went wrong with a stick, or was put right (#364). Kept on
// this computer: a stick that takes no writes cannot keep it itself.
struct StickTroubleNote
{
    enum class Event {
        // The device gave an error while it was written to or read: not a
        // full stick, a missing permission or a file another program holds.
        WriteError,
        ReadError,
        // The file system check ran. Declined, or not started, is no note.
        RepairFailed,
        Repaired,
    };
    std::int64_t atUnix = 0;
    Event event = Event::WriteError;

    bool operator==(const StickTroubleNote &) const = default;
};

// The names the events are kept under; nullopt for one this version does
// not know.
std::string nameOf(StickTroubleNote::Event event);
std::optional<StickTroubleNote::Event> stickTroubleEventFrom(const std::string &name);

// What the system says of the stick now.
struct StickWriteState
{
    bool mountedReadOnly = false;
    // The device itself refuses writes, not only its file system; nullopt
    // where the system does not tell the two apart.
    std::optional<bool> deviceReadOnly;
    bool isSdCard = false;
};

enum class StickTrouble {
    None,
    // An SD card whose device refuses writes: its adapter has a switch.
    WriteProtectSwitch,
    // Mounted read-only and nothing else known: a stick pulled during a
    // write leaves that. Check the file system first.
    CheckFileSystem,
    // Do not take it to a gig.
    ProbablyWornOut,
};

// A stick read-only again this soon after a repair was not only pulled.
inline constexpr std::int64_t ReadOnlyAgainSeconds = 30 * 24 * 3600;
// One read error can be one bad spot; more are a stick going.
inline constexpr int ReadErrorsOfAWornStick = 2;

StickTrouble stickTroubleFor(const StickWriteState &now, const std::vector<StickTroubleNote> &notes,
                             std::int64_t nowUnix);

}  // namespace seabass::domain
