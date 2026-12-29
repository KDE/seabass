// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QString>
#include <QStringList>

#include <exception>
#include <memory>
#include <optional>
#include <string>

#include "domain/sync_planning.hpp"
#include "domain/track.hpp"
#include "gui/edit/changes/staged_track_check.hpp"
#include "gui/edit/pending_change.hpp"

namespace seabass::gui
{

// One sync plan: the source track's cues copied onto the matched track in
// the other catalog. The plan's direction decides which of the matched
// pair is the source and which the target.
//
// The analysis rider. With "Copy beat grids/waveforms from rekordbox to
// Engine" on in Preferences, a plan whose cues go from rekordbox (either
// format) to Engine carries a SyncAnalysisChange for its Engine row
// (setAnalysisRider()), inside this change rather than beside it: the page
// stages, unstages and replaces one change per row, and the session lists
// one, so nothing can take the cues and leave the analysis or the other
// way round, and a cancel between changes can never split them. The
// rider answers to this change's id (SyncAnalysisChange::rideIn()), runs
// after the cues in the same apply() and the same protection, declares its
// files with this change's, and says what it did in the save's summary
// note; this change's own count, description and verb stay what they
// were. A failure while writing the analysis fails this change, and so the
// save, as any write does.
class SyncPlanChange : public PendingChange
{
public:
    SyncPlanChange(QString rekordboxPath, QString enginePath, domain::SyncPlan plan, int itemCountHint);
    ~SyncPlanChange() override;

    // With this on, apply() first reads the target's cues as the catalog
    // holds them now and writes nothing (a skip, said in the summary)
    // unless they are still the cues the plan read
    // (domain::sameCuesAsRead): another save since the read, a sync or a
    // move of cues a few milliseconds off, would otherwise be written over
    // with what this plan read before it. Sync Cue Points' own plans and
    // its cue offset repairs set it.
    void setCheckTargetAsRead(bool check) { m_checkTargetAsRead = check; }
    // Both tracks are read for that check twice. In beforeSave(), before
    // the first write of the save: what changed on the stick since the
    // read (a player's cue, the stick out and back, #424), a damaged
    // Engine row, a rate nobody knows. And again in apply(), just before
    // the write: what an earlier change of this same save wrote onto
    // either side. A sync and a cue offset repair of one track in one save
    // were each read before the other wrote, so the second finds the cues
    // it read gone and writes nothing, rather than put them back over the
    // first's.
    // A track left alone by the look in beforeSave() is named as one that
    // changed on the stick after the user chose this
    // (changedSinceStagedNote()), for either page. With this on as well it
    // is counted in the summary as left alone with a note, and only that
    // look is taken: a conflict's chosen cues are staged after the track's
    // other cue write of the same save and write the complete set over it,
    // which a look in apply() would take for a change. Sync after Rekordbox
    // Export sets it.
    void setLeftAloneAsChosen(bool asChosen) { m_leftAloneAsChosen = asChosen; }
    bool notesWhyLeftAlone() const override { return m_leftAloneSinceChosen; }

    // Carries `rider` (see above). Null takes it away.
    void setAnalysisRider(std::unique_ptr<PendingChange> rider);
    bool hasAnalysisRider() const { return m_rider != nullptr; }

    const domain::Track &target() const;
    const domain::Track &source() const;

    QString id() const override;
    QString description() const override;
    QString subject() const override;
    QString unit() const override;
    QString verb() const override;
    QStringList formatsTouched() const override;
    bool opensExportPdb() const override { return formatsTouched().contains(QLatin1String("rekordbox")); }
    QStringList targetPaths() const override { return {m_rekordboxPath, m_enginePath}; }
    std::vector<NumberedRow> rowsByNumber() const override;
    std::vector<BackupTarget> filesToBackup(SaveContext &ctx) const override;
    // The analysis rider's (#471): it keeps the Engine analysis as the
    // original only when none is kept yet.
    QStringList stickPlacesNeeded() const override { return m_rider ? m_rider->stickPlacesNeeded() : QStringList(); }
    // The plan's cues, when the target is rekordbox or OneLibrary.
    std::vector<RekordboxWrite> rekordboxWrites() const override;
    void beforeSave(SaveContext &ctx) override;
    bool looksAtStickBeforeSave() const override { return true; }
    ChangeOutcome apply(SaveContext &ctx) override;

protected:
    const domain::SyncPlan &plan() const { return m_plan; }
    // The stick log's line for the write apply() made.
    virtual std::string logLine() const;
    // The source's cues this change copies, as read, when it copies only
    // some: then only they must still be there (setCheckTargetAsRead()).
    // Nothing: it copies the source's whole set, which must be unchanged.
    virtual std::optional<std::vector<domain::CuePoint>> sourceCuesCopied() const { return std::nullopt; }
    // The path a cue move of this change is recorded under in the track's
    // cue origins (#192, gui/edit/changes/cue_origins_save.hpp), before
    // the write: a sync writes the source's cues over the target's, and a
    // target cue it moves was where the DJ put it. Empty records nothing.
    virtual std::string cueOriginsMovedBy() const { return "sync"; }

private:
    std::unique_ptr<PendingChange> m_rider;
    QString m_rekordboxPath;
    QString m_enginePath;
    domain::SyncPlan m_plan;
    int m_itemCountHint;
    bool m_checkTargetAsRead = false;
    bool m_leftAloneAsChosen = false;
    bool m_leftAloneSinceChosen = false;
    // What beforeSave() found for setCheckTargetAsRead(): whether each
    // side still holds what was read, and if not, why. As a side that could
    // not be read until beforeSave() says otherwise.
    struct AsRead
    {
        SinceStaged target = SinceStaged::Unreadable;
        SinceStaged source = SinceStaged::Unreadable;
        // What the read of a side threw for the save to answer per change
        // (save_loop.cpp): an Engine row with a damaged cue blob as the
        // target, or one at a rate nobody knows as either side (#433).
        // Thrown again by apply(), as it was thrown, never from
        // beforeSave(), where it would stop the whole save over one track.
        std::exception_ptr unreadableRow;
    };
    std::optional<AsRead> m_asReadAtStart;
};

}  // namespace seabass::gui
