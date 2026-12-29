// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// OwnedChange: one page staging another page's changes.
//
// LibraryEditSession takes changes from one editor at a time. Sync after
// Rekordbox Export stages SyncPlanChange ("sync") and DeletePlaylistChange
// ("addcue") in one batch, which the session refuses unwrapped (case 1,
// the red half) and takes once both are wrapped (case 2). The wrapped
// change answers id() with the page's prefix and owner() with the page,
// and every other question with its inner change's answer (case 3). And
// the wrapped pair saves as the bare pair would, on a copy of the
// anonymized fixture: a pad onto an Engine track and an Engine playlist
// deleted, the applied ids the wrapped ones, Undo putting m.db back byte
// for byte (case 4). Each change also says which playlist it edits, which
// the session counts for the Save button's label (case 5).

#include <QCoreApplication>
#include <QSignalSpy>

#include <cassert>
#include <filesystem>
#include <iostream>
#include <memory>

#include <djinterop/djinterop.hpp>

#include "domain/sync_planning.hpp"
#include "gui/edit/changes/add_cue_change.hpp"
#include "gui/edit/changes/owned_change.hpp"
#include "gui/edit/changes/playlist_edit_changes.hpp"
#include "gui/edit/changes/sync_plan_change.hpp"
#include "gui/edit/edit_session_registry.hpp"
#include "gui/edit/library_edit_session.hpp"
#include "infrastructure/engine/engine_playlists.hpp"
#include "infrastructure/local/file_library_edit_lock_store.hpp"
#include "engine_change_fixture.hpp"
#include "nothing_else_running.hpp"

using namespace seabass;
using namespace seabass::gui;
using seabass::infrastructure::local::FileLibraryEditLockStore;
namespace fs = std::filesystem;

namespace
{

// Analysed in the fixture (isAnalyzed 1), so its sample rate is known.
constexpr std::int64_t EngineTrack = 6;

domain::SyncPlan padOntoEngine(std::int64_t engineId)
{
    domain::Track rekordbox;
    rekordbox.format = "rekordbox";
    rekordbox.sourceId = "1";
    rekordbox.title = "From rekordbox";
    domain::Track engine;
    engine.format = "engine";
    engine.sourceId = std::to_string(engineId);
    engine.title = "On Engine";
    domain::SyncPlan plan;
    plan.kind = domain::SyncPlan::Kind::AOnly;
    plan.match.trackA = rekordbox;
    plan.match.trackB = engine;
    plan.direction = domain::SyncPlan::Direction::ToB;
    plan.cuesToApply = {domain::CuePoint{domain::CuePoint::Kind::Hot, 1, 1000.0, "", "owned"}};
    return plan;
}

std::unique_ptr<PendingChange> syncChange(const testing::EngineChangeStick &stick)
{
    return std::make_unique<SyncPlanChange>(stick.pioneerPath(), stick.enginePath(), padOntoEngine(EngineTrack), 2);
}

// The other way: Engine's cues onto a rekordbox track, which is a write
// on the rekordbox side the wrapped change has to report as its own.
std::unique_ptr<PendingChange> syncOntoRekordbox(const testing::EngineChangeStick &stick)
{
    domain::SyncPlan plan = padOntoEngine(EngineTrack);
    plan.match.trackA.filePath = pathToUtf8(stick.root / "Contents" / "a.mp3");
    plan.direction = domain::SyncPlan::Direction::ToA;
    // rekordbox's cues before the write: a memory cue it keeps.
    plan.match.trackA.cues = {domain::CuePoint{domain::CuePoint::Kind::Memory, 0, 60000.0, "", ""}};
    auto change = std::make_unique<SyncPlanChange>(stick.pioneerPath(), stick.enginePath(), plan, 2);
    // As Sync and Sync after Rekordbox Export stage it: the save makes sure
    // rekordbox still has those cues.
    change->setCheckTargetAsRead(true);
    return change;
}

bool sameWrites(const std::vector<RekordboxWrite> &a, const std::vector<RekordboxWrite> &b)
{
    if (a.size() != b.size()) {
        return false;
    }
    for (size_t i = 0; i < a.size(); ++i) {
        if (a[i].filePath != b[i].filePath || a[i].rating != b[i].rating || a[i].comment != b[i].comment || a[i].cues.has_value() != b[i].cues.has_value()) {
            return false;
        }
        if (a[i].cues && (a[i].cues->size() != b[i].cues->size()
                          || !std::equal(a[i].cues->begin(), a[i].cues->end(), b[i].cues->begin(),
                                         [](const domain::CuePoint &x, const domain::CuePoint &y) {
                                             return x.kind == y.kind && x.hotCueNumber == y.hotCueNumber
                                                 && x.positionMs == y.positionMs;
                                         }))) {
            return false;
        }
    }
    return true;
}

// Counts the step before the save, which no real change but the baseline
// record takes, so the forwarding has something to show.
class BeforeSaveProbe : public PendingChange
{
public:
    explicit BeforeSaveProbe(int &calls) : m_calls(calls) {}
    QString id() const override { return QStringLiteral("probe:1"); }
    QString description() const override { return QStringLiteral("probe"); }
    QString unit() const override { return QStringLiteral("probes"); }
    QStringList formatsTouched() const override { return {}; }
    void imagesForEngineDatabase(std::map<std::string, std::uint64_t> &images) const override { images["cover"] = 7; }
    bool savesWithoutUndoCopy() const override { return true; }
    void beforeSave(SaveContext &) override { ++m_calls; }
    QString refusalBeforeSave(SaveContext &) override { return QStringLiteral("refused"); }
    SourceStick sourceStick() const override { return {QStringLiteral("/a"), QStringLiteral("id")}; }
    std::vector<NumberedRow> rowsByNumber() const override { return {{"engine", "/a", "7", "/a/x.mp3"}}; }
    ChangeOutcome apply(SaveContext &) override { return ChangeOutcome::success(); }
    std::vector<std::string> genresWritten() const override { return {"/a/Contents/x.mp3"}; }

private:
    int &m_calls;
};

std::unique_ptr<PendingChange> deleteChange(const testing::EngineChangeStick &stick)
{
    return std::make_unique<DeletePlaylistChange>(QString(), stick.enginePath(), "Playlist 001",
                                                  QStringList{QStringLiteral("engine")});
}

}  // namespace

