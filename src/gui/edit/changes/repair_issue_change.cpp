// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/edit/changes/repair_issue_change.hpp"

#include <filesystem>
#include <memory>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "gui/edit/changes/change_helpers.hpp"
#include "gui/edit/changes/cue_origins_save.hpp"
#include "gui/edit/changes/moved_tag_links.hpp"
#include "gui/edit/format_write_session.hpp"
#include "gui/edit/save_context.hpp"
#include "infrastructure/engine/libdjinterop_engine_cleanup_writer.hpp"
#include "infrastructure/engine/libdjinterop_engine_cue_writer.hpp"
#include "infrastructure/fs_remove.hpp"
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/pdb_lookup.hpp"
#include "infrastructure/rekordbox/rekordbox_cleanup_writer.hpp"
#include "infrastructure/rekordbox/rekordbox_cue_writer.hpp"
#include "infrastructure/engine/engine_blob_check.hpp"
#include "infrastructure/paths/presence.hpp"

namespace seabass::gui
{

namespace fs = std::filesystem;

namespace
{

// The writers of one save's repairs for one format (SaveContext::shared):
// the format's cue writer and cleanup writer on the FormatWriteSession's
// write root (a scratch copy for a big batch), plus, for rekordbox, the
// best-effort OneLibrary mirror. rekordbox's cue merges go to small
// per-track .ANLZ files (backed up per item by the change); only its row
// removals touch export.pdb.
struct RepairWriterContext
{
    RepairWriterContext(const QString &format, const QString &path, int itemCountHint, SaveContext &ctx)
        : session(sharedFormatWriteSession(ctx, format.toStdString(), path.toStdString(), itemCountHint,
                                            "consistency-repair"))
    {
        std::string root = path.toStdString();
        if (format == "rekordbox") {
            rekordboxCues = std::make_unique<infrastructure::rekordbox::RekordboxCueWriter>(
                root, sharedAnlzPathIndex(ctx, path));
            rekordboxCues->setNamesNewCues(true);  // the row with the names goes
            rekordboxCleanup = std::make_unique<infrastructure::rekordbox::RekordboxCleanupWriter>(session.writeRoot());
            hasOneLibrary = infrastructure::onelibrary::OneLibraryCueWriter::existsFor(root);
        } else if (format == "engine") {
            engineCues = std::make_unique<infrastructure::engine::LibdjinteropEngineCueWriter>(session.writeRoot());
            // The scratch copy holds the database, not the audio.
            engineCues->setAudioRoot(session.realRoot());
            useSaveLeadIns(ctx, *engineCues, session.realRoot());
            engineCleanup =
                std::make_unique<infrastructure::engine::LibdjinteropEngineCleanupWriter>(
                    session.writeRoot(), [&ctx](const std::string &line) { ctx.log().record("consistency: " + line); });
        } else {
            // The save's one writer for this database -- see the same
            // change in SyncPlanChange for why a private instance is a
            // way to abort a save on a stick with both catalogs.
            oneLibrary = &sharedOneLibraryWriter(ctx, session.writeRoot(),
                                                  pathToUtf8(pathFromUtf8(root).parent_path()));
        }
    }

