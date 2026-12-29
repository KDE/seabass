// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QString>

#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "domain/track.hpp"
#include "gui/edit/pending_change.hpp"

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
// Damaged: the cues are not as staged, or do not read, and the analysis
// files are damaged now the way the writers refuse them (cueFilesDamaged():
// there, but no valid analysis file, as a pulled stick leaves one). The
// track is left alone as for Unreadable, and the note says the file is
// damaged, not that the cues changed or the file is gone: what changed is
// not known. With `fileGoneIsOwnCase`, a file gone stays FileGone, damaged
// or not, for the change that takes it as Same.
enum class SinceStaged {
    Same,
    Changed,
    Unreadable,
    FileGone,
    Damaged,
};
// Why a change that found this is left alone: only something else read on
// the stick can be shown and offered again (#425), not a row that is
// damaged or gone.
inline LeftAloneReason leftAloneReason(SinceStaged since)
{
    return since == SinceStaged::Changed ? LeftAloneReason::ChangedSinceStaged : LeftAloneReason::Other;
}
SinceStaged cuesSinceStaged(SaveContext &ctx, const std::string &catalogPath, const domain::Track &track,
                            bool fileGoneIsOwnCase = false);

// The same for a change with a look of its own (Sync, Align Cue Points),
// once that look found the row's cues are not those it was made from: `now`
// is what it read, none when nothing could be read. Damaged, FileGone or
// Unreadable where that is what is known of the row, else Changed; never
// Same. A damaged analysis file reads as no cues, and must not be taken for
// a track whose cues somebody took off.
SinceStaged whyCuesNotAsRead(SaveContext &ctx, const std::string &catalogPath, const domain::Track &row,
                             const std::optional<std::vector<domain::CuePoint>> &now);

// Which of a track's annotation fields a change writes.
struct AnnotationFields
{
    bool rating = false;
    bool comment = false;
};

// `track`'s row `ref`, as a track of that one row: its format, id, cues,
// shift, analysis file, damage and rating and comment as that catalog
// holds them.
domain::Track rowOf(const domain::Track &track, const domain::CatalogRowRef &ref);

// The track's rating and comment (only the `fields` the change writes)
// as each library it writes them into holds them now, against what that
// library held when the change was staged: Engine's row; for rekordbox,
// export.pdb's rating byte (it takes no comment) and, when the stick has
// OneLibrary and the track is listed there, the OneLibrary row the
// change mirrors to; for OneLibrary, its row. The staged values are the
// track's CatalogRowRef annotation for that library, or the track's own
// for a track of one row. A row that cannot be read again counts as
// changed. Each library is read once per save, however many tracks.
// `changed`, when given, gets the fields that changed.
SinceStaged annotationSinceStaged(SaveContext &ctx, const std::string &catalogPath, const domain::Track &track,
                                  AnnotationFields fields, AnnotationFields *changed = nullptr);

// A row of a track that is not as it was when the change was staged, and
// what of it ("cues", "rating", ...).
struct RowSinceStaged
{
    domain::Track row;
    SinceStaged since;
    QString what;
};

// Every catalog row of `track` (each CatalogRowRef, a file listed twice in
// one catalog twice), each in its own catalog: its cues, then its `fields`
// of rating and comment. `catalogPathOf(format)` names the catalog the way
// the change names it to its writer; empty, the row counts as unreadable.
// The rows that are not as staged; none when all are.
std::vector<RowSinceStaged> everyRowSinceStaged(SaveContext &ctx, const domain::Track &track,
                                                const std::function<std::string(const std::string &)> &catalogPathOf,
                                                AnnotationFields fields);

// Closes what the checks above hold open for the whole save (Engine's
// m.db). The save calls it once every change's beforeSave() has run,
// before the first one writes.
void closeStagedTrackReaders(SaveContext &ctx);

// "rating", "comment" or "rating and comment", for the note.
QString annotationFieldsText(AnnotationFields fields);

// The note in the save's summary for a track left out because it changed
// on the stick after the user chose the change, and the line in the log.
// `what` names what changed ("cues", "rating", "comment"); `logTag` starts
// the log line ("copy-cues", "cleanup", ...). Damaged is said as
// noteDamagedCueFiles() says it, naming the row's library, with
// `alsoLeftIfDamaged` as its sentence on what else was left alone.
void noteChangedSinceStaged(SaveContext &ctx, const domain::Track &row, SinceStaged since, const QString &what,
                            const std::string &logTag, const QString &alsoLeftIfDamaged = {});

// The note itself: "<title> was left alone: its <what> changed on the
// stick after you chose this. Look at it again on this page and choose
// anew.", or that it could not be read again, or that its analysis file
// is gone or damaged, as `since` says (damaged without naming a library:
// noteChangedSinceStaged() names it).
QString changedSinceStagedNote(const std::string &title, const QString &what, SinceStaged since);
// The end of such a note: "Look at it again on this page and choose anew."
QString chooseAnewAdvice();

// The rows of `track`, one per library a folded one is in, for
// PendingChange::rowsByNumber(). `path` is the library of `format`, the
// others are found beside it. None for a file no library lists.
std::vector<PendingChange::NumberedRow> numberedRowsOf(const domain::Track &track, const QString &format,
                                                       const QString &path);

}  // namespace seabass::gui
