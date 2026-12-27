// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <map>
#include <optional>
#include <string>
#include <vector>

#include "application/backup_stick_note.hpp"
#include "application/ports/cancellation_token.hpp"
#include "application/ports/progress_reporter.hpp"
#include "application/stick_identity.hpp"
#include "domain/stick_comparison.hpp"
#include "domain/stick_pairing.hpp"
#include "domain/track.hpp"

namespace seabass::gui
{

// One stick for Update Backup Stick (#348), read whole.
struct StickToCompare
{
    std::string root;
    // The libraries it has. One that could not be read is marked so.
    domain::ComparedStick libraries;
    // One Track per file its libraries name. The sizes are as measured on
    // the stick: OneLibrary's row says one of its own, which is not it.
    std::vector<domain::Track> files;
    // Places whose file is missing, or cannot be looked at, opened or told
    // from another's, and why, in a page's words: nothing is said of those.
    std::map<std::string, std::string> inDoubt;
};

// Reads only. `libraryPath` is any library folder of the stick, as
// readAllStickCatalogs() takes it. Throws application::OperationCancelled.
StickToCompare readStickToCompare(const std::string &libraryPath, application::ProgressReporter &progress,
                                  const application::CancellationToken &cancel);

struct SticksCompared
{
    StickToCompare main;
    StickToCompare backup;
    domain::PairedSticks paired;
    // What the backup stick says of the last update; unset when it says
    // nothing that holds for these two sticks.
    std::optional<application::BackupStickNote> note;
    // It has a note that cannot be read: what is wrong with it. `noteNewer`:
    // it is whole, and a later Seabass wrote it.
    std::string noteTrouble;
    bool noteNewer = false;
    domain::StickComparison comparison;
};

// What the main stick has otherwise than its backup. Writes neither: not for
// the GUI thread. Throws std::runtime_error when one has no library.
SticksCompared compareTwoSticks(const std::string &mainLibrary, const application::StickIdentity &mainStick,
                                const std::string &backupLibrary, const application::StickIdentity &backupStick,
                                application::ProgressReporter &progress, const application::CancellationToken &cancel);

}  // namespace seabass::gui