    // The save's session for this database, shared with every
    // other change that writes it -- see sharedFormatWriteSession().
    FormatWriteSession &session;
    std::unique_ptr<infrastructure::rekordbox::RekordboxCueWriter> rekordboxCues;
    std::unique_ptr<infrastructure::rekordbox::RekordboxCleanupWriter> rekordboxCleanup;
    std::unique_ptr<infrastructure::engine::LibdjinteropEngineCueWriter> engineCues;
    std::unique_ptr<infrastructure::engine::LibdjinteropEngineCleanupWriter> engineCleanup;
    // Owned by the save (SaveContext::shared), not by this context.
    infrastructure::onelibrary::OneLibraryCueWriter *oneLibrary = nullptr;
    bool hasOneLibrary = false;
};

}  // namespace

RepairIssueChange::RepairIssueChange(QString path, domain::LibraryConsistencyIssue issue, int itemCountHint)
    : m_path(std::move(path)), m_issue(std::move(issue)), m_itemCountHint(itemCountHint)
{
}

QString RepairIssueChange::id() const
{
    return "repair:" + issueKeyFor(m_issue);
}

QString RepairIssueChange::owner() const
{
    return QStringLiteral("library-health");
}

QString RepairIssueChange::description() const
{
    QString survivor = m_issue.survivor ? QString::fromStdString(m_issue.survivor->title) : QString("?");
    QString what = m_issue.survivorCues.empty()
        ? QString()
        : QStringLiteral("merge %1 cue(s) onto it, ").arg(m_issue.survivorCues.size());
    return QStringLiteral("Repair \"%1\" (%2): %3remove %4 broken row(s)")
        .arg(survivor, issueFormat(m_issue), what)
        .arg(m_issue.brokenGroup.size());
}

QString RepairIssueChange::verb() const
{
    return QStringLiteral("repaired");
}

QString RepairIssueChange::unit() const
{
    // See DeleteOrphanChange::unit() -- a person repairs an entry in
    // their library, not a row in a database.
    return QStringLiteral("entries");
}

QStringList RepairIssueChange::formatsTouched() const
{
    return {issueFormat(m_issue)};
}

// A repair merges cues onto the survivor and then removes the broken rows,
// so it touches the catalog as well as, when there is something to merge,
// the survivor's analysis file. It mirrors both onto OneLibrary.
std::vector<BackupTarget> RepairIssueChange::filesToBackup(SaveContext &ctx) const
{
    if (!m_issue.survivor) {
        return {};  // apply() reports the missing survivor
    }
    const QString format = issueFormat(m_issue);
    const WriteScope scope{.cueData = !m_issue.survivorCues.empty(),
                           .catalogRows = true,
                           .oneLibraryMirror = true};
    std::vector<BackupTarget> targets;
    for (const auto &file :
         filesWrittenFor(scope, {format.toStdString(), m_issue.survivor->sourceId}, m_path, ctx)) {
        targets.push_back({file, "consistency-repair"});
    }
    if (!m_issue.survivorCues.empty()) {
        domain::Track row = *m_issue.survivor;
        row.format = format.toStdString();
        if (auto origins = cueOriginsBackupTarget(m_path.toStdString(), row, "consistency-repair")) {
            targets.push_back(*origins);
        }
    }
    // The My Tags players find by export.pdb's ids (#625).
    if (format == "rekordbox") {
        std::vector<std::string> removed;
        for (const domain::Track &broken : m_issue.brokenGroup) {
            removed.push_back(broken.sourceId);
        }
        if (const auto tags = tagFileToBackup(ctx, m_path.toStdString(), removed)) {
            targets.push_back({*tags, "consistency-repair"});
        }
    }
    return targets;
}

void RepairIssueChange::beforeSave(SaveContext &ctx)
{
    m_sinceStaged = SinceStaged::Same;
    // Only a cue write can lose what a player set on the survivor; the
    // broken rows' files are gone, so no player plays and edits them.
    if (!m_issue.survivor || m_issue.survivorCues.empty()) {
        return;
    }
    domain::Track row = *m_issue.survivor;
    row.format = issueFormat(m_issue).toStdString();
    m_sinceStaged = cuesSinceStaged(ctx, m_path.toStdString(), row);
}

namespace
{

// The failure a repair ends in when the writer refuses the removal after all
// (OneLibrarySurvivorMissing): plain words, not the database's.
QString keptRowRefusedText(const domain::Track &survivor)
{
    return QStringLiteral("Could not remove the broken row of \"%1\" from Device Library Plus: the copy being kept "
                          "has no entry there that leads to its file, so the broken row's playlist entries have "
                          "nowhere to go. Nothing was written.")
        .arg(QString::fromStdString(survivor.title.empty() ? survivor.filename : survivor.title));
}

// What OneLibrary says of the row of the copy `issue` keeps, for each broken
// row the repair would take out of OneLibrary (#444): the first answer that
// holds the repair back (keptRowInPlusHolds()), else Fine, or NoWork when it
// takes none out. `root` is the repair's catalog path.
infrastructure::onelibrary::KeptRowInPlus
keptRowInPlusForRepair(SaveContext &ctx, RepairWriterContext &w, const std::string &root,
                       const domain::LibraryConsistencyIssue &issue)
{
    using Kept = infrastructure::onelibrary::KeptRowInPlus;
    using Row = infrastructure::onelibrary::OneLibraryCueWriter::ScannedRow;
    const domain::Track &survivor = *issue.survivor;
    const QString format = issueFormat(issue);
    if (survivor.filePath.empty()) {
        return Kept::NoWork;
    }
    std::set<std::string> asked;
    try {
        for (const auto &broken : issue.brokenGroup) {
            Kept answer = Kept::NoWork;
            if (format == "rekordbox") {
                // The rows apply() takes out of OneLibrary by path below.
                if (!w.hasOneLibrary || broken.filePath.empty() || !asked.insert(broken.filePath).second) {
                    continue;
                }
                answer = sharedOneLibraryWriter(ctx, root).keptRowFor(broken.filePath, survivor.filePath);
            } else if (format == "onelibrary") {
                // The rows it removes by id: those still as scanned.
                const std::int64_t contentId = std::stoll(broken.sourceId);
                if (w.oneLibrary->scannedRow(contentId, broken.filePath) != Row::AsScanned) {
                    continue;
                }
                answer = w.oneLibrary->keptRowForId(contentId, survivor.filePath);
            } else {
                return Kept::NoWork;
            }
            if (keptRowInPlusHolds(answer)) {
                return answer;
            }
        }
    } catch (const std::exception &) {
        return Kept::CannotTell;  // the database did not open
    }
    return Kept::Fine;
}

}  // namespace

ChangeOutcome RepairIssueChange::apply(SaveContext &ctx)
{
    m_keptRowHeld = false;
    m_fileHeld = false;
    if (!m_issue.survivor) {
        return ChangeOutcome::failure("This row has no survivor to repair onto.");
    }
    // The survivor's cues changed on the stick since the page worked out
    // the merge (#424): writing it would drop what changed. The whole
    // repair is left alone, the broken rows with it, and named.
    if (m_sinceStaged != SinceStaged::Same) {
        domain::Track row = *m_issue.survivor;
        row.format = issueFormat(m_issue).toStdString();
        noteChangedSinceStaged(ctx, row, m_sinceStaged, QStringLiteral("cues"), "consistency",
                               QStringLiteral("Its repair was left alone, the broken rows with it."));
        return ChangeOutcome::leaveAlone(leftAloneReason(m_sinceStaged));
    }
    const QString format = issueFormat(m_issue);
    const auto &survivor = *m_issue.survivor;
    // Looked at again, before anything of the repair is recorded or written:
    // the file of the copy to keep may have gone since the scan (#449).
    if (!survivor.filePath.empty()) {
        if (const std::error_code trouble = infrastructure::nameTroubleAt(survivor.filePath)) {
            ctx.addSummaryNote(QStringLiteral("\"%1\" was left as it was, so its broken rows were not removed. %2: %3.")
                                   .arg(QString::fromStdString(survivor.title.empty() ? survivor.filename : survivor.title),
                                        QString::fromStdString(survivor.filePath), QString::fromStdString(trouble.message())));
            ctx.log().record("consistency: left the repair alone, the kept copy's file " + survivor.filePath + ": "
                             + trouble.message());
            m_fileHeld = true;
            return ChangeOutcome::leaveAlone();
        }
        infrastructure::Looked kept;  // cannot tell
        try {
            kept = infrastructure::lookAt(pathFromUtf8(survivor.filePath));
        } catch (const std::exception &) {
        }
        if (!kept.isFile()) {
            const bool cannotTell = kept.cannotTell();
            ctx.addSummaryNote(
                (cannotTell ? QStringLiteral("\"%1\" was left as it was: the file of the copy that would be kept could "
                                             "not be read from the stick, so its broken rows were not removed. Check "
                                             "the stick, then scan again.")
                            : QStringLiteral("\"%1\" was left as it was: the file of the copy that would be kept is "
                                             "not on the stick, so its broken rows were not removed. Scan Library "
                                             "Health again."))
                    .arg(QString::fromStdString(survivor.title.empty() ? survivor.filename : survivor.title)));
            ctx.log().record("consistency: left the repair alone, the kept copy's file "
                             + std::string(cannotTell ? "could not be read: " : "is not there: ") + survivor.filePath);
            m_fileHeld = true;
            return ChangeOutcome::leaveAlone();
        }
    }
    if (!stillMissing(ctx, m_issue, m_path)) {
        m_fileHeld = true;
        return ChangeOutcome::leaveAlone();
    }
    std::string root = m_path.toStdString();
    RepairWriterContext &w = ctx.shared<RepairWriterContext>(
        "repair:" + format.toStdString(),
        [&]() { return std::make_unique<RepairWriterContext>(format, m_path, m_itemCountHint, ctx); });

    // OneLibrary's row of the copy being kept, asked for every broken row
    // the repair would take out of it, before anything of the repair is
    // recorded or written (#444). One that is missing, belongs to another
    // file or cannot be read leaves the whole repair alone, every broken row
    // with it, and the rest of the save goes on: the writer refuses that
    // removal too, but by then this repair has written and the whole save
    // goes back.
    if (const auto plus = keptRowInPlusForRepair(ctx, w, root, m_issue); keptRowInPlusHolds(plus)) {
        noteKeptRowInPlusHeld(ctx, survivor.title.empty() ? survivor.filename : survivor.title, plus,
                              QStringLiteral("the broken rows"), "consistency");
        m_keptRowHeld = true;
        return ChangeOutcome::leaveAlone();
    }

    // Where the survivor's cues were first (#192), recorded before anything
    // of the repair is written. A record that cannot be written leaves the
    // whole repair alone, the broken rows with it.
    if (!m_issue.survivorCues.empty()) {
        domain::Track row = survivor;
        row.format = format.toStdString();
        // recordCueWrite() asks this too, and would name the kept row (#433).
        for (const domain::Track &broken : m_issue.brokenGroup) {
            if (broken.sourceId == m_issue.survivorCuesFrom) {
                requirePlacedCues(ctx, root, broken, m_issue.survivorCues);
            }
        }
        try {
            recordCueWrite(ctx, root, row, m_issue.survivorCues, "duplicate-repair", w.engineCues.get());
        } catch (const infrastructure::engine::DamagedEngineRowError &) {
            throw;  // the save's own answer for a damaged row (save_loop.cpp)
        } catch (const std::exception &e) {
            sayOriginsNotRecorded(ctx, "consistency", row, e);
            return ChangeOutcome::skip();
        }
    }

    if (format == "rekordbox") {
        std::vector<std::pair<std::string, std::string>> removedToKept;
        for (const domain::Track &broken : m_issue.brokenGroup) {
            removedToKept.emplace_back(broken.sourceId, survivor.sourceId);
        }
        moveTagLinksAtTheEnd(ctx, root, removedToKept, "consistency-repair");
        if (!m_issue.survivorCues.empty()) {
            const auto *pathIndex = sharedAnlzPathIndex(ctx, m_path);
            const uint32_t survivorId = static_cast<uint32_t>(std::stoul(survivor.sourceId));
            auto analyzePath = pathIndex ? pathIndex->pathFor(survivorId)
                                         : infrastructure::rekordbox::findAnlzPathForTrackId(root, survivorId);
            if (analyzePath) {
                for (const auto &file : infrastructure::rekordbox::rekordboxCueFilesFor(root, *analyzePath)) {
                    ctx.backupOnce(file, "consistency-repair");
                }
            }
            w.rekordboxCues->writeHotCues(survivor.sourceId, m_issue.survivorCues);
            ctx.log().record("consistency: merged cues onto survivor id=" + survivor.sourceId);
            // The other half of the same library -- see
            // mirrorCuesToSharingRowsOrExplain(). This was best-effort, "same
            // convention as Clean Up's own survivor-cue mirror block",
            // and the convention was wrong: a repair that merges cues
            // onto the survivor in one format and not the other leaves
            // the two disagreeing, which is the exact state this whole
            // feature exists to remove.
            if (w.hasOneLibrary && !survivor.filePath.empty()) {
                auto &mirror = sharedOneLibraryWriter(ctx, root);
                const infrastructure::onelibrary::NamesForNewCues names(&mirror);
                const QString failed = mirrorCuesToSharingRowsOrExplain(
                    mirror, survivor.filePath,
                    analyzePath ? infrastructure::rekordbox::rekordboxCueFilesFor(root, *analyzePath) : std::vector<std::string>{},
                    m_issue.survivorCues, ctx, "consistency", QStringLiteral("merge the cues onto the survivor"));
                if (!failed.isEmpty()) {
                    return ChangeOutcome::failure(failed);
                }
            }
        }
        std::set<std::string> mirrored;
        for (const auto &broken : m_issue.brokenGroup) {
            w.rekordboxCleanup->removeTrackReplacingWith(broken.sourceId, survivor.sourceId);
            w.session.noteItemApplied();
            ctx.log().record("consistency: removed broken row id=" + broken.sourceId + " (\"" + broken.title
                             + "\"), replaced by survivor id=" + survivor.sourceId);
            // Once a path: the first removal takes every row of the file.
            if (w.hasOneLibrary && !broken.filePath.empty() && !survivor.filePath.empty()
                && mirrored.insert(broken.filePath).second) {
                try {
                    // Reassigns playlist membership onto the survivor
                    // instead of dropping it -- see OneLibraryCueWriter::
                    // removeTrackByPathReplacingWith()'s own comment.
                    sharedOneLibraryWriter(ctx, root).removeTrackByPathReplacingWith(broken.filePath, survivor.filePath);
                } catch (const infrastructure::onelibrary::OneLibraryRowMissing &e) {
                    // The broken row is not in Device Library Plus at
                    // all, so there is no second copy of it to remove and
                    // nothing left disagreeing. Brought into line with
                    // the cue mirror beside it, which asks
                    // hasTrackAtPath() first for exactly this reason:
                    // without it a repair failed outright on any stick
                    // whose Device Library Plus does not list the file,
                    // and 635 of 1118 tracks on a real stick are in that
                    // position.
                    ctx.log().record(std::string("consistency: OneLibrary does not list the broken row, nothing "
                                                 "to remove: ")
                                     + e.what());
                } catch (const infrastructure::onelibrary::OneLibrarySameRow &e) {
                    // One content row standing for both the broken copy
                    // and the survivor: already what the repair wants.
                    ctx.log().record(std::string("consistency: OneLibrary lists the broken row and the survivor "
                                                 "as one row, nothing to remove: ")
                                     + e.what());
                } catch (const infrastructure::onelibrary::OneLibrarySurvivorMissing &e) {
                    // The last guard behind the check at the top (#444): the
                    // database's own words stay in the log.
                    ctx.log().record(std::string("consistency: OneLibrary row removal refused: ") + e.what());
                    return ChangeOutcome::failure(keptRowRefusedText(survivor));
                } catch (const std::exception &e) {
                    // Was logged and carried on, which left the broken row
                    // gone from DeviceLibrary and still listed in Device
                    // Library Plus -- a player reading that half still
                    // offers the file the repair just removed, and the
                    // next consistency scan finds the issue it was told
                    // was fixed.
                    ctx.log().record(std::string("consistency: OneLibrary row removal failed: ") + e.what());
                    return ChangeOutcome::failure(
                        QStringLiteral("Could not remove the broken row from Device Library Plus: %1. The save "
                                       "stops here and puts back what this change wrote, so DeviceLibrary and "
                                       "Device Library Plus stay in agreement.")
                            .arg(QString::fromUtf8(e.what())));
                }
            }
        }
    } else if (format == "engine") {
        if (!m_issue.survivorCues.empty()) {
            w.engineCues->writeHotCues(survivor.sourceId, m_issue.survivorCues);
            w.session.noteItemApplied();
            ctx.log().record("consistency: merged cues onto survivor id=" + survivor.sourceId);
        }
        for (const auto &broken : m_issue.brokenGroup) {
            w.engineCleanup->removeTrackReplacingWith(broken.sourceId, survivor.sourceId);
            w.session.noteItemApplied();
            ctx.log().record("consistency: removed broken row id=" + broken.sourceId + " (\"" + broken.title
                             + "\"), replaced by survivor id=" + survivor.sourceId);
        }
    } else if (format == "onelibrary") {
        if (!m_issue.survivorCues.empty()) {
            // The survivor's row (its sourceId is its content id) and the
            // rows naming its analysis file, never another row of the file.
            const infrastructure::onelibrary::NamesForNewCues names(w.oneLibrary);
            writeOneLibraryRow(*w.oneLibrary, std::stoll(survivor.sourceId), m_issue.survivorCues);
            w.session.noteItemApplied();
            ctx.log().record("consistency: merged cues onto survivor \"" + survivor.title + "\"");
        }
        bool didAnything = !m_issue.survivorCues.empty();
        using Row = infrastructure::onelibrary::OneLibraryCueWriter::ScannedRow;
        for (const auto &broken : m_issue.brokenGroup) {
            // By id, as delete_orphan_change does (#417).
            const std::int64_t contentId = std::stoll(broken.sourceId);
            const Row row = w.oneLibrary->scannedRow(contentId, broken.filePath);
            // A rekordbox stick with OneLibrary lists a broken file in both
            // catalogs, so Repair All stages both repairs, and the rekordbox
            // one mirrors its row removal here first. The row being gone is
            // this repair already done, not a failure of the whole save.
            // Not for a row with no path, which that mirror leaves.
            if (row == Row::Gone && !broken.filePath.empty()) {
                didAnything = true;
                w.session.noteItemApplied();
                ctx.log().record("consistency: broken row \"" + broken.title + "\" already removed");
                continue;
            }
            if (row != Row::AsScanned) {
                ctx.log().record("consistency: broken row \"" + broken.title
                                 + "\" gone or changed since the scan, left as it is");
                continue;
            }
            try {
                w.oneLibrary->removeTrackByIdReplacingWithFile(contentId, survivor.filePath);
            } catch (const infrastructure::onelibrary::OneLibrarySurvivorMissing &e) {
                ctx.log().record(std::string("consistency: OneLibrary row removal refused: ") + e.what());
                return ChangeOutcome::failure(keptRowRefusedText(survivor));
            }
            didAnything = true;
            w.session.noteItemApplied();
            ctx.log().record("consistency: removed broken row \"" + broken.title + "\"");
        }
        if (!didAnything) {
            return ChangeOutcome::skip();
        }
    } else {
        return ChangeOutcome::failure("Unknown library format: " + format);
    }
    return ChangeOutcome::success();
}

std::vector<PendingChange::NumberedRow> RepairIssueChange::rowsByNumber() const
{
    const QString format = issueFormat(m_issue);
    std::vector<NumberedRow> rows;
    if (m_issue.survivor) {
        rows = numberedRowsOf(*m_issue.survivor, format, m_path);
    }
    for (const domain::Track &broken : m_issue.brokenGroup) {
        const auto more = numberedRowsOf(broken, format, m_path);
        rows.insert(rows.end(), more.begin(), more.end());
    }
    return rows;
}

}  // namespace seabass::gui
