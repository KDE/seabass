// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "domain/track.hpp"

// Where a catalog row's cue origins record lives (#192), and a record
// written on its own, outside the app's save (the command line's sync).
// The app's saves record through gui/edit/changes/cue_origins_save.hpp,
// which names its records the same way.
namespace seabass::infrastructure::local
{

// The key of a catalog row's record on the stick of the catalog at
// `catalogPath` (a PIONEER folder or an Engine Library folder): its audio
// file's (the analysis ledger's key: normalizedPathKey of the path from
// the stick's root), or for a rekordbox row whose audio file is not
// there, "anlz:" and the key of the analysis file it names, which is
// where its cues are. Empty when it has neither.
std::string cueOriginsKeyOf(const std::string &catalogPath, const domain::Track &row);

// The library a row's lines are of: "engine" for an Engine row; for a
// rekordbox ("rekordbox", export.pdb) or OneLibrary ("onelibrary") row,
// the format, ":" and the key of the analysis file the row names
// (normalizedPathKey, from the stick's root), since two rows of one audio
// file naming two analysis files are two cue lists. The format alone for a
// row naming none.
std::string cueOriginsLibraryOf(const std::string &format, const std::string &analysisFile);

// The record's file of a catalog row (above); empty without a key.
std::string cueOriginsFileOf(const std::string &catalogPath, const domain::Track &row);

// Engine's cues as a writer is given them (rekordbox's timeline) moved onto
// Engine's own, as the writer stores them: `shiftMs` (the writer's
// cueTimelineShiftMs() for the row) taken off every start and loop end.
std::vector<domain::CuePoint> onEngineTimeline(std::vector<domain::CuePoint> cues, double shiftMs);

// What recordCueMovesNow() wrote, to take it back: the record file as it
// was before (its bytes, or that it was not there). Nothing written, empty.
struct CueOriginsWritten
{
    std::string file;
    bool existed = false;
    std::string bytes;
};

// One row's cue moves recorded at once, for a writer outside the app's
// save: `before` the row's cues now, `after` what is about to be written,
// both on the library's own timeline (row.format; an Engine row's as
// Engine stores them). The record file is written (durably, read back)
// before this returns; nothing is written when no cue moves. Throws,
// writing nothing, when the row has no key, or its record cannot be read,
// has a folder in its place or is damaged: the caller then writes no cue
// of the track. A caller whose cue write then fails puts the record back
// (putBackCueOrigins()): a continued line would otherwise say the cue is
// where it never got, and the DJ's first place would stand "moved since".
// Use settleCueOriginsAfterFailedWrite() for that: a write can fail with
// part of it in.
CueOriginsWritten recordCueMovesNow(const std::string &catalogPath, const domain::Track &row,
                                    const std::vector<domain::CuePoint> &before,
                                    const std::vector<domain::CuePoint> &after, const std::string &movedBy);

// The record file as recordCueMovesNow() found it: its bytes written back
// (durably), or the file taken away when it was new. Nothing when nothing
// was written. Throws when it cannot.
void putBackCueOrigins(const CueOriginsWritten &written);

// A row's cue write failed after recordCueMovesNow(catalogPath, row,
// before, ...) wrote `written`. `readAgain` reads the row's cues as they
// are after the failure. The record is written once more, as it was
// before plus the moves to what the row holds: byte for byte as it was
// when the row still holds `before`; with the moves of what landed when
// the write landed in part (Engine's cue columns have no transaction over
// them). When the row cannot be read again (`readAgain` throws or has no
// row), the record stays as written: a line that may say a cue moved where
// it did not costs less than a first place lost with a cue that did move.
// Returns why it was kept, empty when settled. Throws when the record
// cannot be written.
std::string settleCueOriginsAfterFailedWrite(
    const CueOriginsWritten &written, const std::string &catalogPath, const domain::Track &row,
    const std::vector<domain::CuePoint> &before,
    const std::function<std::optional<std::vector<domain::CuePoint>>()> &readAgain, const std::string &movedBy);

}  // namespace seabass::infrastructure::local