int main(int argc, char **argv)
{
    seabass::tests::assumeNothingElseRunning();
    if (argc < 2) {
        std::cerr << "usage: owned_change_test <tests/fixtures/anonymized_library>\n";
        return 2;
    }
    qputenv("SEABASS_IGNORE_REMOVABLE_MEDIA", "1");
    const fs::path fixture = pathFromUtf8(argv[1]);
    const fs::path scratch = testing::scratchRoot() / "owned_change_test";
    fs::remove_all(scratch);
    fs::create_directories(scratch);
    testing::sandboxSeabassHome(scratch / "home");
    testing::sandboxSettings(scratch / "config");
    QCoreApplication app(argc, argv);

    const testing::EngineChangeStick stick = testing::makeEngineChangeStick(fixture, "owned_change_stick");
    EditSessionRegistry registry(std::make_unique<FileLibraryEditLockStore>(scratch / "locks"));

    // 1. Unwrapped, the second page's change is refused: the batch is the
    //    first one's.
    {
        LibraryEditSession *session = registry.openSession(QStringLiteral("lib-unwrapped"), QStringLiteral("U"));
        QSignalSpy conflict(session, &LibraryEditSession::editorConflict);
        assert(session->stage(syncChange(stick)));
        assert(session->editorOwner() == QStringLiteral("sync"));
        assert(!session->stage(deleteChange(stick)) && "another page's change is refused");
        assert(conflict.count() == 1);
        assert(conflict.at(0).at(0).toString() == QStringLiteral("sync"));
        assert(conflict.at(0).at(1).toString() == QStringLiteral("addcue"));
        assert(session->pendingCount() == 1);
        session->discard();
        registry.closeSession(QStringLiteral("lib-unwrapped"));
        std::cout << "case 1 (unwrapped, \"sync\" then \"addcue\": the second is refused) OK\n";
    }

    // 2. Wrapped, both stage into one batch owned by the page.
    {
        LibraryEditSession *session = registry.openSession(QStringLiteral("lib-wrapped"), QStringLiteral("W"));
        QSignalSpy conflict(session, &LibraryEditSession::editorConflict);
        assert(session->stage(ownedByRekordboxExportSync(syncChange(stick))));
        assert(session->stage(ownedByRekordboxExportSync(deleteChange(stick))));
        assert(conflict.count() == 0);
        assert(session->pendingCount() == 2);
        assert(session->editorOwner() == QStringLiteral("rekordbox-export-sync"));
        // And a bare change of either page is now the one refused.
        assert(!session->stage(syncChange(stick)));
        assert(conflict.count() == 1);
        session->discard();
        registry.closeSession(QStringLiteral("lib-wrapped"));
        std::cout << "case 2 (wrapped, both stage under \"rekordbox-export-sync\"; a bare one is refused) OK\n";
    }

    // 3. The id and the owner are the page's; everything else is the
    //    inner change's. Each virtual of PendingChange is asked.
    {
        application::CancellationToken token;
        SaveContext ctx(token, application::NullProgressReporter::instance(), nullptr, QString(), stick.enginePath());
        const auto make = [&](int which) {
            return which == 0 ? syncChange(stick) : which == 1 ? deleteChange(stick) : syncOntoRekordbox(stick);
        };
        for (const int which : {0, 1, 2}) {
            std::unique_ptr<PendingChange> bare = make(which);
            const OwnedChange owned(rekordboxExportSyncOwner(), make(which));
            assert(owned.id() == QStringLiteral("rekordbox-export-sync:") + bare->id());
            assert(owned.owner() == QStringLiteral("rekordbox-export-sync"));
            assert(owned.id().section(QLatin1Char(':'), 0, 0) == owned.owner() && "the id's prefix is the owner");
            assert(owned.description() == bare->description());
            assert(owned.subject() == bare->subject());
            assert(owned.unit() == bare->unit());
            assert(owned.unitsWritten() == bare->unitsWritten());
            assert(owned.unitsSkipped() == bare->unitsSkipped());
            assert(owned.verb() == bare->verb());
            assert(owned.playlistEdited() == bare->playlistEdited());
            assert(owned.formatsTouched() == bare->formatsTouched());
            assert(sameWrites(owned.rekordboxWrites(), bare->rekordboxWrites()));
            assert(owned.sharesHeldWrites() == bare->sharesHeldWrites());
            assert(owned.doneByAnEarlierOne() == bare->doneByAnEarlierOne());
            assert(owned.opensExportPdb() == bare->opensExportPdb() && bare->opensExportPdb() == (which == 2));
            const auto ownedTargets = owned.filesToBackup(ctx);
            const auto bareTargets = bare->filesToBackup(ctx);
            assert(ownedTargets.size() == bareTargets.size() && !ownedTargets.empty());
            for (size_t i = 0; i < ownedTargets.size(); ++i) {
                assert(ownedTargets[i].file == bareTargets[i].file && ownedTargets[i].label == bareTargets[i].label);
            }
        }
        // The rekordbox-side write, as the wrapped change reports it: one
        // track, its file, the plan's one pad, no rating.
        {
            const auto writes = OwnedChange(rekordboxExportSyncOwner(), syncOntoRekordbox(stick)).rekordboxWrites();
            assert(writes.size() == 1);
            assert(writes[0].filePath == pathToUtf8(stick.root / "Contents" / "a.mp3"));
            assert(writes[0].cues && writes[0].cues->size() == 1 && writes[0].cues->front().hotCueNumber == 1
                   && writes[0].cues->front().positionMs == 1000.0);
            assert(!writes[0].rating);
            // What rekordbox had just before (#560): the record keeps what
            // the write left as it was where that differs from the record.
            if (!(writes[0].cuesBefore && writes[0].cuesBefore->size() == 1
                  && writes[0].cuesBefore->front().positionMs == 60000.0)) {
                std::cerr << "FAIL: a sync onto rekordbox tells the cues rekordbox had before (#560)\n";
                std::abort();
            }
            {
                // Unchecked, the staged cues may not be rekordbox's any more.
                domain::SyncPlan plan = padOntoEngine(EngineTrack);
                plan.match.trackA.filePath = pathToUtf8(stick.root / "Contents" / "a.mp3");
                plan.direction = domain::SyncPlan::Direction::ToA;
                plan.match.trackA.cues = {domain::CuePoint{domain::CuePoint::Kind::Memory, 0, 60000.0, "", ""}};
                const auto unchecked = SyncPlanChange(stick.pioneerPath(), stick.enginePath(), plan, 2).rekordboxWrites();
                if (unchecked.size() != 1 || unchecked[0].cuesBefore) {
                    std::cerr << "FAIL: an unchecked sync onto rekordbox claims to know its cues before (#560)\n";
                    std::abort();
                }
            }
            assert(OwnedChange(rekordboxExportSyncOwner(), syncChange(stick)).rekordboxWrites().empty()
                   && "a sync onto Engine wrote nothing on the rekordbox side");
        }
        {
            int calls = 0;
            OwnedChange probe(rekordboxExportSyncOwner(), std::make_unique<BeforeSaveProbe>(calls));
            probe.beforeSave(ctx);
            std::map<std::string, std::uint64_t> images;
            probe.imagesForEngineDatabase(images);
            assert(images.size() == 1 && images["cover"] == 7 && probe.savesWithoutUndoCopy());
            assert(calls == 1 && "the step before the save reaches the wrapped change");
            assert(probe.refusalBeforeSave(ctx) == QStringLiteral("refused") && probe.sourceStick().strongId == QStringLiteral("id")
                   && "its refusal and the stick it copies from are the wrapped change's");
            assert(probe.rowsByNumber().size() == 1 && probe.rowsByNumber().front().sourceId == "7"
                   && "the rows it finds by number are the wrapped change's (#626)");
            assert(probe.genresWritten() == std::vector<std::string>{"/a/Contents/x.mp3"}
                   && "the genres it wrote are the wrapped change's (#368)");
        }
        assert(OwnedChange(rekordboxExportSyncOwner(), syncChange(stick)).id()
               == QStringLiteral("rekordbox-export-sync:sync:engine:6"));
        assert(OwnedChange(rekordboxExportSyncOwner(), deleteChange(stick)).verb() == QStringLiteral("deleted"));
        assert(OwnedChange(rekordboxExportSyncOwner(), deleteChange(stick)).sharesHeldWrites()
               && !OwnedChange(rekordboxExportSyncOwner(), syncChange(stick)).sharesHeldWrites()
               && "whether a change shares the save's export.pdb rows is the wrapped change's");
        assert(OwnedChange(rekordboxExportSyncOwner(), syncChange(stick)).verb() == QStringLiteral("synchronised"));
        assert(OwnedChange(rekordboxExportSyncOwner(), deleteChange(stick)).playlistEdited() == QStringLiteral("Playlist 001"));
        assert(OwnedChange(rekordboxExportSyncOwner(), syncChange(stick)).playlistEdited().isEmpty());
        bool refused = false;
        try {
            OwnedChange none(rekordboxExportSyncOwner(), nullptr);
        } catch (const std::invalid_argument &) {
            refused = true;
        }
        assert(refused && "no change to wrap is refused");
        refused = false;
        try {
            OwnedChange nobody(QString(), syncChange(stick));
        } catch (const std::invalid_argument &) {
            refused = true;
        }
        assert(refused && "no owner is refused");
        refused = false;
        try {
            OwnedChange colon(QStringLiteral("a:b"), syncChange(stick));
        } catch (const std::invalid_argument &) {
            refused = true;
        }
        assert(refused && "an owner with a ':' is refused");
        std::cout << "case 3 (id and owner the page's, every other answer the inner change's) OK\n";
    }

    // 4. The wrapped pair saves: Engine only, so the save leaves the
    //    import counter alone and Undo is byte for byte.
    {
        const std::string before = testing::fileBytes(pathFromUtf8(stick.db));
        assert(infrastructure::engine::enginePlaylistCountAtPath(stick.engineUtf8(), "Playlist 001") == 1);
        const std::vector<std::shared_ptr<PendingChange>> changes{
            std::shared_ptr<PendingChange>(ownedByRekordboxExportSync(syncChange(stick))),
            std::shared_ptr<PendingChange>(ownedByRekordboxExportSync(deleteChange(stick)))};
        const SaveLoopResult saved = testing::saveChanges(changes, QString(), stick.enginePath());
        if (!saved.error.isEmpty()) {
            std::cerr << "save: " << saved.error.toStdString() << "\n";
        }
        assert(saved.error.isEmpty() && saved.skippedIds.isEmpty());
        assert((saved.appliedIds
                == QStringList{QStringLiteral("rekordbox-export-sync:sync:engine:6"),
                               QStringLiteral("rekordbox-export-sync:addcue:delete-playlist:Playlist 001")}));
        assert(infrastructure::engine::enginePlaylistCountAtPath(stick.engineUtf8(), "Playlist 001") == 0);
        {
            auto db = djinterop::engine::load_database(stick.engineUtf8());
            const auto track = db.track_by_id(EngineTrack);
            assert(track);
            const auto hot = track->hot_cues();
            assert(hot[0] && hot[0]->label == "owned");
        }
        assert(testing::fileBytes(pathFromUtf8(stick.db)) != before);

        const SaveLoopResult undone = testing::undoSave(saved, QString(), stick.enginePath());
        assert(undone.error.isEmpty() && undone.appliedIds.size() == 1);
        assert(testing::fileBytes(pathFromUtf8(stick.db)) == before && "Undo puts m.db back byte for byte");
        std::cout << "case 4 (the wrapped pair saves under the wrapped ids; Undo restores m.db byte for byte) OK\n";
    }

    // 5. What the Save button reads: how many playlists the staged changes
    //    edit while every one is a playlist edit, and 0 once one is not.
    {
        LibraryEditSession *session = registry.openSession(QStringLiteral("lib-playlists"), QStringLiteral("P"));
        const QString engine = stick.enginePath();
        const QStringList libraries{QStringLiteral("engine")};
        const std::string file = pathToUtf8(stick.root / "Contents" / "a.mp3");
        assert(session->playlistsEdited() == 0 && "nothing staged");
        assert(session->stage(std::make_unique<CreatePlaylistChange>(QString(), engine, "Fresh", libraries)));
        assert(session->playlistsEdited() == 1);
        assert(session->stage(std::make_unique<AddToPlaylistChange>(QString(), engine, "Fresh", file,
                                                                    QStringLiteral("A"), libraries)));
        assert(session->playlistsEdited() == 1 && "the same playlist twice is one");
        assert(session->stage(std::make_unique<RemoveFromPlaylistChange>(QString(), engine, "Playlist 001", file,
                                                                         QStringLiteral("A"), libraries)));
        assert(session->stage(std::make_unique<DeletePlaylistChange>(QString(), engine, "Playlist 002", libraries)));
        assert(session->playlistsEdited() == 3);
        assert(session->stage(std::make_unique<MoveInPlaylistChange>(QString(), engine, "Playlist 003", file,
                                                                     QStringLiteral("A"), 0, libraries)));
        assert(session->playlistsEdited() == 4 && "a move is a playlist edit too");
        assert(session->stage(std::make_unique<RenamePlaylistChange>(QString(), engine, "Playlist 004", "Renamed", libraries)));
        assert(session->playlistsEdited() == 5 && "a rename is a playlist edit too");
        // A cue from Browse: the same page, not a playlist edit.
        assert(session->stage(std::make_unique<AddCueChange>(QStringLiteral("engine"), engine, QStringLiteral("6"), 1000.0,
                                                             QStringLiteral("hot"), 1, QString(), QString(), false, 0.0,
                                                             QStringLiteral("A"))));
        assert(session->pendingCount() == 7);
        assert(session->playlistsEdited() == 0 && "a cue staged too");
        session->discard();
        registry.closeSession(QStringLiteral("lib-playlists"));
        std::cout << "case 5 (playlistsEdited counts the playlists while only playlist edits are staged) OK\n";
    }

    std::cout << "owned_change_test: all cases passed\n";
    return 0;
}
