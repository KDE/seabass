// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <functional>
#include <string>

#include "application/ports/cancellation_token.hpp"
#include "application/ports/progress_reporter.hpp"
#include "infrastructure/engine/libdjinterop_engine_library_creator.hpp"

namespace seabass::infrastructure::local
{

// Which libraries a stick without one gets (#367).
struct EmptyLibrariesChoice
{
    bool deviceLibrary = true;  // PIONEER/rekordbox/export.pdb
    // PIONEER/rekordbox/exportLibrary.db. Only together with
    // deviceLibrary: Seabass finds a stick's rekordbox side by export.pdb.
    bool oneLibrary = true;
    bool engine = true;
    engine::EngineSchemaGeneration engineSchema = engine::EngineSchemaGeneration::V3;
};

struct EmptyLibrariesResult
{
    // Something was put on the stick, whether it stayed or not.
    bool stickWritten = false;
    bool cancelled = false;  // nothing was created
    std::string errorMessage;  // empty on success
    // Both sides were made, and the Engine one could not be told that it
    // knows this rekordbox library (#42): a player may offer an import.
    bool importNotRecorded = false;
};

// Why this stick gets no new libraries: it has one already, or a folder of
// one with something in it, or a place that cannot be looked at. One
// sentence for the user; empty when they can be created. What a creation
// of ours that was cut short left behind is no reason. Reads only.
std::string whyNoEmptyLibraries(const std::string &stickRoot);

// Puts empty libraries on the stick at `stickRoot`. They are built in a
// scratch folder on this computer first. On the stick each side's folder
// ("PIONEER/rekordbox", "Engine Library") is filled under another name
// beside its place, flushed, and then gets its name in one rename, the
// rekordbox side first: a stick pulled at any moment has a whole library
// or none, and at worst a "... .seabass-new" folder, which the next
// creation removes. Nothing on the stick is ever written over.
//
// `stickRoot` has to be a stick's (paths::isStickRoot()), and stay that very
// one: nothing is made at its place once it went (#308).
// whyNoEmptyLibraries() is asked first and once more right before the
// renames. `day`: YYYY-MM-DD. The caller holds the stick's write lock.
EmptyLibrariesResult createEmptyLibraries(const std::string &stickRoot, const EmptyLibrariesChoice &choice,
                                          const std::string &day, application::ProgressReporter &reporter,
                                          const application::CancellationToken &cancel);

// For tests: called with a step's name ("copied", "renamed rekordbox")
// once it is done; throwing there is that step's failure.
std::function<void(const std::string &step)> &emptyLibrariesStepForTesting();

}  // namespace seabass::infrastructure::local
