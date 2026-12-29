// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// RecordRekordboxBaselineChange: Sync after Rekordbox Export's record of
// the rekordbox side, made after the commit of the page's save, on a copy
// of the anonymized fixture with both catalogs and the import counter
// levelled (export.pdb at 15132).
//
// 1. A first save records the baseline it was given, at export.pdb's
//    sequence after the save, readable; Undo takes the file away again.
// 2. Over an earlier baseline, Undo puts that one back byte for byte.
// 3. A save that stops at a failing change records the items of the
//    changes that landed and keeps the previous value of the others; a
//    save where nothing landed records nothing.
// 4. A wrapped SyncPlanChange onto rekordbox is in the ledger: the
//    track's cues are the written set, of Seabass origin.
// 5. #99: rekordbox gave the recorded "Old"'s id to a new playlist, and
//    the save stopped before the new one's create landed. The record
//    holds no playlist of the id, never "Old" again, whether or not the
//    old one's delete landed.
// 6. #126: the same id with no create (Engine had the new path), the
//    delete staged late and not reached, a member add before it landed:
//    the record keeps the old playlist whole, nothing of the new one's.
// 7. #155: a sync left alone (Sync cannot tell which OneLibrary row its
//    cues belong to) is not recorded as landed.
// 8. A sync onto Engine that meets a damaged Engine row is skipped, and
//    so is the change staged with it as one unit: neither landed, and
//    both tracks keep their previous record whole, rating and cue.
// 15. #488: a member an answer's row left alone keeps its previous record,
//     though the row was credited with the conflict's key alone.

#include <QCoreApplication>

#include <cassert>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <optional>
#include <memory>
#include <set>
#include <string>
#include <stdexcept>
#include <tuple>
#include <utility>

#include "gui/edit/changes/owned_change.hpp"
#include "gui/edit/changes/record_rekordbox_baseline_change.hpp"
#include "gui/edit/rekordbox_baseline_ledger.hpp"
#include "gui/edit/changes/restore_backups_change.hpp"
#include "infrastructure/local/deleted_tracks_record.hpp"
#include "infrastructure/local/recorded_my_tags.hpp"
#include "infrastructure/local/rekordbox_baseline_more_file.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "onelibrary_rows_fixture.hpp"
#include "rekordbox_baseline_fixture.hpp"

using namespace seabass;
using namespace seabass::gui;
using domain::CuePoint;
using domain::ValueOrigin;
namespace fs = std::filesystem;

namespace
{

std::shared_ptr<PendingChange> owned(std::unique_ptr<PendingChange> change)
{
    return std::shared_ptr<PendingChange>(ownedByRekordboxExportSync(std::move(change)));
}

std::shared_ptr<PendingChange> record(const testing::EngineChangeStick &stick, domain::RekordboxBaseline next,
                                      RecordRekordboxBaselineChange::AppliedBy appliedBy,
                                      std::set<std::string> reusedIds = {})
{
    return std::make_shared<RecordRekordboxBaselineChange>(testing::stickRootOf(stick), std::move(next),
                                                           std::move(appliedBy), std::move(reusedIds));
}

void reportError(const SaveLoopResult &result, const char *what)
{
    if (!result.error.isEmpty()) {
        std::cerr << what << ": " << result.error.toStdString() << "\n";
    }
    if (!result.warning.isEmpty()) {
        std::cerr << what << " (warning): " << result.warning.toStdString() << "\n";
    }
}

const QString SyncOntoEngineId = QStringLiteral("rekordbox-export-sync:sync:engine:6");

}  // namespace

// Stops the save after itself, as the DJ pressing Cancel would.
class CancellingChange : public PendingChange
{
public:
    explicit CancellingChange(QString id) : m_id(std::move(id)) {}
    QString id() const override { return m_id; }
    QString description() const override { return QStringLiteral("stops the save"); }
    QString unit() const override { return QStringLiteral("tracks"); }
    QStringList formatsTouched() const override { return {}; }
    ChangeOutcome apply(SaveContext &ctx) override
    {
        const_cast<application::CancellationToken &>(ctx.cancel()).cancel();
        return ChangeOutcome::success();
    }

private:
    QString m_id;
};

// A change of the page's that is one unit with others: the keys a cancel
// or a damaged Engine row takes the whole unit by.
class InUnit final : public OwnedChange
{
public:
    InUnit(std::unique_ptr<PendingChange> inner, QStringList keys)
        : OwnedChange(rekordboxExportSyncOwner(), std::move(inner)), m_keys(std::move(keys))
    {
    }
    QStringList unitKeys() const override { return m_keys; }

private:
    QStringList m_keys;
};

// A change of the page's that lands but leaves some of its items alone, as
// a membership change does with an add it cannot tell (#488).
class LeavesItems final : public OwnedChange
{
public:
    LeavesItems(std::unique_ptr<PendingChange> inner, std::vector<std::string> keys)
        : OwnedChange(rekordboxExportSyncOwner(), std::move(inner)), m_keys(std::move(keys))
    {
    }
    std::vector<std::string> itemKeysLeftAlone() const override { return m_keys; }

private:
    std::vector<std::string> m_keys;
};

// What the genre planner's save will do after the record (#368): write
// the record's companion once the commit is done, after the record, backed
// up first. Registered in beforeSave like the record, after it.
class GenresAfterRecord : public PendingChange
{
public:
    GenresAfterRecord(std::string stickRoot, std::map<infrastructure::local::GenreTrack, std::string> genres)
        : m_stickRoot(std::move(stickRoot)), m_genres(std::move(genres))
    {
    }
    QString id() const override { return QStringLiteral("test:genres"); }
    QString description() const override { return QStringLiteral("records genres"); }
    QString unit() const override { return QStringLiteral("records"); }
    QStringList formatsTouched() const override { return {}; }
    void beforeSave(SaveContext &ctx) override
    {
        ctx.onAfterCommit([this, &ctx](const SaveContext::AfterCommit &) {
            std::string error;
            const bool written = infrastructure::local::writeRekordboxBaselineGenres(
                pathFromUtf8(m_stickRoot), m_genres,
                [&](const std::string &path) { ctx.backupOnceRemovable(path, rekordboxExportSyncOwner().toStdString()); },
                &error);
            if (!written) {
                std::cerr << "genres: " << error << "\n";
            }
            assert(written);
        });
    }
    ChangeOutcome apply(SaveContext &) override { return ChangeOutcome::success(); }

private:
    std::string m_stickRoot;
    std::map<infrastructure::local::GenreTrack, std::string> m_genres;
};

// What Sync's change of the tags in Engine does around its writes (#369).
class ChangesTags : public PendingChange
{
public:
    ChangesTags(std::string stickRoot, std::string path, std::set<domain::MyTagName> tags, bool readable)
        : m_stickRoot(std::move(stickRoot)), m_path(std::move(path)), m_tags(std::move(tags)), m_readable(readable)
    {
    }
    QString id() const override { return QStringLiteral("test:tags"); }
    QString description() const override { return QStringLiteral("changes tags"); }
    QString unit() const override { return QStringLiteral("tags"); }
    QStringList formatsTouched() const override { return {}; }
    ChangeOutcome apply(SaveContext &ctx) override
    {
        std::string error;
        if (!infrastructure::local::noteTagsBeingWritten(
                pathFromUtf8(m_stickRoot), {},
                [&](const std::string &file) { ctx.backupOnceRemovable(file, rekordboxExportSyncOwner().toStdString()); },
                &error)) {
            throw std::runtime_error(error);
        }
        ctx.readTagsAfterCommit([path = m_path, tags = m_tags, readable = m_readable] {
            if (!readable) {
                throw std::runtime_error("the playlists could not be read");
            }
            infrastructure::local::TagsAfterCommit after;
            after.agreed = {{path, tags}};
            return after;
        });
        return ChangeOutcome::success();
    }

private:
    std::string m_stickRoot;
    std::string m_path;
    std::set<domain::MyTagName> m_tags;
    bool m_readable;
};

