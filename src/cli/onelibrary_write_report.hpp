// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstddef>
#include <string>

#include "application/ports/operation_log.hpp"
#include "cli/console.hpp"
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"

namespace seabass::cli
{

// #161 reporting for the CLI's own OneLibraryCueWriter instances -- the
// ones that do not go through the GUI's sharedOneLibraryWriter, so nothing
// else reads their unmadeReadBacks(): a write whose post-commit read-back
// could not be made is "written, but not checked". Not a failed write (the
// rows had already committed), and not a silent success either: before
// this, such a track was counted as synced with nothing said.
//
// One unmade read-back, reported as it happens: the warning names the file
// the write was for, the log line carries the detail with the caller's
// prefix, and the count goes up by one. This is the body of the writer
// handler (setUnmadeReadBackHandler), so a writer that reports from the
// moment it is made says the same words as one that reads the list after
// the write. `indent` pads the console warning for callers whose section
// prints its lines indented (the scan's does); the log line is never
// indented.
inline void uncheckedReadBackHandler(const std::string &fileName,
                                     const std::string &detail,
                                     application::OperationLog *log,
                                     const std::string &logPrefix,
                                     size_t &uncheckedCount,
                                     const std::string &indent = std::string())
{
    Console::warn(indent + "written to OneLibrary for \"" + fileName + "\", but it could not be read back to check");
    if (log != nullptr) {
        log->record(logPrefix + "written to OneLibrary for \"" + fileName
                    + "\" but the read-back could not be made: " + detail);
    }
    ++uncheckedCount;
}

// Call with the writer's unmadeReadBacks().size() from just before the
// write, as readBacksBefore. Every read-back the write added is warned
// about with the file it was written for and recorded in the log with its
// detail, and their count is returned so the caller counts them separately
// from synced and unwritten ("N of them written but not checked" in a
// summary).
inline size_t reportUncheckedReadBacks(infrastructure::onelibrary::OneLibraryCueWriter &writer,
                                       const std::string &fileName,
                                       size_t readBacksBefore,
                                       application::OperationLog *log,
                                       const std::string &logPrefix)
{
    const auto &unmade = writer.unmadeReadBacks();
    size_t unchecked = 0;
    for (size_t i = readBacksBefore; i < unmade.size(); ++i) {
        uncheckedReadBackHandler(fileName, unmade[i], log, logPrefix, unchecked);
    }
    return unchecked;
}

}  // namespace seabass::cli
