// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "domain/stick_trouble.hpp"

#include <algorithm>
#include <array>
#include <utility>

namespace seabass::domain
{

namespace
{

using Event = StickTroubleNote::Event;

constexpr std::array<std::pair<Event, const char *>, 4> Names{{
    {Event::WriteError, "write-error"},
    {Event::ReadError, "read-error"},
    {Event::RepairFailed, "repair-failed"},
    {Event::Repaired, "repaired"},
}};

}  // namespace

std::string nameOf(Event event)
{
    const auto at = std::find_if(Names.begin(), Names.end(), [&](const auto &name) { return name.first == event; });
    return at == Names.end() ? std::string() : at->second;
}

std::optional<Event> stickTroubleEventFrom(const std::string &name)
{
    const auto at = std::find_if(Names.begin(), Names.end(), [&](const auto &one) { return name == one.second; });
    return at == Names.end() ? std::nullopt : std::optional<Event>(at->first);
}

StickTrouble stickTroubleFor(const StickWriteState &now, const std::vector<StickTroubleNote> &notes,
                             std::int64_t nowUnix)
{
    int readErrors = 0;
    bool writeError = false;
    // The newest check of the file system, by its time: the notes of two
    // windows need not be in order.
    const StickTroubleNote *check = nullptr;
    for (const StickTroubleNote &note : notes) {
        writeError = writeError || note.event == Event::WriteError;
        readErrors += note.event == Event::ReadError ? 1 : 0;
        if ((note.event == Event::RepairFailed || note.event == Event::Repaired)
            && (!check || note.atUnix >= check->atUnix)) {
            check = &note;
        }
    }
    // Errors of the device stay said, whatever came after: flash does not
    // heal, and a repair mends the file system only.
    if (writeError || readErrors >= ReadErrorsOfAWornStick) {
        return StickTrouble::ProbablyWornOut;
    }
    if (!now.mountedReadOnly) {
        return StickTrouble::None;
    }
    if (now.deviceReadOnly == true) {
        return now.isSdCard ? StickTrouble::WriteProtectSwitch : StickTrouble::ProbablyWornOut;
    }
    if (check
        && (check->event == Event::RepairFailed || nowUnix - check->atUnix <= ReadOnlyAgainSeconds)) {
        return StickTrouble::ProbablyWornOut;
    }
    return StickTrouble::CheckFileSystem;
}

}  // namespace seabass::domain
