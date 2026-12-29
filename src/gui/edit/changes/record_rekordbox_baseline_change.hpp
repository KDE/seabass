// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QString>
#include <QStringList>

#include <functional>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "domain/engine_update_planning.hpp"
#include "domain/rekordbox_baseline.hpp"
#include "gui/edit/pending_change.hpp"

namespace seabass::gui
{

// Sync after Rekordbox Export's record of the stick as its save leaves it:
// the rekordbox baseline (<stick>/Seabass/rekordbox-baseline.tsv.gz), the
// B of the next three-way plan (docs/sync-after-rekordbox-export-plan.md,
// "When the baseline is written", case 1). Staged last by the page.
//
// `next` is what the page would record if everything it staged lands
// (domain::nextBaseline). `appliedBy` names, for each staged change by its
// id as the save reports it (the wrapped id,
// "rekordbox-export-sync:sync:engine:6"), the item keys that change
// carries. The record is made after the commit, from the stick as the save
// left it:
//
//   - the items of every change that did not land keep the previous
//     baseline's value (domain::keepPreviousItems), so a save that stopped
//     at a failure records only what landed; `reusedIds`, the proposal's
//     keys of recorded playlists whose id rekordbox gave to another item
//     (domain::reusedPlaylistItemKey, #99), go with them, so the previous
//     record's old playlist is not put back under the id; but where the
//     old playlist's delete was staged and did not land (the page stages
//     it directly before the new one's create, so neither landed), the
//     record keeps the old playlist whole, so the next analysis offers
//     both again (with the old playlist's own declines under the id, none
//     of this save's about the new one);
//   - every rekordbox write of the changes that landed is merged as
//     Seabass's own (the origin ledger, domain::recordSeabassWrites);
//   - the pdb sequence is export.pdb's as the save left it, re-read, since
//     a restore onto rekordbox may have rewritten it;
//   - written atomically; nothing at all when no change landed.
//
// Registered in beforeSave(), not apply(): a save stopped by a failure or
// a cancel never reaches the last change, and what did land still has to
// be recorded. Then this change stays pending with the ones that did not
// land, and the retry records again on top of what this one wrote: the
// items of changes applied the first time keep the value recorded then.
//
// The baseline file is declared as a backup target, as absent when the
// stick has none yet (BackupTarget::removeOnRestoreIfAbsent), so Undo Last
// Save puts the previous one back, or takes away the first. Its companion
// (paths::stickRekordboxBaselineMore, #368) is declared the same way. This
// change does not write the companion: a record with a new #sha256 line
// leaves the companion's bound lines not counting, which is what dropping
// them would say.
//
// Counted as no unit: the summary sums every change's units under the
// first change's noun ("12 of 12 tracks added"), and a record of the save
// is not one of the things the user asked for. Unit "records", verb
// "recorded", for a save that holds nothing else.
class RecordRekordboxBaselineChange : public PendingChange
{
public:
    using AppliedBy = std::vector<std::pair<std::string, std::vector<std::string>>>;

    // stickRoot: the stick's root (UTF-8), where Seabass/ lives. The
    // export.pdb whose sequence is recorded is the save's rekordbox path.
    RecordRekordboxBaselineChange(std::string stickRoot, domain::RekordboxBaseline next, AppliedBy appliedBy,
                                  std::set<std::string> reusedIds = {});

    // The record this one replaces does not have all of Seabass's own
    // changes: a change that does not land keeps the new one like that.
    void replacesRecordNotInStep() { m_replacesRecordNotInStep = true; }

    // The keys `next` has its tracks under, where they are the stick's own
    // (application::StickTrackKeys, #474). Unset: baselinePathKey.
    void keyTracksBy(std::function<std::string(const std::string &stickRelativePath)> pathKeyOf)
    {
        m_pathKeyOf = std::move(pathKeyOf);
    }

    // The page could not tell which tracks were deleted and showed every new
    // one unticked, with why: once a save of it went to its end, that is settled
    // with these, the ones left unticked (settleLostDeletions).
    void settlesLostDeletions(std::vector<domain::DeletedTrack> leftOut) { m_leftOut = std::move(leftOut); }

    // The items the page offered and the save leaves open (offered, not
    // applied): a write onto rekordbox records no cue of theirs as
    // Seabass's, and leaves their marks as they were (#560).
    void leavesOpen(std::set<std::string> keys) { m_leftOpen = std::move(keys); }

    // What the page asked only because nothing recorded decides it
    // (domain::askedWithoutRecord, #570): one whose change does not land is
    // marked as left open.
    void asksAgain(std::set<std::string> keys) { m_asked = std::move(keys); }

    static QString idString();

    QString id() const override;
    QStringList targetPaths() const override { return {QString::fromStdString(m_stickRoot)}; }
    QString description() const override;
    QString unit() const override;
    int unitsWritten() const override { return 0; }
    QString verb() const override;
    QStringList formatsTouched() const override { return {}; }
    std::vector<BackupTarget> filesToBackup(SaveContext &ctx) const override;
    void beforeSave(SaveContext &ctx) override;
    ChangeOutcome apply(SaveContext &ctx) override;

private:
    std::string m_stickRoot;
    domain::RekordboxBaseline m_next;
    AppliedBy m_appliedBy;
    std::set<std::string> m_reusedIds;
    bool m_replacesRecordNotInStep = false;
    std::optional<std::vector<domain::DeletedTrack>> m_leftOut;
    std::function<std::string(const std::string &)> m_pathKeyOf;
    std::set<std::string> m_leftOpen;
    std::set<std::string> m_asked;
    bool m_recorded = false;  // a save that stopped wrote the record, and the retry goes on from it
};

}  // namespace seabass::gui
