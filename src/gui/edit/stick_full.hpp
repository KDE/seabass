// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstdint>
#include <exception>
#include <string>
#include <system_error>

#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/stick_backup/archive_file.hpp"

namespace seabass::gui
{

// A save that met "no space left" says that the stick is full, and what to
// do, whichever step met it (#416). An exFAT stick on Linux can go on
// refusing every write after one found it full, until about 2 MB are free
// or it is mounted again, hence the second half.

// The archive's and the record's writes say a full stick in their type; a
// std::filesystem call says it in its code.
inline bool isStickFull(const std::exception &e) noexcept
{
    if (dynamic_cast<const infrastructure::stick_backup::ArchiveDiskFullError *>(&e) != nullptr) {
        return true;
    }
    const auto *system = dynamic_cast<const std::system_error *>(&e);
    return system != nullptr && infrastructure::meansNoRoom(system->code());
}

// `nothingChanged` only where that is certain: before the save has written
// anything of the stick's own.
inline std::string stickFullMessage(bool nothingChanged)
{
    return std::string("Not saved: the stick is full.") + (nothingChanged ? " Nothing was changed." : "")
        + " Make room on it, then save again. If it seems to have room enough, take the stick out and put it back "
          "in first: after a write found it full, a stick can go on refusing until then.";
}

// The room a save needs and the room there is. Rounded away from each
// other, so the two never read the same.
inline std::string roomNeededSentence(std::uint64_t needed, std::uint64_t free)
{
    const auto megabytes = [](std::uint64_t bytes, bool up) {
        constexpr std::uint64_t Tenth = 1024 * 1024 / 10;
        const std::uint64_t tenths = bytes / Tenth + (up ? 1 : 0);
        return std::to_string(tenths / 10) + "." + std::to_string(tenths % 10) + " MB";
    };
    return "This save needs " + megabytes(needed, true)
        + " free, for its backup and to put everything back should a write fail, and " + megabytes(free, false)
        + " is free.";
}

// The same before anything is written, where what is missing is known
// (SaveContext::shortOfRoomToPutBack()).
inline std::string shortOfRoomMessage(std::uint64_t needed, std::uint64_t free)
{
    return "Not saved: there is not enough room on the stick. " + roomNeededSentence(needed, free)
        + " Nothing was changed. Make room on the stick, then save again.";
}

// The backup itself met the full stick, and what is missing is known
// (SaveContext::shortOfRoomForUndoCopy(), #471).
inline std::string stickFullMessage(std::uint64_t needed, std::uint64_t free)
{
    return "Not saved: the stick is full. Nothing was changed. " + roomNeededSentence(needed, free)
        + " Make room on the stick, then save again.";
}

}  // namespace seabass::gui
