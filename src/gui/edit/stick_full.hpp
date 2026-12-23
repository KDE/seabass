// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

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

}  // namespace seabass::gui
