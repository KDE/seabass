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
        // A save failed on an error of the device (not a full stick, a
        // missing permission or a file another program holds), and a read
        // that did.
        WriteError,
        ReadError,
        // The file system check ran. Declined, or not started, is no note.
        RepairFailed,
        Repaired,
        // A save without an error, noted while a write error stands.
        CleanSave,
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

// One error can be a loose plug, a hub or one bad spot: more than one, each
// in a save (or a read) of its own, are a stick going.
inline constexpr int ErrorsOfAWornStick = 2;
// Saves without an error on that many different days after one, and it is
// let go. Not a few in a row: a stick that is wearing out works in between.
inline constexpr int CleanSavesThatClear = 3;
inline constexpr std::int64_t CleanSaveEverySeconds = 24 * 3600;
// Older notes say nothing of the stick any more.
inline constexpr std::int64_t NotesCountSeconds = 180LL * 24 * 3600;
// Pulling a stick early once more is no wear; read-only after that many
// repairs this close together is.
inline constexpr int RepairsOfAWornStick = 2;
inline constexpr std::int64_t RepairsCountSeconds = 30LL * 24 * 3600;

// The write errors still held against a stick: not let go since, not too old,
// and not from a clock that was ahead.
int standingWriteErrors(const std::vector<StickTroubleNote> &notes, std::int64_t nowUnix);

StickTrouble stickTroubleFor(const StickWriteState &now, const std::vector<StickTroubleNote> &notes,
                             std::int64_t nowUnix);

}  // namespace seabass::domain
