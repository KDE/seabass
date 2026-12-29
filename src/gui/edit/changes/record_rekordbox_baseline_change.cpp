// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/edit/changes/record_rekordbox_baseline_change.hpp"
#include "gui/product_names.hpp"

#include <chrono>
#include <set>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include "gui/edit/changes/owned_change.hpp"
#include "gui/edit/rekordbox_baseline_ledger.hpp"
#include "gui/edit/save_context.hpp"
#include "infrastructure/engine/engine_import_state.hpp"
#include "infrastructure/local/deleted_tracks_record.hpp"
#include "infrastructure/local/rekordbox_baseline_file.hpp"
#include "infrastructure/local/rekordbox_baseline_more_file.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"

namespace seabass::gui
{

namespace
{

// What the user reads when the record could not be made. Their changes
// are on the stick; the page will merely ask about some of them again.
std::runtime_error notRecorded(const std::string &why)
{
    return std::runtime_error("Your changes are saved, but Seabass could not record how this save left the "
                              "rekordbox side (" + why + "), so Sync after "
                              + std::string(domain::product_names::kRekordbox)
                              + " Export may list some of them again.");
}

}  // namespace

RecordRekordboxBaselineChange::RecordRekordboxBaselineChange(std::string stickRoot, domain::RekordboxBaseline next,
                                                             AppliedBy appliedBy, std::set<std::string> reusedIds)
    : m_stickRoot(std::move(stickRoot))
    , m_next(std::move(next))
    , m_appliedBy(std::move(appliedBy))
    , m_reusedIds(std::move(reusedIds))
{
}

QString RecordRekordboxBaselineChange::idString()
{
    return rekordboxExportSyncOwner() + QStringLiteral(":baseline");
}

QString RecordRekordboxBaselineChange::id() const
{
    return idString();
}

QString RecordRekordboxBaselineChange::description() const
{
    return QStringLiteral("Record the rekordbox side as this save leaves it, for the next comparison");
}

QString RecordRekordboxBaselineChange::unit() const
{
    return QStringLiteral("records");
}

QString RecordRekordboxBaselineChange::verb() const
{
    return QStringLiteral("recorded");
}

std::vector<BackupTarget> RecordRekordboxBaselineChange::filesToBackup(SaveContext &ctx) const
{
    (void)ctx;
    BackupTarget target;
    target.file = pathToUtf8(infrastructure::paths::stickRekordboxBaseline(pathFromUtf8(m_stickRoot)));
    target.label = rekordboxExportSyncOwner().toStdString();
    target.removeOnRestoreIfAbsent = true;
    // The record's companion (#368) with it: Undo puts back both or
    // neither, and takes away one the save was the first to write.
    BackupTarget more = target;
    more.file = pathToUtf8(infrastructure::paths::stickRekordboxBaselineMore(pathFromUtf8(m_stickRoot)));
    return {target, more};
}

void RecordRekordboxBaselineChange::beforeSave(SaveContext &ctx)
{
    ctx.noteRekordboxBaselineRecordedBySave();
    // The change outlives the save loop's hooks: runSaveLoop() holds every
    // change until it returns, and runs the hooks before that.
    ctx.onAfterCommit([this, &ctx](const SaveContext::AfterCommit &after) {
        if (after.appliedIds.isEmpty()) {
            // Nothing landed (or the commit did not): the stick is as it
            // was, its backups may already be discarded, and a record now
            // would describe a save that did not happen.
            ctx.log().record("rekordbox baseline: nothing landed, nothing recorded");
            return;
        }
        if (ctx.rekordboxPath().isEmpty()) {
            throw notRecorded("this save has no rekordbox library");
        }
        std::string error;
        auto previous = infrastructure::local::readRekordboxBaseline(pathFromUtf8(m_stickRoot), &error);
        if (!error.empty()) {
            throw notRecorded("the record already on the stick cannot be read: " + error);
        }
        const BaselineKeyFunction pathKeyOf = m_pathKeyOf ? m_pathKeyOf : BaselineKeyFunction(baselinePathKey);
        if (previous && m_pathKeyOf) {
            previous = domain::rekeyed(std::move(*previous), pathKeyOf);
        }

        domain::RekordboxBaseline next = m_next;
        std::set<std::string> notLanded;
        std::set<std::string> landed;
        std::size_t changesNotLanded = 0;
        bool stoppedHalfway = false;
        for (const auto &[changeId, keys] : m_appliedBy) {
            // A change left alone as still to do did not land: its items
            // keep their previous values, so the next analysis offers them
            // again.
            const QString id = QString::fromStdString(changeId);
            if (!after.appliedIds.contains(id) || after.leftAloneIds.contains(id)) {
                ++changesNotLanded;
                stoppedHalfway = stoppedHalfway || !after.appliedIds.contains(id);
                notLanded.insert(keys.begin(), keys.end());
            } else {
                landed.insert(keys.begin(), keys.end());
            }
        }
        // The items a change that landed left alone (#488): not done. Also
        // where the change was credited with another key: an answer's row
        // with the conflict's, which leaves alone one of its members.
        for (const auto &key : after.itemKeysLeftAlone) {
            landed.erase(key);
            notLanded.insert(key);
        }
        std::set<std::string> keys = notLanded;
        std::vector<std::string> ofOldPlaylists;  // kept whole: who made them goes with them (#579)
        for (const auto &reusedKey : m_reusedIds) {
            const auto reused = domain::parseReusedPlaylistItemKey(reusedKey);
            if (!reused) {
                continue;
            }
            const std::string createKey = domain::playlistItemKey(reused->id);
            // The page stages the old playlist's delete before the new
            // one's create (stageSelected), so a delete staged and not
            // landed means the create did not land either. Where there is
            // no create (#126: Engine had the new path already, or the
            // rekordbox playlists sharing it are a conflict), the delete
            // is staged with the other deletes, late: what landed before
            // it under the id (tracks put into Engine's playlist at the
            // new path) cannot be recorded under the id while it holds
            // the old playlist, and is put back too.
            const bool deleteStaged = landed.count(reusedKey) || notLanded.count(reusedKey);
            const bool deleteLanded = landed.count(reusedKey) > 0;
            const domain::BaselinePlaylist *old = previous ? previous->findPlaylist(reused->id) : nullptr;
            if (deleteStaged && !deleteLanded && old && old->path == reused->recordedPath) {
                // Neither half on the stick: the record keeps the old
                // playlist whole, as before, so the next analysis finds the
                // reuse again and offers both halves. With its own declines
                // and none of this save's about the new playlist: those
                // cannot be recorded under the id while it holds the old
                // one, so they are asked again.
                keys.erase(reusedKey);
                keys.insert(createKey);
                keys.insert(domain::orderItemKey(reused->id));
                ofOldPlaylists.push_back(createKey);
                for (const auto &member : old->members) {
                    keys.insert(domain::memberItemKey(reused->id, member));
                    ofOldPlaylists.push_back(domain::memberItemKey(reused->id, member));
                }
                if (const domain::BaselinePlaylist *now = next.findPlaylist(reused->id)) {
                    for (const auto &member : now->members) {
                        keys.insert(domain::memberItemKey(reused->id, member));
                    }
                }
                const auto underTheId = [&](const std::string &declinedKey) {
                    const auto item = domain::parseItemKey(domain::leftOpenItem(declinedKey).value_or(declinedKey));
                    return item && item->playlistId == reused->id
                        && (item->kind == domain::ItemKey::Kind::Playlist || item->kind == domain::ItemKey::Kind::Member
                            || item->kind == domain::ItemKey::Kind::Order);
                };
                std::erase_if(next.declined, [&](const auto &entry) { return underTheId(entry.first); });
                for (const auto &[declinedKey, state] : previous->declined) {
                    if (underTheId(declinedKey)) {
                        next.declined.emplace(declinedKey, state);
                    }
                }
                continue;
            }
            // Puts back nothing: the rest reads the record as the plan did
            // (the old playlist deleted, or left on Engine as the DJ chose).
            keys.insert(reusedKey);
        }
        domain::keepPreviousItems(next, previous ? &*previous : nullptr, keys);
        // The page settled the id as the new playlist's, which it is not.
        if (previous && !ofOldPlaylists.empty()) {
            const bool known = previous->marksOwnAdditions && !previous->authorUnknown;
            const domain::ItemOrigins were(*previous);
            std::vector<std::pair<std::string, domain::ItemOrigin>> origins;
            for (const auto &item : ofOldPlaylists) {
                const domain::ItemOrigin was = were.of(item);
                origins.emplace_back(item, was == domain::ItemOrigin::Rekordbox && !known ? domain::ItemOrigin::Unknown : was);
            }
            domain::setItemOrigins(next, origins);
        }
        // A retry goes on from the record the stopped save wrote, unless that
        // save was undone since: the stick has an older one then, or none.
        const bool goesOn = m_recordedAt && previous && previous->recordedAtUnix >= *m_recordedAt;
        for (const auto &key : notLanded) {
            if ((!goesOn && m_asked.contains(key)) || (previous && domain::isLeftOpen(*previous, key))) {
                domain::markLeftOpen(next, key);
            }
        }
        const auto writes = seabassWritesFor(m_stickRoot, after.rekordboxWrites, pathKeyOf);
        std::set<std::string> cuesLeft = m_leftOpen;
        cuesLeft.insert(keys.begin(), keys.end());
        const auto unlisted = domain::recordSeabassWrites(next, writes, cuesLeft);

        // As the save left export.pdb: a restore onto rekordbox rewrites it.
        const auto pdb = infrastructure::engine::readRekordboxImportState({}, ctx.rekordboxPath().toStdString());
        if (!pdb.hasRekordboxLibrary) {
            throw notRecorded("export.pdb could not be read after the save");
        }
        next.pdbSequence = pdb.librarySequence;
        if (next.engineUuid.empty() && previous) {
            next.engineUuid = previous->engineUuid;
        }
        next.recordedAtUnix = std::chrono::duration_cast<std::chrono::seconds>(
                                  std::chrono::system_clock::now().time_since_epoch())
                                  .count();
        next.writer = baselineWriter();
        // The page left nothing open (m_next says so), but something of it
        // did not land: open after all, unless the record was in step.
        if (m_replacesRecordNotInStep && !notLanded.empty()) {
            next.authorUnknown = true;
        }

        const std::string label = rekordboxExportSyncOwner().toStdString();
        // The genres that count now, before the new record makes them
        // stale (#368 S3).
        const auto countedGenres = infrastructure::local::countedGenres(pathFromUtf8(m_stickRoot));
        if (!infrastructure::local::writeRekordboxBaseline(
                pathFromUtf8(m_stickRoot), next, [&](const std::string &path) { ctx.backupOnce(path, label); },
                &error)) {
            throw notRecorded(error);
        }
        m_recordedAt = next.recordedAtUnix;
        // Right after the record, always: the one function that writes g.
        std::string genresError;
        std::string genresNote;
        const bool genresRecorded = infrastructure::local::rewriteRecordedGenres(
            pathFromUtf8(m_stickRoot), countedGenres, after.genres,
            [&](const std::string &path) { ctx.backupOnceRemovable(path, label); }, &genresError, &genresNote,
            after.tags ? &*after.tags : nullptr);
        if (!genresNote.empty()) {
            ctx.log().record("rekordbox baseline: genres: " + genresNote);
        }
        ctx.log().record("rekordbox baseline: recorded at sequence " + std::to_string(next.pdbSequence) + ", "
                         + std::to_string(next.tracks.size()) + " track(s), " + std::to_string(next.playlists.size())
                         + " playlist(s), " + std::to_string(next.declined.size()) + " declined; "
                         + std::to_string(notLanded.size()) + " item(s) of " + std::to_string(changesNotLanded)
                         + " change(s) that did not land kept as before; " + std::to_string(writes.size() - unlisted.size())
                         + " of Seabass's own write(s) merged");
        ctx.noteRecordInStep(!next.authorUnknown);
        // Not after a save that stopped halfway: the page comes back. A
        // change that left its track alone stopped nothing.
        std::string lostError;
        if (m_leftOut && !stoppedHalfway) {
            if (infrastructure::local::settleLostDeletions(
                    pathFromUtf8(m_stickRoot), *m_leftOut,
                    [&](const std::string &path) { ctx.backupOnceRemovable(path, label); }, &lostError)) {
                // One that this export does not have was not on the page.
                ctx.addSummaryNote(QStringLiteral(
                    "Seabass lost its note of the tracks you deleted from this stick before. If a later rekordbox "
                    "export has one of them again, Sync after rekordbox Export selects it as a new track. Untick it "
                    "there to keep it off the stick."));
            } else {
                // Nothing is lost by it: new tracks stay unticked once more.
                ctx.log().record("rekordbox baseline: the new tracks left out were not noted: " + lostError);
            }
        }
        if (!genresRecorded) {
            ctx.log().record("rekordbox baseline: genres not recorded: " + genresError);
            const std::string what = after.tags ? "genres and My Tags" : "genres";
            throw std::runtime_error("Your changes are saved and recorded, but the " + what
                                     + " both libraries agree on could not be recorded with them (" + genresError
                                     + "), so Sync after " + std::string(domain::product_names::kRekordbox)
                                     + " Export asks about " + what + " rather than restores them.");
        }
    });
}

ChangeOutcome RecordRekordboxBaselineChange::apply(SaveContext &ctx)
{
    (void)ctx;
    // The record is made after the commit (beforeSave), from the stick as
    // the save left it; reaching here only means every change before this
    // one landed.
    return ChangeOutcome::success();
}

}  // namespace seabass::gui
