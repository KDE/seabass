// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QString>

#include <string>

#include "domain/track.hpp"

namespace seabass::gui
{

class SaveContext;

// A track a change was staged on can change on the stick before Save: a
// player sets a cue on it while the stick is out, and the stick comes back
// (#424). A change that writes a track's cues from what was read at staging
// would write that cue over. So each such change reads the track again in
// its beforeSave(), which runs for every change of the save before the
// first one writes anything: what it finds then is the stick as the save
// found it, and an earlier change of the same save, or one of the same
// track saved with it, is never taken for a player's.

// The track's cues, as the stick holds them now, against its row's cues
// (in `track.format`, by `track.sourceId`) as read when the change was
// staged: positions to 1 ms where the row's rate
// is known, colour and name aside (cue colour never takes part).
// `catalogPath` is the library the row is from, the way the change names
// it to its writer. A row that cannot be read again counts as changed.
// FileGone: the analysis file the row names is not on the stick now (no
// .EXT, or one of 0 bytes), so its cues read as none; a change that leaves
// such a track out on its own, or brings the file back, may take that as
// Same, every other one leaves the track alone as for Unreadable.
enum class SinceStaged {
    Same,
    Changed,
    Unreadable,
    FileGone,
};
SinceStaged cuesSinceStaged(SaveContext &ctx, const std::string &catalogPath, const domain::Track &track);

// Which of a track's annotation fields a change writes.
struct AnnotationFields
{
    bool rating = false;
    bool comment = false;
};

// The track's rating and comment (only the `fields` the change writes)
// as each library it writes them into holds them now, against what that
// library held when the change was staged: Engine's row; for rekordbox,
// export.pdb's rating byte (it takes no comment) and, when the stick has
// OneLibrary and the track is listed there, the OneLibrary row the
// change mirrors to; for OneLibrary, its row. The staged values are the
// track's CatalogRowRef annotation for that library, or the track's own
// for a track of one row. A row that cannot be read again counts as
// changed. Each library is read once per save, however many tracks.
SinceStaged annotationSinceStaged(SaveContext &ctx, const std::string &catalogPath, const domain::Track &track,
                                  AnnotationFields fields);

// "rating", "comment" or "rating and comment", for the note.
QString annotationFieldsText(AnnotationFields fields);

// The note in the save's summary for a track left out because it changed
// on the stick after the user chose the change, and the line in the log.
// `what` names what changed ("cues", "rating", "comment"); `logTag` starts
// the log line ("copy-cues", "cleanup", ...).
void noteChangedSinceStaged(SaveContext &ctx, const domain::Track &row, SinceStaged since, const QString &what,
                            const std::string &logTag);

// The note itself: "<title> was left alone: its <what> changed on the
// stick after you chose this. Look at it again on this page and choose
// anew."
QString changedSinceStagedNote(const std::string &title, const QString &what);

}  // namespace seabass::gui
