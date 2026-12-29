// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QString>
#include <QStringList>

#include <array>
#include <optional>
#include <string>
#include <vector>

#include "domain/track.hpp"
#include "gui/edit/changes/cue_pad_edit.hpp"
#include "gui/edit/changes/track_rows.hpp"
#include "gui/edit/pending_change.hpp"

namespace seabass::gui
{

// What a library's cue list has on hot cue pad `pad`. Engine keeps a cue and
// a loop on one pad side by side, so its loop is not what the pad's cue is.
std::optional<domain::CuePoint> cueOnPad(const std::vector<domain::CuePoint> &cues, int pad, const std::string &format);

// Why the edit cannot be made at all, and what to do; empty when it can. Reads
// on from "... was left alone: ". For a page to ask before staging, and asked
// again at the save.
QString padEditRefusal(const PadEdit &edit, const PadHeld &held, const TrackRows &rows);

// What a pad that holds a hot cue and a loop holds, in words: "pad 1 holds a
// hot cue at 1:01.3 and a loop at 0:05.1, and a player shows only one of
// them." (#516)
QString pairWords(int pad, const CueAndLoop &both);

// Every hot cue pad of a track, as `held` of an edit of it.
struct TrackPads
{
    // Pads 1 to 8. Nothing unless every library that lists the track could
    // be read: a pad whose cue does not read is not a free pad.
    std::optional<std::array<PadHeld, 8>> held;
    // Why there is nothing, and what to do; reads on from "... was left
    // alone: ".
    QString why;
    std::string detail;  // the raw text, for the log
};
// Reads each file once, an analysis file two libraries share too, and writes
// nothing on the stick, as the databases are read from a copy. Away from the
// screen's thread: a stick is slow. `rows` is what findTrackRows() gave.
TrackPads readTrackPads(const QString &pioneerRoot, const QString &enginePath, const TrackRows &rows);

// One hot cue pad of one track set, moved, named or cleared in every library on the
// stick that lists the track (#102): the analysis files DeviceLibrary keeps
// cues in, OneLibrary and Engine.
//
// The change holds the edit, never a cue list, and writes the one pad: every
// other cue, loop and memory cue of every list stays as the stick has it,
// whatever a page had shown.
//
// All libraries or none: every library is read and every reason to leave
// the track alone looked for before the first is written, trouble reading
// one included. A write that fails fails the save, which puts the libraries
// before it back.
//
// Where a cue set by hand is, the user chose: the record of where cues were
// first gets no line of it, and loses the pad's older ones (endCueOrigins()).
// A new name or colour alone leaves every library's own place, and the
// record's: its lines only get the name and colour too (labelCueOrigins()).
//
// Two edits of a track on two pads are two changes and both land. Two of one
// pad are one: the later takes the earlier's place (id()), so it has to be
// made with what the stick holds, not with what the first would have left
// (mergePadEdits()).
class CuePadChange : public PendingChange
{
public:
    CuePadChange(QString pioneerRoot, QString enginePath, std::string filePath, std::string title, PadEdit edit,
                 TrackRows rows, PadHeld held);

    static QString idFor(int pad, const std::string &filePath);

    QString id() const override;
    // With the rating and the comment, which write other parts of a track,
    // and with Add Cue, Analyse again and Restore original analysis, which
    // read the cues during the save as this does. Add Cue reads them through
    // the catalog cache, so apply() drops what that holds. Align, Sync and
    // Put Back write a list a page read before it: other editors, and a
    // session does not take two at a time.
    QString owner() const override;
    QString description() const override;
    QString subject() const override;
    QString unit() const override;
    QString verb() const override;
    bool notesWhyLeftAlone() const override { return true; }
    QStringList formatsTouched() const override;
    QStringList targetPaths() const override { return {m_pioneerRoot, m_enginePath}; }
    std::vector<BackupTarget> filesToBackup(SaveContext &ctx) const override;
    std::vector<RekordboxWrite> rekordboxWrites() const override;
    ChangeOutcome apply(SaveContext &ctx) override;

    // For a page to show, and to merge the next edit of the pad with.
    StagedPad staged() const { return {m_edit, m_rows, m_held}; }
    const std::string &filePath() const { return m_filePath; }
    // Whether it writes the pad of this row of a library: the ids are those
    // an Add Cue names its track by.
    bool writesPadOf(const QString &format, const QString &libraryPath, const QString &sourceId, int pad) const;
    // Why the last save left it alone, as its note says after "... was left
    // alone in every library: ". Empty when it did not. Once the save is over.
    QString whyLeftAlone() const { return m_whyLeftAlone; }

private:
    struct Library;
    struct Plan;
    // Reads every library and looks for a reason to leave the track alone:
    // two sentences, why and what to do. Writes nothing.
    QString plan(SaveContext &ctx, Plan &plan) const;
    domain::CueLabel labelFor(const std::string &format) const;
    // The edit made in the library's cues.
    void edit(Library &library) const;
    void write(SaveContext &ctx, Plan &plan, QString &at);
    domain::Track rowOf(const std::string &format, const CatalogRows &rows) const;

    QString m_pioneerRoot;
    QString m_enginePath;
    std::string m_filePath;
    std::string m_title;
    PadEdit m_edit;
    TrackRows m_rows;
    PadHeld m_held;
    // What the last apply() left in rekordbox's cue list.
    std::optional<std::vector<domain::CuePoint>> m_rekordboxCues;
    std::vector<domain::CuePoint> m_rekordboxCuesBefore;  // as read just before the write
    QString m_whyLeftAlone;
};

// Whether an Add Cue for pad `pad` of the track is among the changes staged
// in a session (LibraryEditSession::pendingIds()), in any library that lists
// it; and whether an edit of the pad is. The two do not go together: Add Cue
// writes the cue its page chose over whatever the edit left there, or the
// edit finds a pad that is not what it was. For a page to say so, and not to
// stage the second.
bool addCueStagedOn(const QStringList &stagedIds, int pad, const TrackRows &rows, const QString &pioneerRoot,
                    const QString &enginePath);
bool padEditStagedOn(const QStringList &stagedIds, int pad, const std::string &filePath);

}  // namespace seabass::gui
