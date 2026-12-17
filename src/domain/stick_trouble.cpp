// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "domain/stick_trouble.hpp"

#include <algorithm>
#include <array>
#include <iterator>
#include <utility>

namespace seabass::domain
{

namespace
{

using Event = StickTroubleNote::Event;

constexpr std::array<std::pair<Event, const char *>, 5> Names{{
    {Event::WriteError, "write-error"},
    {Event::ReadError, "read-error"},
    {Event::RepairFailed, "repair-failed"},
    {Event::Repaired, "repaired"},
    {Event::CleanSave, "clean-save"},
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

namespace
{

// The notes that count, in the order of their times: two windows' need not
// be in order. One of a time yet to come was made by a clock that was ahead,
// and nobody knows what it came before.
std::vector<StickTroubleNote> notesThatCount(const std::vector<StickTroubleNote> &all, std::int64_t nowUnix)
{
    std::vector<StickTroubleNote> notes;
    std::copy_if(all.begin(), all.end(), std::back_inserter(notes), [&](const StickTroubleNote &note) {
        return note.atUnix <= nowUnix && nowUnix - note.atUnix <= NotesCountSeconds;
    });
    std::stable_sort(notes.begin(), notes.end(),
                     [](const StickTroubleNote &a, const StickTroubleNote &b) { return a.atUnix < b.atUnix; });
    return notes;
}

}  // namespace

int standingWriteErrors(const std::vector<StickTroubleNote> &all, std::int64_t nowUnix)
{
    int errors = 0;
    int cleanSaves = 0;
    std::int64_t lastClean = 0;
    for (const StickTroubleNote &note : notesThatCount(all, nowUnix)) {
        if (note.event == Event::WriteError) {
            ++errors;
            cleanSaves = 0;
        } else if (note.event == Event::CleanSave
                   && (cleanSaves == 0 || note.atUnix - lastClean >= CleanSaveEverySeconds)) {
            lastClean = note.atUnix;
            if (++cleanSaves >= CleanSavesThatClear) {
                errors = 0;
            }
        }
    }
    return errors;
}

StickTrouble stickTroubleFor(const StickWriteState &now, const std::vector<StickTroubleNote> &all,
                             std::int64_t nowUnix)
{
    const std::vector<StickTroubleNote> notes = notesThatCount(all, nowUnix);
    const int writeErrors = standingWriteErrors(all, nowUnix);
    int readErrors = 0;
    int repairs = 0;
    bool repairFailed = false;
    for (const StickTroubleNote &note : notes) {
        switch (note.event) {
        case Event::WriteError:
        case Event::CleanSave:
            break;  // standingWriteErrors()
        case Event::ReadError:
            ++readErrors;
            break;
        case Event::RepairFailed:
            repairFailed = true;
            break;
        case Event::Repaired:
            repairFailed = false;
            repairs += nowUnix - note.atUnix <= RepairsCountSeconds ? 1 : 0;
            break;
        }
    }
    if (writeErrors >= ErrorsOfAWornStick || readErrors >= ErrorsOfAWornStick) {
        return StickTrouble::ProbablyWornOut;
    }
    if (!now.mountedReadOnly) {
        return StickTrouble::None;
    }
    if (now.deviceReadOnly == true) {
        return now.isSdCard ? StickTrouble::WriteProtectSwitch : StickTrouble::ProbablyWornOut;
    }
    return repairFailed || repairs >= RepairsOfAWornStick ? StickTrouble::ProbablyWornOut
                                                          : StickTrouble::CheckFileSystem;
}

}  // namespace seabass::domain
