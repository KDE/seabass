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

StickTrouble stickTroubleFor(const StickWriteState &now, const std::vector<StickTroubleNote> &all,
                             std::int64_t nowUnix)
{
    std::vector<StickTroubleNote> notes;
    std::copy_if(all.begin(), all.end(), std::back_inserter(notes),
                 [&](const StickTroubleNote &note) { return nowUnix - note.atUnix <= NotesCountSeconds; });
    // Two windows' notes need not be in order.
    std::stable_sort(notes.begin(), notes.end(),
                     [](const StickTroubleNote &a, const StickTroubleNote &b) { return a.atUnix < b.atUnix; });
    int writeErrors = 0;
    int readErrors = 0;
    int cleanSaves = 0;
    int repairs = 0;
    bool repairFailed = false;
    for (const StickTroubleNote &note : notes) {
        switch (note.event) {
        case Event::WriteError:
            ++writeErrors;
            cleanSaves = 0;
            break;
        case Event::ReadError:
            ++readErrors;
            break;
        case Event::CleanSave:
            if (++cleanSaves >= CleanSavesThatClear) {
                writeErrors = 0;
            }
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