std::optional<std::string> genreOn(const testing::EngineChangeStick &stick,
                                   const infrastructure::local::GenreTrack &track)
{
    return infrastructure::local::recordedGenres(
               infrastructure::local::readRekordboxBaselineMore(pathFromUtf8(testing::stickRootOf(stick))))
        .genreOf(track.first, track.second);
}

// A track as the record keys it: its pathKey and exact stick-relative path.
infrastructure::local::GenreTrack genreTrackOf(const testing::EngineChangeStick &stick, const domain::Track &track)
{
    const domain::BaselineTrack row = testing::baselineRow(stick, track, 1, ValueOrigin::Rekordbox, 4000.0);
    return {row.pathKey, row.stickRelativePath};
}

fs::path companionFileOf(const testing::EngineChangeStick &stick)
{
    return infrastructure::paths::stickRekordboxBaselineMore(pathFromUtf8(testing::stickRootOf(stick)));
}

bool backedUp(const SaveLoopResult &saved, const fs::path &file)
{
    for (const std::string &named : recordFilesOf(saved.backups)) {
        if (pathFromUtf8(named) == file) {
            return true;
        }
    }
    return false;
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        std::cerr << "usage: record_rekordbox_baseline_change_test <tests/fixtures/anonymized_library>\n";
        return 2;
    }
    qputenv("SEABASS_IGNORE_REMOVABLE_MEDIA", "1");
    const fs::path fixture = pathFromUtf8(argv[1]);
    const fs::path scratch = testing::scratchRoot() / "record_rekordbox_baseline_change_test";
    fs::remove_all(scratch);
    fs::create_directories(scratch);
    testing::sandboxSeabassHome(scratch / "home");
    testing::sandboxSettings(scratch / "config");
    QCoreApplication app(argc, argv);

    // 1. The first save on a stick: the baseline as given, at the sequence
    //    the save left, readable; Undo removes it with m.db put back.
    {
        const auto stick = testing::makeEngineChangeStick(fixture, "record_first");
        testing::levelImportCounter(stick);
        const auto tracks = testing::rekordboxTracks(stick, 2);
        const std::string k1 = testing::keyOf(stick, tracks[0]);
        const std::string k2 = testing::keyOf(stick, tracks[1]);
        assert(!fs::exists(testing::baselineFileOf(stick)) && "the precondition: no baseline yet");
        const std::string dbBefore = testing::fileBytes(pathFromUtf8(stick.db));

        domain::RekordboxBaseline next;
        next.engineUuid = "uuid-test";
        next.tracks = {testing::baselineRow(stick, tracks[0], 3, ValueOrigin::Rekordbox, 5000.0),
                       testing::baselineRow(stick, tracks[1], std::nullopt, ValueOrigin::Unknown, 6000.0)};
        next.playlists = {domain::BaselinePlaylist{7, 0, false, "Set", {k1, k2}}};
        next.declined = {{"rating:" + k2, "abc"}};
        const SaveLoopResult saved = testing::saveChanges(
            {owned(testing::syncOntoEngine(stick)), record(stick, next, {{SyncOntoEngineId.toStdString(), {"cue:hot:1:" + k1}}})},
            stick.pioneerPath(), stick.enginePath());
        reportError(saved, "save");
        assert(saved.error.isEmpty() && saved.warning.isEmpty());
        assert((saved.appliedIds == QStringList{SyncOntoEngineId, RecordRekordboxBaselineChange::idString()}));
        assert(RecordRekordboxBaselineChange::idString() == QStringLiteral("rekordbox-export-sync:baseline"));

        assert(fs::exists(testing::baselineFileOf(stick)));
        const auto recorded = testing::readBaseline(stick);
        assert(recorded);
        assert(testing::pdbSequence(stick) == testing::FixtureSequence && "an Engine-only save leaves export.pdb");
        assert(recorded->pdbSequence == testing::FixtureSequence);
        assert(recorded->engineUuid == "uuid-test");
        assert(recorded->writer.rfind("Seabass ", 0) == 0 && recorded->recordedAtUnix > 0);
        assert(recorded->tracks.size() == 2);
        assert(recorded->tracks[0].pathKey == k1 && recorded->tracks[0].rating == 3
               && recorded->tracks[0].ratingOrigin == ValueOrigin::Rekordbox);
        assert(recorded->tracks[0].cues.size() == 1 && recorded->tracks[0].cues[0].cue.positionMs == 5000.0
               && recorded->tracks[0].cues[0].origin == ValueOrigin::Rekordbox);
        assert(recorded->tracks[1].pathKey == k2 && !recorded->tracks[1].rating);
        assert(recorded->playlists.size() == 1 && recorded->playlists[0].id == 7 && recorded->playlists[0].path == "Set");
        assert((recorded->playlists[0].members == std::vector<std::string>{k1, k2}));
        assert((recorded->declined == std::map<std::string, std::string>{{"rating:" + k2, "abc"}}));
        assert(testing::fileBytes(pathFromUtf8(stick.db)) != dbBefore);

        const SaveLoopResult undone = testing::undoSave(saved, stick.pioneerPath(), stick.enginePath());
        reportError(undone, "undo");
        assert(undone.error.isEmpty() && undone.appliedIds.size() == 1);
        assert(!fs::exists(testing::baselineFileOf(stick)) && "Undo takes away the baseline the save created");
        assert(testing::fileBytes(pathFromUtf8(stick.db)) == dbBefore);
        std::cout << "case 1 (first save records the baseline at 15132; Undo removes it) OK\n";
    }

    // 2. Over an earlier baseline: recorded anew, and Undo puts the earlier
    //    one back byte for byte.
    {
        const auto stick = testing::makeEngineChangeStick(fixture, "record_over_previous");
        testing::levelImportCounter(stick);
        const auto tracks = testing::rekordboxTracks(stick, 1);
        domain::RekordboxBaseline previous;
        previous.pdbSequence = 100;
        previous.tracks = {testing::baselineRow(stick, tracks[0], 1, ValueOrigin::Rekordbox, 4000.0)};
        testing::plantBaseline(stick, previous);
        const std::string planted = testing::fileBytes(testing::baselineFileOf(stick));

        domain::RekordboxBaseline next;
        next.tracks = {testing::baselineRow(stick, tracks[0], 5, ValueOrigin::Unknown, 4000.0)};
        const SaveLoopResult saved = testing::saveChanges(
            {owned(testing::syncOntoEngine(stick)), record(stick, next, {})}, stick.pioneerPath(), stick.enginePath());
        reportError(saved, "save");
        assert(saved.error.isEmpty() && saved.warning.isEmpty());
        const auto recorded = testing::readBaseline(stick);
        assert(recorded && recorded->pdbSequence == testing::FixtureSequence);
        assert(recorded->tracks.size() == 1 && recorded->tracks[0].rating == 5);
        assert(testing::fileBytes(testing::baselineFileOf(stick)) != planted);

        const SaveLoopResult undone = testing::undoSave(saved, stick.pioneerPath(), stick.enginePath());
        reportError(undone, "undo");
        assert(undone.error.isEmpty());
        assert(testing::fileBytes(testing::baselineFileOf(stick)) == planted && "Undo puts the earlier baseline back");
        std::cout << "case 2 (over an earlier baseline; Undo restores it byte for byte) OK\n";
    }

    // 2b. #560: a sync onto rekordbox over a cue rekordbox had marks what
    //     it replaced, and Undo takes the mark away with the record.
    {
        const auto stick = testing::makeEngineChangeStick(fixture, "record_replaced_mark");
        testing::levelImportCounter(stick);
        const auto tracks = testing::rekordboxTracks(stick, 1);
        const std::string k1 = testing::keyOf(stick, tracks[0]);
        domain::RekordboxBaseline previous;
        previous.pdbSequence = 100;
        previous.tracks = {testing::baselineRow(stick, tracks[0], std::nullopt, ValueOrigin::Rekordbox, 9000.0)};
        testing::plantBaseline(stick, previous);
        const std::string planted = testing::fileBytes(testing::baselineFileOf(stick));

        domain::RekordboxBaseline next;
        next.tracks = {testing::baselineRow(stick, tracks[0], std::nullopt, ValueOrigin::Rekordbox, 9000.0)};
        const auto sync = owned(testing::syncOntoRekordbox(stick, tracks[0], {CuePoint{CuePoint::Kind::Hot, 1, 1234.0, "", "synced"}}));
        const std::string syncId = sync->id().toStdString();
        const SaveLoopResult saved = testing::saveChanges({sync, record(stick, next, {{syncId, {"cue:hot:1:" + k1}}})},
                                                          stick.pioneerPath(), stick.enginePath());
        reportError(saved, "save");
        assert(saved.error.isEmpty() && saved.warning.isEmpty());
        const auto recorded = testing::readBaseline(stick);
        assert(recorded);
        const std::string mark = "seabass:cue:hot:2:" + k1;  // baselineRow puts its cue on pad 2
        if (!recorded->declined.contains(mark) || recorded->declined.at(mark) != "replaced 9000") {
            std::cerr << "FAIL #560: the record does not mark the cue the sync replaced\n";
        }
        assert(recorded->declined.contains(mark) && recorded->declined.at(mark) == "replaced 9000");

        const SaveLoopResult undone = testing::undoSave(saved, stick.pioneerPath(), stick.enginePath());
        reportError(undone, "undo");
        assert(undone.error.isEmpty());
        assert(testing::fileBytes(testing::baselineFileOf(stick)) == planted && "Undo puts the earlier record back");
        const auto afterUndo = testing::readBaseline(stick);
        assert(afterUndo && !afterUndo->declined.contains(mark) && "Undo takes the mark away");
        std::cout << "case 2b (#560: the cue a sync replaced is marked; Undo takes the mark away) OK\n";
    }

    // 3. A save that stops on request: the landed change's item is
    //    recorded, the one not reached keeps the previous value. A save that
    //    FAILS after a change landed goes back whole and records nothing,
    //    and so does one whose first change fails.
    {
        const auto stick = testing::makeEngineChangeStick(fixture, "record_stopped");
        testing::levelImportCounter(stick);
        const auto tracks = testing::rekordboxTracks(stick, 2);
        const std::string k1 = testing::keyOf(stick, tracks[0]);
        const std::string k2 = testing::keyOf(stick, tracks[1]);
        domain::RekordboxBaseline previous;
        previous.pdbSequence = 100;
        previous.tracks = {testing::baselineRow(stick, tracks[0], 1, ValueOrigin::Rekordbox, 4000.0),
                           testing::baselineRow(stick, tracks[1], 1, ValueOrigin::Rekordbox, 4000.0)};
        testing::plantBaseline(stick, previous);

        domain::RekordboxBaseline next;
        next.tracks = {testing::baselineRow(stick, tracks[0], 3, ValueOrigin::Unknown, 4000.0),
                       testing::baselineRow(stick, tracks[1], 3, ValueOrigin::Unknown, 4000.0)};
        const QString failId = QStringLiteral("rekordbox-export-sync:fail");
        const QString stopId = QStringLiteral("rekordbox-export-sync:stop");
        const RecordRekordboxBaselineChange::AppliedBy appliedBy = {
            {SyncOntoEngineId.toStdString(), {"rating:" + k1}}, {failId.toStdString(), {"rating:" + k2}}};
        const SaveLoopResult saved = testing::saveChanges(
            {owned(testing::syncOntoEngine(stick)), std::make_shared<CancellingChange>(stopId),
             std::make_shared<testing::FailingChange>(failId), record(stick, next, appliedBy)},
            stick.pioneerPath(), stick.enginePath());
        assert(saved.cancelled && saved.failedId.isEmpty());
        assert((saved.appliedIds == QStringList{SyncOntoEngineId, stopId}) && "the record change itself was not reached");
        const auto recorded = testing::readBaseline(stick);
        assert(recorded && recorded->pdbSequence == testing::FixtureSequence);
        assert(recorded->tracks.size() == 2);
        assert(recorded->findTrack(k1)->rating == 3 && recorded->findTrack(k1)->ratingOrigin == ValueOrigin::Unknown
               && "landed: the new value");
        assert(recorded->findTrack(k2)->rating == 1 && recorded->findTrack(k2)->ratingOrigin == ValueOrigin::Rekordbox
               && "did not land: the previous value and origin");

        {
            const std::string baselineBefore = testing::fileBytes(testing::baselineFileOf(stick));
            const SaveLoopResult failed = testing::saveChanges(
                {owned(testing::syncOntoEngine(stick)), std::make_shared<testing::FailingChange>(failId),
                 record(stick, next, appliedBy)},
                stick.pioneerPath(), stick.enginePath());
            assert(failed.failedId == failId && failed.appliedIds.isEmpty() && failed.rolledBack);
            assert(testing::fileBytes(testing::baselineFileOf(stick)) == baselineBefore
                   && "the change that ran went back with the save, so nothing is recorded");
        }

        const std::string before = testing::fileBytes(testing::baselineFileOf(stick));
        const SaveLoopResult nothing = testing::saveChanges(
            {std::make_shared<testing::FailingChange>(failId), record(stick, next, appliedBy)}, stick.pioneerPath(),
            stick.enginePath());
        assert(nothing.failedId == failId && nothing.appliedIds.isEmpty());
        assert(testing::fileBytes(testing::baselineFileOf(stick)) == before && "nothing landed, nothing recorded");
        std::cout << "case 3 (a stopped save records only what landed; nothing landed records nothing) OK\n";
    }

    // 3b. #570: a question answered whose change is not reached is open
    //     again, also on a first record. The retry goes on from the record
    //     the stopped save wrote.
    {
        const auto stick = testing::makeEngineChangeStick(fixture, "record_stopped_open");
        testing::levelImportCounter(stick);
        const QString stopId = QStringLiteral("rekordbox-export-sync:stop");
        const QString lateId = QStringLiteral("rekordbox-export-sync:late");
        domain::RekordboxBaseline next;
        next.tracks = {testing::baselineRow(stick, testing::rekordboxTracks(stick, 1)[0], 3, ValueOrigin::Unknown, 4000.0)};
        domain::markLeftOpen(next, "track:nobody answered");
        auto change = std::make_shared<RecordRekordboxBaselineChange>(
            testing::stickRootOf(stick), next,
            RecordRekordboxBaselineChange::AppliedBy{{SyncOntoEngineId.toStdString(), {"track:landed"}},
                                                     {lateId.toStdString(), {"track:late"}}});
        change->asksAgain({"track:landed", "track:late", "track:nobody answered"});
        const SaveLoopResult saved = testing::saveChanges(
            {owned(testing::syncOntoEngine(stick)), std::make_shared<CancellingChange>(stopId),
             std::make_shared<testing::FailingChange>(lateId), change},
            stick.pioneerPath(), stick.enginePath());
        assert(saved.cancelled);
        const auto stopped = testing::readBaseline(stick);
        assert(stopped && domain::isLeftOpen(*stopped, "track:late") && "answered, not reached: open again");
        assert(!domain::isLeftOpen(*stopped, "track:landed") && domain::isLeftOpen(*stopped, "track:nobody answered"));

        const SaveLoopResult retried =
            testing::saveChanges({std::make_shared<CancellingChange>(lateId), change}, stick.pioneerPath(), stick.enginePath());
        assert(retried.appliedIds.contains(lateId));
        const auto again = testing::readBaseline(stick);
        assert(again && !domain::isLeftOpen(*again, "track:late") && "landed with the retry");
        assert(!domain::isLeftOpen(*again, "track:landed") && domain::isLeftOpen(*again, "track:nobody answered"));

        // Stopped, undone (the record is gone with it), and stopped again.
        auto anew = std::make_shared<RecordRekordboxBaselineChange>(
            testing::stickRootOf(stick), next,
            RecordRekordboxBaselineChange::AppliedBy{{stopId.toStdString(), {"track:landed"}},
                                                     {lateId.toStdString(), {"track:late"}}});
        anew->asksAgain({"track:landed", "track:late", "track:nobody answered"});
        for (int time = 0; time < 2; ++time) {
            fs::remove(testing::baselineFileOf(stick));
            const SaveLoopResult halfway = testing::saveChanges(
                {std::make_shared<CancellingChange>(stopId), std::make_shared<testing::FailingChange>(lateId), anew},
                stick.pioneerPath(), stick.enginePath());
            assert(halfway.cancelled && halfway.appliedIds.contains(stopId));
            const auto open = testing::readBaseline(stick);
            assert(open && domain::isLeftOpen(*open, "track:late") && "not reached: open, the second time too");
        }
        std::cout << "case 3b (#570: an answer that did not land is asked again, also after a retry) OK\n";
    }

    // 4. The ledger: a wrapped sync onto a rekordbox track writes its cues,
    //    and the record has them as the track's set, of Seabass origin,
    //    in place of what `next` said.
    {
        const auto stick = testing::makeEngineChangeStick(fixture, "record_ledger");
        testing::levelImportCounter(stick);
        const auto tracks = testing::rekordboxTracks(stick, 1);
        const std::string k1 = testing::keyOf(stick, tracks[0]);
        domain::RekordboxBaseline next;
        next.tracks = {testing::baselineRow(stick, tracks[0], std::nullopt, ValueOrigin::Unknown, 9000.0)};
        const auto sync = owned(testing::syncOntoRekordbox(stick, tracks[0], {CuePoint{CuePoint::Kind::Hot, 1, 1234.0, "", "synced"}}));
        const QString syncId = QStringLiteral("rekordbox-export-sync:sync:rekordbox:") + QString::fromStdString(tracks[0].sourceId);
        assert(sync->id() == syncId);
        const SaveLoopResult saved = testing::saveChanges(
            {sync, record(stick, next, {{syncId.toStdString(), {"cue:hot:1:" + k1, "cue:hot:2:" + k1}}})},
            stick.pioneerPath(), stick.enginePath());
        reportError(saved, "save");
        assert(saved.error.isEmpty() && saved.warning.isEmpty());
        assert(saved.appliedIds.size() == 2);
        const auto recorded = testing::readBaseline(stick);
        assert(recorded && recorded->pdbSequence == testing::FixtureSequence);
        const auto &row = *recorded->findTrack(k1);
        assert(row.cues.size() == 1);
        assert(row.cues[0].cue.kind == CuePoint::Kind::Hot && row.cues[0].cue.hotCueNumber == 1
               && row.cues[0].cue.positionMs == 1234.0 && row.cues[0].origin == ValueOrigin::Seabass);
        assert(!row.rating && row.ratingOrigin == ValueOrigin::Unknown && "no rating written, none recorded");
        std::cout << "case 4 (a wrapped sync onto rekordbox is in the ledger, Seabass origin) OK\n";
    }

    // 5. #99: the record says playlist 9 is "Old" holding k1; rekordbox
    //    gave id 9 to "New", holding k2. The page staged "Old"'s delete
    //    (its key the plan's own) in a change that lands, and "New"'s
    //    create with its member in one the save never reaches. `next` is
    //    the record if all of it had landed: 9 is "New" with k2.
    for (const bool deleteLanded : {true, false}) {
        const auto stick = testing::makeEngineChangeStick(
            fixture, deleteLanded ? "record_reused_delete_landed" : "record_reused_delete_unticked");
        testing::levelImportCounter(stick);
        const auto tracks = testing::rekordboxTracks(stick, 2);
        const std::string k1 = testing::keyOf(stick, tracks[0]);
        const std::string k2 = testing::keyOf(stick, tracks[1]);
        domain::RekordboxBaseline previous;
        previous.pdbSequence = 100;
        previous.tracks = {testing::baselineRow(stick, tracks[0], 1, ValueOrigin::Rekordbox, 4000.0),
                           testing::baselineRow(stick, tracks[1], 1, ValueOrigin::Rekordbox, 4000.0)};
        previous.playlists = {domain::BaselinePlaylist{9, 0, false, "Old", {k1}}};
        testing::plantBaseline(stick, previous);

        domain::RekordboxBaseline next = previous;
        next.playlists = {domain::BaselinePlaylist{9, 0, false, "New", {k2}}};
        const std::string reused = domain::reusedPlaylistItemKey(9, "Old");
        const QString failId = QStringLiteral("rekordbox-export-sync:fail");
        const QString stopId = QStringLiteral("rekordbox-export-sync:stop");
        RecordRekordboxBaselineChange::AppliedBy appliedBy = {{failId.toStdString(), {"playlist:9", "member:9:" + k2}}};
        if (deleteLanded) {
            appliedBy.insert(appliedBy.begin(), {SyncOntoEngineId.toStdString(), {reused}});
        }
        const SaveLoopResult saved = testing::saveChanges(
            {owned(testing::syncOntoEngine(stick)), std::make_shared<CancellingChange>(stopId),
             std::make_shared<testing::FailingChange>(failId), record(stick, next, appliedBy, {reused})},
            stick.pioneerPath(), stick.enginePath());
        assert(saved.cancelled && saved.failedId.isEmpty());
        const auto recorded = testing::readBaseline(stick);
        assert(recorded && recorded->pdbSequence == testing::FixtureSequence);
        if (const auto *nine = recorded->findPlaylist(9)) {
            std::cerr << "FAIL: the record holds playlist 9 as \"" << nine->path << "\" with " << nine->members.size()
                      << " member(s)\n";
        }
        assert(!recorded->findPlaylist(9) && "the create did not land and the old playlist is another item");
        for (const auto &[key, state] : recorded->declined) {
            assert(domain::parseItemKey(domain::leftOpenItem(key).value_or(key)));
        }
    }
    std::cout << "case 5 (#99: a stopped save never records the old playlist under a reused id) OK\n";

    // 6. #126: the record says playlist 2 is "Old" holding k1; rekordbox
    //    gave id 2 to "New", holding k2, a path Engine already had, so
    //    there is no create: the page put k2 into Engine's "New" (lands)
    //    and staged "Old"'s delete with the late deletes (the save never
    //    reaches it). The record keeps "Old" whole under 2, k1 alone, so
    //    the next analysis finds the reuse again and offers the delete;
    //    k2's add, which landed, cannot be recorded under 2 while it holds
    //    "Old".
    {
        const auto stick = testing::makeEngineChangeStick(fixture, "record_reused_late_delete");
        testing::levelImportCounter(stick);
        const auto tracks = testing::rekordboxTracks(stick, 2);
        const std::string k1 = testing::keyOf(stick, tracks[0]);
        const std::string k2 = testing::keyOf(stick, tracks[1]);
        domain::RekordboxBaseline previous;
        previous.pdbSequence = 100;
        previous.tracks = {testing::baselineRow(stick, tracks[0], 1, ValueOrigin::Rekordbox, 4000.0),
                           testing::baselineRow(stick, tracks[1], 1, ValueOrigin::Rekordbox, 4000.0)};
        previous.playlists = {domain::BaselinePlaylist{2, 0, false, "Old", {k1}}};
        testing::plantBaseline(stick, previous);

        domain::RekordboxBaseline next = previous;
        next.playlists = {domain::BaselinePlaylist{2, 0, false, "New", {k2}}};
        const std::string reused = domain::reusedPlaylistItemKey(2, "Old");
        const QString failId = QStringLiteral("rekordbox-export-sync:fail");
        const QString stopId = QStringLiteral("rekordbox-export-sync:stop");
        const RecordRekordboxBaselineChange::AppliedBy appliedBy = {
            {SyncOntoEngineId.toStdString(), {"member:2:" + k2}}, {failId.toStdString(), {reused}}};
        const SaveLoopResult saved = testing::saveChanges(
            {owned(testing::syncOntoEngine(stick)), std::make_shared<CancellingChange>(stopId),
             std::make_shared<testing::FailingChange>(failId), record(stick, next, appliedBy, {reused})},
            stick.pioneerPath(), stick.enginePath());
        assert(saved.cancelled && saved.failedId.isEmpty());
        assert((saved.appliedIds == QStringList{SyncOntoEngineId, stopId}) && "partial: the delete did not land");
        const auto recorded = testing::readBaseline(stick);
        assert(recorded && recorded->pdbSequence == testing::FixtureSequence);
        const auto *two = recorded->findPlaylist(2);
        if (two) {
            std::cout << "  #126 stopped: the record holds 2 as \"" << two->path << "\" with " << two->members.size()
                      << " member(s)\n";
        }
        assert(two && two->path == "Old");
        assert((two->members == std::vector<std::string>{k1}) && "the old playlist whole, nothing of New's");
        for (const auto &[key, state] : recorded->declined) {
            // Or a note of who made an item (#579).
            assert(domain::isItemOriginKey(key) || domain::parseItemKey(domain::leftOpenItem(key).value_or(key)));
        }
        std::cout << "case 6 (#126: a stopped save before a late reused delete keeps the old playlist whole) OK\n";
    }

    // 7. #155: a wrapped sync onto a rekordbox track whose file OneLibrary
    //    also lists under a row with analysis files of its own is left
    //    alone (Sync cannot tell where the cues belong). It did not land:
    //    the record keeps the track's previous cues, so the next Sync after
    //    Export offers the restore again.
    {
        const auto stick = testing::makeEngineChangeStick(fixture, "record_left_alone");
        testing::levelImportCounter(stick);
        std::optional<domain::Track> track;
        for (const auto &candidate : testing::rekordboxTracks(stick, 40)) {
            if (testing::giveOneLibraryItsOwnAnalysis(testing::stickRootOf(stick), candidate.sourceId, true)) {
                track = candidate;
                break;
            }
        }
        assert(track && "a rekordbox track whose OneLibrary row names its analysis file");
        const std::string k1 = testing::keyOf(stick, *track);
        domain::RekordboxBaseline previous;
        previous.pdbSequence = 100;
        previous.tracks = {testing::baselineRow(stick, *track, 1, ValueOrigin::Rekordbox, 4000.0)};
        testing::plantBaseline(stick, previous);
        domain::RekordboxBaseline next;
        next.tracks = {testing::baselineRow(stick, *track, 1, ValueOrigin::Rekordbox, 9000.0)};
        const auto sync = owned(testing::syncOntoRekordbox(stick, *track, {CuePoint{CuePoint::Kind::Hot, 1, 1234.0, "", "synced"}}));
        const SaveLoopResult saved = testing::saveChanges(
            {sync, record(stick, next, {{sync->id().toStdString(), {"cue:hot:2:" + k1}}})}, stick.pioneerPath(),
            stick.enginePath());
        reportError(saved, "save");
        assert(saved.error.isEmpty() && saved.warning.isEmpty());
        assert(saved.skippedIds.contains(sync->id()) && saved.leftAloneIds.contains(sync->id())
               && "the sync is left alone as still to do");
        const auto recorded = testing::readBaseline(stick);
        assert(recorded);
        const auto &row = *recorded->findTrack(k1);
        if (row.cues.size() != 1 || row.cues[0].cue.positionMs != 4000.0) {
            std::cerr << "case 7: the record moved on to a restore that did not happen: "
                      << (row.cues.empty() ? -1.0 : row.cues[0].cue.positionMs) << "\n";
        }
        assert(row.cues.size() == 1 && row.cues[0].cue.positionMs == 4000.0
               && row.cues[0].origin == ValueOrigin::Rekordbox && "not landed: the previous cue, so it is offered again");
        std::cout << "case 7 (#155: a sync left alone is not recorded as landed) OK\n";
    }

    // 8. A sync onto Engine track 6 whose quickCues blob is damaged: the
    //    writer refuses the row, the save skips the change, and the change
    //    staged with it as one unit (here one that would fail the save if
    //    it ran) is skipped too. Neither landed: each track keeps the
    //    record it had, its rating and its cue, so the next Sync after
    //    Export offers the update again.
    {
        const auto stick = testing::makeEngineChangeStick(fixture, "record_damaged_row");
        testing::levelImportCounter(stick);
        // Cut short, the stream no longer ends: damaged, as the save loop's
        // DamagedEngineRowError means it (engine_damaged_blob_save_test).
        assert(testing::sqlScalar(stick.db, "SELECT length(quickCues) FROM PerformanceData WHERE trackId = "
                                                 + std::to_string(testing::EngineTrackId) + ";")
               > 12);
        assert(testing::sqlExec(stick.db, "UPDATE PerformanceData SET quickCues = substr(quickCues, 1, 14) "
                                          "WHERE trackId = "
                                              + std::to_string(testing::EngineTrackId) + ";"));
        const auto tracks = testing::rekordboxTracks(stick, 3);
        const std::string k1 = testing::keyOf(stick, tracks[0]);
        const std::string k2 = testing::keyOf(stick, tracks[1]);
        const std::string k3 = testing::keyOf(stick, tracks[2]);
        domain::RekordboxBaseline previous;
        previous.pdbSequence = 100;
        previous.tracks = {testing::baselineRow(stick, tracks[0], 1, ValueOrigin::Rekordbox, 4000.0),
                           testing::baselineRow(stick, tracks[1], 2, ValueOrigin::Rekordbox, 4500.0),
                           testing::baselineRow(stick, tracks[2], 1, ValueOrigin::Rekordbox, 4000.0)};
        testing::plantBaseline(stick, previous);
        domain::RekordboxBaseline next;
        next.tracks = {testing::baselineRow(stick, tracks[0], 3, ValueOrigin::Rekordbox, 9000.0),
                       testing::baselineRow(stick, tracks[1], 4, ValueOrigin::Rekordbox, 9500.0),
                       testing::baselineRow(stick, tracks[2], 5, ValueOrigin::Rekordbox, 7000.0)};
        const QStringList unit{QStringLiteral("unit:damaged")};
        const std::shared_ptr<PendingChange> sync = std::make_shared<InUnit>(testing::syncOntoEngine(stick), unit);
        const std::shared_ptr<PendingChange> mate = std::make_shared<InUnit>(
            std::make_unique<testing::FailingChange>(QStringLiteral("mate")), unit);
        const SaveLoopResult saved = testing::saveChanges(
            {sync, mate,
             record(stick, next,
                    {{sync->id().toStdString(), {"cue:hot:2:" + k1, "rating:" + k1}},
                     {mate->id().toStdString(), {"cue:hot:2:" + k2, "rating:" + k2}}})},
            stick.pioneerPath(), stick.enginePath());
        reportError(saved, "save");
        for (const QString &note : saved.notes) {
            std::cout << "  note: " << note.toStdString() << "\n";
        }
        assert(saved.error.isEmpty() && saved.warning.isEmpty());
        assert(saved.skippedIds.contains(sync->id()) && saved.skippedIds.contains(mate->id())
               && "the change that met the damaged row and the rest of its unit are skipped");
        assert(saved.leftAloneIds.contains(sync->id()) && saved.leftAloneIds.contains(mate->id())
               && "both left alone as still to do");
        assert(saved.damagedRowIds.contains(sync->id()) && saved.damagedRowIds.contains(mate->id())
               && "both left alone for the damaged row, which the summary names as the reason");
        const auto recorded = testing::readBaseline(stick);
        assert(recorded);
        bool kept = true;
        for (const auto &[key, rating, cueAt] :
             {std::tuple{k1, 1, 4000.0}, std::tuple{k2, 2, 4500.0}}) {
            const auto *row = recorded->findTrack(key);
            const bool same = row && row->rating == rating && row->ratingOrigin == ValueOrigin::Rekordbox
                && row->cues.size() == 1 && row->cues[0].cue.positionMs == cueAt
                && row->cues[0].origin == ValueOrigin::Rekordbox;
            if (!same) {
                std::cerr << "case 8: the record moved on for a change that did not land: rating "
                          << (row && row->rating ? *row->rating : -1) << ", cue at "
                          << (row && !row->cues.empty() ? row->cues[0].cue.positionMs : -1.0) << "\n";
            }
            kept = kept && same;
        }
        assert(kept && "not landed: each track keeps its previous record, so it is offered again");
        // A track no change of the save wrote takes the new record.
        const auto *landed = recorded->findTrack(k3);
        assert(landed && landed->rating == 5 && landed->cues.size() == 1 && landed->cues[0].cue.positionMs == 7000.0);
        std::cout << "case 8 (a sync that met a damaged Engine row, and its unit, are not recorded as landed) OK\n";
    }

    // 9. #474: the page has a key of its own for each of two files that
    //    share a path key. The record on the stick is under the plain keys,
    //    as every earlier Seabass wrote it: the item that did not land keeps
    //    its value from there, and the write is found under the new key.
    {
        const auto stick = testing::makeEngineChangeStick(fixture, "record_own_keys");
        testing::levelImportCounter(stick);
        const auto tracks = testing::rekordboxTracks(stick, 2);
        domain::RekordboxBaseline previous;
        previous.pdbSequence = 100;
        previous.tracks = {testing::baselineRow(stick, tracks[0], 1, ValueOrigin::Rekordbox, 4000.0),
                           testing::baselineRow(stick, tracks[1], 1, ValueOrigin::Rekordbox, 4000.0)};
        testing::plantBaseline(stick, previous);

        const auto ownKey = [](const std::string &relative) { return "own " + relative; };
        domain::RekordboxBaseline next;
        next.tracks = {testing::baselineRow(stick, tracks[0], 3, ValueOrigin::Unknown, 9000.0),
                       testing::baselineRow(stick, tracks[1], 3, ValueOrigin::Unknown, 9000.0)};
        for (auto &track : next.tracks) {
            track.pathKey = ownKey(track.stickRelativePath);
        }
        const std::string k1 = next.tracks[0].pathKey;
        const std::string k2 = next.tracks[1].pathKey;
        const QString syncId =
            QStringLiteral("rekordbox-export-sync:sync:rekordbox:") + QString::fromStdString(tracks[0].sourceId);
        const QString failId = QStringLiteral("rekordbox-export-sync:fail");
        const QString stopId = QStringLiteral("rekordbox-export-sync:stop");
        auto change = std::make_shared<RecordRekordboxBaselineChange>(
            testing::stickRootOf(stick), next,
            RecordRekordboxBaselineChange::AppliedBy{{syncId.toStdString(), {"cue:hot:1:" + k1, "cue:hot:2:" + k1}},
                                                     {failId.toStdString(), {"rating:" + k2}}});
        change->keyTracksBy(ownKey);
        const SaveLoopResult saved = testing::saveChanges(
            {owned(testing::syncOntoRekordbox(stick, tracks[0], {CuePoint{CuePoint::Kind::Hot, 1, 1234.0, "", ""}})),
             std::make_shared<CancellingChange>(stopId), std::make_shared<testing::FailingChange>(failId), change},
            stick.pioneerPath(), stick.enginePath());
        assert(saved.cancelled && saved.failedId.isEmpty());
        const auto recorded = testing::readBaseline(stick);
        assert(recorded && recorded->tracks.size() == 2);
        const auto *written = recorded->findTrack(k1);
        assert(written && written->cues.size() == 1 && written->cues[0].cue.positionMs == 1234.0
               && written->cues[0].origin == ValueOrigin::Seabass);
        const auto *kept = recorded->findTrack(k2);
        assert(kept && kept->rating == 1 && "not landed: the earlier record's value, found under its new key");
        std::cout << "case 9 (keys of the stick's own, over a record under the plain ones) OK\n";
    }

    // 10. The record's companion (#368) goes with the record: a save that
    //    writes the companion after the record leaves both bound to the new
    //    record, other kinds kept; Undo puts both back byte for byte, and
    //    the genre recorded is the one before the save again.
    {
        const auto stick = testing::makeEngineChangeStick(fixture, "record_companion_undo");
        testing::levelImportCounter(stick);
        const auto tracks = testing::rekordboxTracks(stick, 1);
        const infrastructure::local::GenreTrack k1 = genreTrackOf(stick, tracks[0]);
        const fs::path root = pathFromUtf8(testing::stickRootOf(stick));
        domain::RekordboxBaseline previous;
        previous.pdbSequence = 100;
        previous.tracks = {testing::baselineRow(stick, tracks[0], 1, ValueOrigin::Rekordbox, 4000.0)};
        testing::plantBaseline(stick, previous);
        std::string error;
        assert(infrastructure::local::writeRekordboxBaselineGenres(root, {{k1, "House"}}, [](const std::string &) {},
                                                                   &error));
        assert(infrastructure::local::writeRekordboxBaselineMoreKind(
            root, infrastructure::local::DeletedKind,
            {{"d", false, "contents/gone.mp3", {"2026-12-24", "Artist", "Title", "1000"}, {}}},
            [](const std::string &) {}, &error));
        const std::string plantedRecord = testing::fileBytes(testing::baselineFileOf(stick));
        const std::string plantedCompanion = testing::fileBytes(companionFileOf(stick));
        assert(genreOn(stick, k1) == std::optional<std::string>("House"));

        domain::RekordboxBaseline next;
        next.tracks = {testing::baselineRow(stick, tracks[0], 5, ValueOrigin::Unknown, 4000.0)};
        const SaveLoopResult saved = testing::saveChanges(
            {owned(testing::syncOntoEngine(stick)), record(stick, next, {}),
             std::make_shared<GenresAfterRecord>(testing::stickRootOf(stick), std::map<infrastructure::local::GenreTrack, std::string>{{k1, "Techno"}})},
            stick.pioneerPath(), stick.enginePath());
        reportError(saved, "save");
        assert(saved.error.isEmpty() && saved.warning.isEmpty());
        assert(testing::fileBytes(testing::baselineFileOf(stick)) != plantedRecord);
        assert(genreOn(stick, k1) == std::optional<std::string>("Techno") && "bound to the record the save wrote");
        const auto after = infrastructure::local::readRekordboxBaselineMore(root);
        assert(after.countedLines(infrastructure::local::DeletedKind).size() == 1 && "the d line kept");
        assert(backedUp(saved, companionFileOf(stick)) && backedUp(saved, testing::baselineFileOf(stick)));

        const SaveLoopResult undone = testing::undoSave(saved, stick.pioneerPath(), stick.enginePath());
        reportError(undone, "undo");
        assert(undone.error.isEmpty());
        assert(testing::fileBytes(testing::baselineFileOf(stick)) == plantedRecord);
        assert(testing::fileBytes(companionFileOf(stick)) == plantedCompanion && "Undo puts the companion back too");
        assert(genreOn(stick, k1) == std::optional<std::string>("House"));
        std::cout << "case 10 (the companion written after the record; Undo puts both back) OK\n";
    }

    // 11. A companion the save was the first to write: Undo takes it away
    //     with the record.
    {
        const auto stick = testing::makeEngineChangeStick(fixture, "record_companion_first");
        testing::levelImportCounter(stick);
        const auto tracks = testing::rekordboxTracks(stick, 1);
        const infrastructure::local::GenreTrack k1 = genreTrackOf(stick, tracks[0]);
        domain::RekordboxBaseline next;
        next.tracks = {testing::baselineRow(stick, tracks[0], 2, ValueOrigin::Rekordbox, 4000.0)};
        const SaveLoopResult saved = testing::saveChanges(
            {owned(testing::syncOntoEngine(stick)), record(stick, next, {}),
             std::make_shared<GenresAfterRecord>(testing::stickRootOf(stick), std::map<infrastructure::local::GenreTrack, std::string>{{k1, ""}})},
            stick.pioneerPath(), stick.enginePath());
        reportError(saved, "save");
        assert(saved.error.isEmpty() && saved.warning.isEmpty());
        assert(genreOn(stick, k1) == std::optional<std::string>("") && "recorded: no genre");
        const SaveLoopResult undone = testing::undoSave(saved, stick.pioneerPath(), stick.enginePath());
        reportError(undone, "undo");
        assert(undone.error.isEmpty());
        assert(!fs::exists(testing::baselineFileOf(stick)) && !fs::exists(companionFileOf(stick))
               && "Undo takes away both files the save created");
        std::cout << "case 11 (a first companion: Undo takes it away with the record) OK\n";
    }

    // 12. A save that does not write the companion still backs it up with
    //     the catalogs and the record (save_loop.cpp), so Undo can never put
    //     back the record without it.
    {
        const auto stick = testing::makeEngineChangeStick(fixture, "record_companion_saved_along");
        testing::levelImportCounter(stick);
        const auto tracks = testing::rekordboxTracks(stick, 1);
        const infrastructure::local::GenreTrack k1 = genreTrackOf(stick, tracks[0]);
        domain::RekordboxBaseline previous;
        previous.pdbSequence = 100;
        previous.tracks = {testing::baselineRow(stick, tracks[0], 1, ValueOrigin::Rekordbox, 4000.0)};
        testing::plantBaseline(stick, previous);
        std::string error;
        assert(infrastructure::local::writeRekordboxBaselineGenres(pathFromUtf8(testing::stickRootOf(stick)),
                                                                   {{k1, "House"}}, [](const std::string &) {}, &error));
        const std::string companionBefore = testing::fileBytes(companionFileOf(stick));
        const SaveLoopResult saved =
            testing::saveChanges({testing::syncOntoEngine(stick)}, stick.pioneerPath(), stick.enginePath());
        reportError(saved, "save");
        assert(saved.error.isEmpty());
        assert(backedUp(saved, companionFileOf(stick)) && "the companion is in the save's backup");
        const SaveLoopResult undone = testing::undoSave(saved, stick.pioneerPath(), stick.enginePath());
        reportError(undone, "undo");
        assert(undone.error.isEmpty());
        assert(testing::fileBytes(companionFileOf(stick)) == companionBefore && genreOn(stick, k1) == std::optional<std::string>("House")
               && "Undo puts the companion back as it was before the save, with its record");
        std::cout << "case 12 (a save that leaves the companion alone backs it up all the same) OK\n";
    }

    // 13. #368 S3: a save that writes the record carries the genres that
    //     counted before it onto the new record (rewriteRecordedGenres),
    //     with no genre writer of its own, for a track the libraries do not
    //     agree on after the save (Engine's genre made another than
    //     rekordbox's none); and records "" for the others, which agree on
    //     none.
    {
        const auto stick = testing::makeEngineChangeStick(fixture, "record_carries_genres");
        testing::levelImportCounter(stick);
        const auto tracks = testing::rekordboxTracks(stick, 2);
        const infrastructure::local::GenreTrack k1 = genreTrackOf(stick, tracks[0]);
        const infrastructure::local::GenreTrack k2 = genreTrackOf(stick, tracks[1]);
        assert(tracks[0].genre.empty() && tracks[1].genre.empty());
        const bool apart = testing::sqlExec(stick.db, "UPDATE Track SET genre = 'Techno' WHERE filename = '"
                                                          + pathToUtf8(pathFromUtf8(tracks[0].filePath).filename())
                                                          + "';");
        assert(apart && testing::sqlScalar(stick.db, "SELECT count(*) FROM Track WHERE genre = 'Techno';") == 1);
        (void)apart;
        const fs::path root = pathFromUtf8(testing::stickRootOf(stick));
        domain::RekordboxBaseline previous;
        previous.pdbSequence = 100;
        previous.tracks = {testing::baselineRow(stick, tracks[0], 1, ValueOrigin::Rekordbox, 4000.0),
                           testing::baselineRow(stick, tracks[1], 1, ValueOrigin::Rekordbox, 4000.0)};
        testing::plantBaseline(stick, previous);
        std::string error;
        assert(infrastructure::local::writeRekordboxBaselineGenres(root, {{k1, "House"}, {k2, "House"}},
                                                                   [](const std::string &) {}, &error));
        const std::string plantedRecord = testing::fileBytes(testing::baselineFileOf(stick));
        domain::RekordboxBaseline next;
        next.tracks = {testing::baselineRow(stick, tracks[0], 6, ValueOrigin::Unknown, 4000.0),
                       testing::baselineRow(stick, tracks[1], 6, ValueOrigin::Unknown, 4000.0)};
        const SaveLoopResult saved = testing::saveChanges({owned(testing::syncOntoEngine(stick)), record(stick, next, {})},
                                                          stick.pioneerPath(), stick.enginePath());
        reportError(saved, "save");
        assert(saved.error.isEmpty() && saved.warning.isEmpty());
        assert(testing::fileBytes(testing::baselineFileOf(stick)) != plantedRecord && "a new record");
        assert(genreOn(stick, k1) == std::optional<std::string>("House") && "carried onto the new record");
        assert(genreOn(stick, k2) == std::optional<std::string>("") && "both libraries agree on none now");
        std::cout << "case 13 (a record write carries the genres that counted where the libraries differ) OK\n";
    }

    // 13b. The note of deleted tracks was lost (the companion's x line): a
    //      save the page staged settles it with the tracks left out, once
    //      all of it landed; one that stopped halfway does not, and Undo
    //      brings the line back.
    for (const bool stopped : {false, true}) {
        const auto stick = testing::makeEngineChangeStick(fixture, stopped ? "record_lost_stopped" : "record_lost");
        testing::levelImportCounter(stick);
        const auto tracks = testing::rekordboxTracks(stick, 1);
        const fs::path root = pathFromUtf8(testing::stickRootOf(stick));
        domain::RekordboxBaseline previous;
        previous.pdbSequence = 100;
        previous.tracks = {testing::baselineRow(stick, tracks[0], 1, ValueOrigin::Rekordbox, 4000.0)};
        testing::plantBaseline(stick, previous);
        std::ofstream(companionFileOf(stick), std::ios::binary) << "damaged";
        const auto lost = [&] {
            return infrastructure::local::readRekordboxBaselineMore(root)
                .countedLines(infrastructure::local::DeletionsLostKind).size();
        };
        const auto save = [&](bool settles) {
            domain::RekordboxBaseline next;
            next.tracks = {testing::baselineRow(stick, tracks[0], 3, ValueOrigin::Unknown, 4000.0)};
            const QString failId = QStringLiteral("rekordbox-export-sync:fail");
            auto own = std::make_shared<RecordRekordboxBaselineChange>(
                testing::stickRootOf(stick), next,
                RecordRekordboxBaselineChange::AppliedBy{{SyncOntoEngineId.toStdString(), {"a"}},
                                                         {failId.toStdString(), {"b"}}});
            if (!stopped || !settles) {
                own = std::make_shared<RecordRekordboxBaselineChange>(
                    testing::stickRootOf(stick), next,
                    RecordRekordboxBaselineChange::AppliedBy{{SyncOntoEngineId.toStdString(), {"a"}}});
            }
            if (settles) {
                own->settlesLostDeletions({{"", "Artist", "Left Out", 200.0, "Contents/left.mp3"}});
            }
            std::vector<std::shared_ptr<PendingChange>> changes{owned(testing::syncOntoEngine(stick))};
            if (stopped && settles) {
                changes.push_back(std::make_shared<CancellingChange>(QStringLiteral("rekordbox-export-sync:stop")));
                changes.push_back(std::make_shared<testing::FailingChange>(failId));
            }
            changes.push_back(own);
            const SaveLoopResult saved = testing::saveChanges(changes, stick.pioneerPath(), stick.enginePath());
            reportError(saved, "save");
            assert(saved.error.isEmpty() && saved.warning.isEmpty() && saved.cancelled == (stopped && settles));
            return saved;
        };
        save(false);
        assert(lost() == 1 && "a save that settles nothing replaced the damaged companion, and says so");
        const SaveLoopResult saved = save(true);
        const auto noted = infrastructure::local::deletedTracks(root);
        if (stopped) {
            assert(lost() == 1 && noted.empty() && "stopped halfway: not settled");
            assert(saved.notes.filter(QStringLiteral("lost its note")).isEmpty());
            continue;
        }
        assert(lost() == 0 && noted.size() == 1 && noted[0].date.empty() && noted[0].title == "Left Out");
        assert(saved.notes.filter(QStringLiteral("lost its note")).size() == 1
               && "it says what this cannot bring back");
        const SaveLoopResult undone = testing::undoSave(saved, stick.pioneerPath(), stick.enginePath());
        reportError(undone, "undo");
        assert(undone.error.isEmpty() && lost() == 1 && infrastructure::local::deletedTracks(root).empty());
    }
    std::cout << "case 13b (a lost note of deleted tracks is settled by a whole Sync, not by half of one; Undo) OK\n";

    // 14. What makes the record move (#368 S3 review): a Sync hands on
    //     EVERY track whose genres agree, so the agreed genres alone are
    //     not a write; a genre this save changed is.
    {
        SaveContext::AfterCommit after;
        after.genres.agreed = {{{"contents/a.mp3", "Contents/A.mp3"}, "House"}};
        assert(!rekordboxWrittenBy(after) && "agreed genres alone move nothing");
        after.genres.changed = true;
        assert(rekordboxWrittenBy(after) && "a genre this save changed moves the record");
        after.genres = {};
        after.rekordboxWrites.push_back({});
        assert(rekordboxWrittenBy(after));
        std::cout << "case 14 (agreed genres alone are not a write; a changed genre is) OK\n";
    }

    // 15. #488 round 4, S1: an answer's row is staged under the conflict's
    //     key and reports a member's key as left alone. That member keeps
    //     the previous record (not in the playlist), although the change was
    //     credited with the conflict's key only; the rest of the answer lands.
    {
        const auto stick = testing::makeEngineChangeStick(fixture, "record_member_left");
        testing::levelImportCounter(stick);
        const auto tracks = testing::rekordboxTracks(stick, 2);
        const std::string k1 = testing::keyOf(stick, tracks[0]);
        const std::string k2 = testing::keyOf(stick, tracks[1]);
        domain::RekordboxBaseline previous;
        previous.pdbSequence = 100;
        previous.tracks = {testing::baselineRow(stick, tracks[0], 1, ValueOrigin::Rekordbox, 4000.0),
                           testing::baselineRow(stick, tracks[1], 1, ValueOrigin::Rekordbox, 4000.0)};
        previous.playlists = {domain::BaselinePlaylist{7, 0, false, "Set", {k2}}};
        testing::plantBaseline(stick, previous);

        domain::RekordboxBaseline next = previous;
        next.playlists = {domain::BaselinePlaylist{7, 0, false, "Peak", {k1, k2}}};
        const SaveLoopResult saved = testing::saveChanges(
            {std::make_shared<LeavesItems>(testing::syncOntoEngine(stick),
                                           std::vector<std::string>{domain::memberItemKey(7, k1)}),
             record(stick, next, {{SyncOntoEngineId.toStdString(), {domain::playlistItemKey(7)}}})},
            stick.pioneerPath(), stick.enginePath());
        reportError(saved, "save");
        assert(saved.error.isEmpty() && saved.warning.isEmpty());
        const auto recorded = testing::readBaseline(stick);
        const domain::BaselinePlaylist *set = recorded ? recorded->findPlaylist(7) : nullptr;
        if (!set || set->path != "Peak" || set->members != std::vector<std::string>{k2}) {
            std::cerr << "FAIL: a member an answer left alone is recorded as in the playlist\n";
            return 1;
        }
        std::cout << "case 15 (a member an answer left alone keeps the previous record) OK\n";
    }

    // 16. My Tags (#369): a Sync notes that it changes them, and records what
    //     it read back with the genres. One that cannot read them back leaves
    //     the note, the tags of before and a warning. Undo puts all of it back.
    for (const bool readable : {true, false}) {
        const auto stick = testing::makeEngineChangeStick(fixture, readable ? "record_tags" : "record_tags_unread");
        testing::levelImportCounter(stick);
        const auto tracks = testing::rekordboxTracks(stick, 1);
        const fs::path root = pathFromUtf8(testing::stickRootOf(stick));
        const std::string path = genreTrackOf(stick, tracks[0]).second;
        domain::RekordboxBaseline previous;
        previous.pdbSequence = 100;
        previous.tracks = {testing::baselineRow(stick, tracks[0], 1, ValueOrigin::Rekordbox, 4000.0)};
        testing::plantBaseline(stick, previous);
        std::string error;
        const std::set<domain::MyTagName> before{{"Genre", "House"}};
        const std::set<domain::MyTagName> after{{"Genre", "House"}, {"Mood", "Peak"}};
        infrastructure::local::TagsAfterCommit planted;
        planted.agreed = {{path, before}};
        if (!infrastructure::local::rewriteRecordedGenres(root, {}, {}, [](const std::string &) {}, &error, nullptr,
                                                          &planted)) {
            std::cerr << "FAIL: planting the tags: " << error << "\n";
            return 1;
        }
        const std::string plantedCompanion = testing::fileBytes(companionFileOf(stick));

        domain::RekordboxBaseline next;
        next.tracks = {testing::baselineRow(stick, tracks[0], 5, ValueOrigin::Unknown, 4000.0)};
        const SaveLoopResult saved = testing::saveChanges(
            {owned(testing::syncOntoEngine(stick)), std::make_shared<ChangesTags>(testing::stickRootOf(stick), path, after, readable),
             record(stick, next, {})},
            stick.pioneerPath(), stick.enginePath());
        reportError(saved, "save");
        const auto recorded = infrastructure::local::recordedMyTags(root);
        const auto of = recorded.tagsOf.find(path);
        if (!saved.error.isEmpty() || saved.warning.isEmpty() != readable || recorded.interrupted == readable
            || of == recorded.tagsOf.end() || of->second != (readable ? after : before)) {
            std::cerr << "FAIL: the tags of a Sync that " << (readable ? "read them back" : "could not read them back")
                      << "\n";
            return 1;
        }
        const SaveLoopResult undone = testing::undoSave(saved, stick.pioneerPath(), stick.enginePath());
        reportError(undone, "undo");
        if (!undone.error.isEmpty() || testing::fileBytes(companionFileOf(stick)) != plantedCompanion) {
            std::cerr << "FAIL: Undo puts the recorded tags back\n";
            return 1;
        }
    }
    std::cout << "case 16 (My Tags recorded with the genres, or the note that they are not; Undo) OK\n";

    std::cout << "record_rekordbox_baseline_change_test: all passed\n";
    return 0;
}
