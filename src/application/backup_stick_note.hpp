// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstdint>
#include <string>

#include "application/stick_identity.hpp"
#include "domain/stick_comparison.hpp"

namespace seabass::application
{

// What a backup stick says of itself (#348): which stick it is a backup of,
// and what both had in common after the last update.
struct BackupStickNote
{
    StickIdentity mainStick;
    StickIdentity backup;  // the stick the note was written on
    std::int64_t updatedAtUnix = 0;
    std::string writer;
    domain::SticksInCommon inCommon;
};

// Whether `now` is the very stick the note names as `noted`, as it was
// formatted then. Stricter than isSameStick(): never by label and size, and
// a filesystem id known on one side only settles nothing. The id counts in
// any system's spelling ("1A2B-3C4D", "1a2b3c4d").
bool isNotedStick(const StickIdentity &noted, const StickIdentity &now);

// Whether what `note`, found on `backup`, says holds for these two sticks.
// If not, there is no note. Two sticks nothing tells apart have none.
bool noteCounts(const BackupStickNote &note, const StickIdentity &mainStick, const StickIdentity &backup);

}  // namespace seabass::application
