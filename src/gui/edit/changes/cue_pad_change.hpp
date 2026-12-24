// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QString>
#include <QStringList>

#include <optional>
#include <string>
#include <vector>

#include "domain/track.hpp"
#include "gui/edit/changes/track_rows.hpp"
#include "gui/edit/pending_change.hpp"
#include "infrastructure/rekordbox/rekordbox_cue_writer.hpp"

namespace seabass::gui
{

// What the user did to one hot cue pad of a track.
struct PadEdit
{
    enum class Kind
    {
        Set,    // a new cue, over whatever cue the pad had
        Move,   // the pad's cue to another place, its name and colour kept
        Clear,
    };
    Kind kind = Kind::Set;
    int pad = 1;  // 1 to 8
    // On rekordbox's timeline, as every position a page shows (Set, Move).
    double positionMs = 0.0;
    // Of a new cue (Set); empty for none. Engine then gives the pad its own
    // colour, as it has no cue without one.
    std::string name;
    std::string color;
};

// What the pad held in each library when the edit was made, on
// rekordbox's timeline; nothing for a free pad or a library without the track.
// DeviceLibrary and OneLibrary have it twice, for newer players and for older
// ones (hotCuePadOf()), and an export can have the two at different places.
struct PadHeld
{
    infrastructure::rekordbox::PadInLists rekordbox;
    infrastructure::rekordbox::PadInLists oneLibrary;
    std::optional<domain::CuePoint> engine;
};

// What a library's cue list has on hot cue pad `pad`. Engine keeps a cue and
// a loop on one pad side by side, so its loop is not what the pad's cue is.
std::optional<domain::CuePoint> cueOnPad(const std::vector<domain::CuePoint> &cues, int pad, const std::string &format);

// Why the edit cannot be made at all, and what to do; empty when it can. Reads
// on from "... was left alone: ". For a page to ask before staging, and asked
// again at the save.
QString padEditRefusal(const PadEdit &edit, const PadHeld &held, const TrackRows &rows);

// One hot cue pad of one track set, moved or cleared in every library on the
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
//
// Two edits of a track on two pads are two changes and both land. Two of one
// pad are one: the later takes the earlier's place (id()), so it has to be
// made with what the stick holds, not with what the first would have left.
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

private:
    struct Library;
    struct Plan;
    // Reads every library and looks for a reason to leave the track alone:
    // two sentences, why and what to do. Writes nothing.
    QString plan(SaveContext &ctx, Plan &plan) const;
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
};

}  // namespace seabass::gui
