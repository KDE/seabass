// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// TrackEditController (#105) with the real edit session, on a copy of the
// fixture:
//
//   track_edit_controller_test <tests/fixtures/one_stick_two_catalogs>
//
// 1. Nothing is staged before the track's lookup has answered: no read of
//    the stick on the GUI thread stands in for it.
// 2. A save tells the page first (saveStarting), so an edit still open in
//    a field can be staged before anything is written.
// 3. A change the save reached and skipped is taken off the list but not
//    reported as saved: the pane must not show a value never written.
// 8. The comment shown, taken again, stages nothing while the catalogs
//    agree on it, and stages it while they do not (#108).
// 8b. A genre (#370) staged, staged again, refused when too long, taken
//    back by the genre shown, another case an edit, one unit with the
//    rating, saved everywhere.
// 10 to 22 (#425). An edit a save left alone because the stick changed is
//    staged again from a fresh read, once, and the message says the stick's
//    value and the user's; Undo Last Save works right after; not when
//    leaving or quitting, nor when the edit is discarded or the save undone
//    before the read, the stick holds the user's value by then, the track
//    is gone, the stick cannot be read, a comment no longer fits, or
//    OneLibrary's rating cannot be read. Libraries that disagree are each
//    named with their value; Save All stages nothing again.

#include <QCoreApplication>
#include <QSignalSpy>
#include <QThreadPool>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <future>

#include <cassert>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>

#include "application/ports/cancellation_token.hpp"
#include "application/ports/progress_reporter.hpp"
#include "application/use_cases/scan_library.hpp"
#include "gui/edit/edit_session_registry.hpp"
#include "gui/edit/library_edit_session.hpp"
#include "gui/edit/changes/track_field_edit_change.hpp"
#include "gui/edit/pending_change.hpp"
#include "gui/edit/save_context.hpp"
#include "gui/edit/save_loop.hpp"
#include "gui/qt_path.hpp"
#include "gui/track_edit_controller.hpp"
#include "infrastructure/backup/stick_locks.hpp"
#include "infrastructure/database_read_copy.hpp"
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"
#include "infrastructure/rekordbox/pdb_row_writer.hpp"

#include "fixture_copy.hpp"
#include "nothing_else_running.hpp"
#include "pdb_room.hpp"
#include "progress_wait.hpp"
#include "scratch_path.hpp"

using namespace seabass;
using namespace seabass::gui;
namespace fs = std::filesystem;

namespace
{

class SkippingChange : public PendingChange
{
public:
    explicit SkippingChange(QString id) : m_id(std::move(id)) {}
    QString id() const override { return m_id; }
    QString description() const override { return QStringLiteral("skips"); }
    QString unit() const override { return QStringLiteral("tracks"); }
    QStringList formatsTouched() const override { return {}; }
    ChangeOutcome apply(SaveContext &) override { return ChangeOutcome::skip(); }

private:
    QString m_id;
};

using seabass::tests::waitFor;

// This process's read copies (#110) in the temporary folder, by name.
std::set<std::string> ownReadCopies()
{
    const std::string own = std::string(infrastructure::ReadCopyPrefix) + infrastructure::readCopyOwnerTag();
    std::set<std::string> names;
    std::error_code ec;
    for (const auto &entry : fs::directory_iterator(fs::temp_directory_path(), ec)) {
        const std::string name = pathToUtf8(entry.path().filename());
        if (name.rfind(own, 0) == 0) {
            names.insert(name);
        }
    }
    return names;
}

}  // namespace

int main(int argc, char **argv)
{
    seabass::tests::assumeNothingElseRunning();
    if (argc < 2) {
        std::cerr << "usage: track_edit_controller_test <tests/fixtures/one_stick_two_catalogs>\n";
        return 2;
    }
    qputenv("SEABASS_IGNORE_REMOVABLE_MEDIA", "1");
    const fs::path fixture = pathFromUtf8(argv[1]);
    const fs::path scratch = testing::scratchRoot() / "track_edit_controller_test";
    fs::remove_all(scratch);
    fs::create_directories(scratch);
    testing::sandboxSeabassHome(scratch / "home");
    testing::sandboxSettings(scratch / "config");
    QCoreApplication app(argc, argv);

    const fs::path stick = scratch / "stick";
    std::error_code ec;
    testing::copyPioneerFixture(fixture / "rekordbox", stick / "PIONEER", ec);
    assert(!ec);
    fs::copy(fixture / "engine", stick / "Engine Library", fs::copy_options::recursive, ec);
    assert(!ec);
    const QString pioneer = pathToQString(stick / "PIONEER");
    const QString engine = pathToQString(stick / "Engine Library");
    infrastructure::rekordbox::KaitaiRekordboxReader reader(pathToUtf8(stick / "PIONEER"));
    const auto tracks = application::ScanLibrary(reader).execute();
    assert(!tracks.empty());
    const auto &track = tracks.front();
    const QString file = QString::fromStdString(track.filePath);
    const int original = track.rating.value_or(-1);
    const int stars = original == 4 ? 2 : 4;

    TrackEditController controller;
    auto *registry = EditSessionRegistry::instance();
    LibraryEditSession *session = registry->sessionFor(registry->libraryIdForPath(pioneer));
    assert(session);

    // 1.
    assert(!controller.setRating(pioneer, engine, file, QStringLiteral("T"), original, stars));
    assert(controller.errorMessage().contains(QStringLiteral("still reading")));
    assert(!controller.setComment(pioneer, engine, file, QStringLiteral("T"), QString(), QStringLiteral("x")));
    assert(session->pendingCount() == 0);
    controller.lookUpTrack(pioneer, engine, file);
    assert(waitFor(&controller, &TrackEditController::commentLimitChanged,
                   [&] { return controller.commentLimit().value(QStringLiteral("known")).toBool(); }));
    assert(controller.commentLimit().value(QStringLiteral("editable")).toBool());
    assert(controller.setRating(pioneer, engine, file, QStringLiteral("T"), original, stars));
    assert(session->pendingCount() == 1 && controller.hasStagedRating(file));
    std::cout << "case 1 (nothing staged before the lookup answers) OK\n";

    // 2 and 3. The staged rating's id taken over by a change that skips.
    const QString id = trackFieldChangeId(TrackField::Rating, file.toStdString());
    assert(session->stage(std::make_unique<SkippingChange>(id)));
    QSignalSpy starting(&controller, &TrackEditController::saveStarting);
    QSignalSpy saved(&controller, &TrackEditController::fieldSaved);
    QSignalSpy tracksSaved(&controller, &TrackEditController::tracksSaved);
    QSignalSpy finished(session, &LibraryEditSession::saveFinished);
    session->save();
    assert(starting.count() == 1 && "the page hears of the save before it starts");
    assert(waitFor(session, &LibraryEditSession::saveFinished, [&] { return !finished.isEmpty(); }));
    assert(session->lastSkippedIds().contains(id));
    assert(saved.isEmpty() && "a skipped change is not reported as saved");
    assert(tracksSaved.isEmpty());
    assert(!controller.hasStagedRating(file) && "and it is off the list");
    std::cout << "case 2 (a save tells the page first) OK\n";
    std::cout << "case 3 (a skipped change is not shown as saved) OK\n";

    // 4. After a save the track still shown can be edited again: the
    //    index is read again (known goes false, then true) and the next
    //    star stages, without the track being shown again.
    assert(waitFor(&controller, &TrackEditController::commentLimitChanged,
                   [&] { return controller.commentLimit().value(QStringLiteral("known")).toBool(); }));
    assert(controller.setRating(pioneer, engine, file, QStringLiteral("T"), original, 3 == original ? 2 : 3));
    // The reads so far share one copy of each database that needs one
    // (#110): OneLibrary's is always copied.
    QThreadPool::globalInstance()->waitForDone();
    const std::set<std::string> copiesBeforeWrite = ownReadCopies();
    assert(!copiesBeforeWrite.empty() && copiesBeforeWrite.size() <= 2
           && "the reads share a read copy per database");
    QSignalSpy finishedAgain(session, &LibraryEditSession::saveFinished);
    session->save();
    assert(waitFor(session, &LibraryEditSession::saveFinished, [&] { return !finishedAgain.isEmpty(); }));
    assert(finishedAgain.takeFirst().at(0).toMap().value(QStringLiteral("error")).toString().isEmpty());
    assert(!controller.commentLimit().value(QStringLiteral("known")).toBool()
           && "the index is read again after the save");
    assert(waitFor(&controller, &TrackEditController::commentLimitChanged,
                   [&] { return controller.commentLimit().value(QStringLiteral("known")).toBool(); }));
    assert(controller.setRating(pioneer, engine, file, QStringLiteral("T"), 3 == original ? 2 : 3, 4)
           && "a second edit of the same track stages");
    assert(controller.hasStagedRating(file));
    // The write dropped the copies the reads before it shared: the read
    // after it took its own, of what the write left.
    QThreadPool::globalInstance()->waitForDone();
    for (const std::string &name : ownReadCopies()) {
        assert(!copiesBeforeWrite.contains(name) && "a write drops the read copies taken before it");
    }
    std::cout << "case 4 (after a save the track shown can be edited again) OK\n";

    // 5. Leaving Browse does not wait for a read of the stick: a
    //    controller destroyed while its read is held up in the worker
    //    returns at once, and the read, let go, ends on its own. It
    //    reuses the copy the reads share (#110), takes no other, and that
    //    one goes when the copies are dropped (a write ends, the sticks
    //    change: StickReadSnapshots::forget()).
    {
        const std::set<std::string> copiesBefore = ownReadCopies();
        std::promise<void> entered;
        std::promise<void> release;
        std::shared_future<void> released = release.get_future().share();
        std::atomic<bool> enteredOnce{false};
        TrackEditController::setIndexBuildGateForTesting([&entered, &enteredOnce, released]() {
            if (!enteredOnce.exchange(true)) {
                entered.set_value();
            }
            released.wait();
        });
        auto *held = new TrackEditController;
        held->lookUpTrack(pioneer, engine, file);
        assert(entered.get_future().wait_for(seabass::tests::HangLimit) == std::future_status::ready);
        const auto start = std::chrono::steady_clock::now();
        delete held;
        const auto took = std::chrono::steady_clock::now() - start;
        assert(took < std::chrono::milliseconds(500) && "the destructor does not wait for the read");
        TrackEditController::setIndexBuildGateForTesting({});
        release.set_value();
        QThreadPool::globalInstance()->waitForDone();
        for (const std::string &name : ownReadCopies()) {
            assert(copiesBefore.contains(name) && "the read reused the shared copy and took no other");
        }
        infrastructure::StickReadSnapshots::instance().forget();
        assert(ownReadCopies().empty() && "dropped, the copies leave nothing behind");
        std::cout << "case 5 (a controller destroyed mid-read returns at once and leaks no copy) OK\n";
    }
    registry->discardAll();
    // 6. A library with neither catalog's path (nothing on a stick to
    // read) answers at once that nothing can be changed, rather than
    // saying "reading the stick" for ever.
    {
        TrackEditController bare;
        bare.lookUpTrack(QString(), QString(), file);
        const QVariantMap info = bare.commentLimit();
        assert(!info.value(QStringLiteral("reading")).toBool() && "not reading for ever");
        assert(info.value(QStringLiteral("failed")).toBool());
        assert(!info.value(QStringLiteral("editable")).toBool());
        assert(info.value(QStringLiteral("refusal")).toString().contains(QStringLiteral("no rekordbox or Engine")));
        assert(info.value(QStringLiteral("why")).toString() == QStringLiteral("This library has no rekordbox or Engine catalog on a stick."));
        assert(!info.value(QStringLiteral("why")).toString().contains(QStringLiteral("so nothing can be changed")) && "why is the reason alone");
        assert(info.value(QStringLiteral("refusal")).toString()
               == QStringLiteral("This library has no rekordbox or Engine catalog on a stick, so nothing can be changed here."));
        assert(!bare.setRating(QString(), QString(), file, QStringLiteral("T"), original, stars));
        assert(bare.errorMessage().contains(QStringLiteral("no rekordbox or Engine")));
        std::cout << "case 6 (a library with no catalog path is answered, not read for ever) OK\n";
    }

    // 6b. A catalog that cannot be read: the reason alone as "why", the
    // pane's text with what follows from it.
    {
        TrackEditController broken;
        const fs::path brokenEngine = scratch / "broken_engine";
        std::error_code copyError;
        fs::copy(fixture / "engine", brokenEngine, fs::copy_options::recursive, copyError);
        assert(!copyError);
        {
            std::ofstream garbage(brokenEngine / "Database2" / "m.db", std::ios::binary | std::ios::trunc);
            garbage << "not a database";
            assert(garbage.good());
        }
        broken.lookUpTrack(QString(), pathToQString(brokenEngine), file);
        assert(waitFor(&broken, &TrackEditController::commentLimitChanged, [&] {
            return broken.commentLimit().value(QStringLiteral("failed")).toBool();
        }) && "the unreadable catalog is answered");
        const QVariantMap info = broken.commentLimit();
        const QString why = info.value(QStringLiteral("why")).toString();
        assert(why == QStringLiteral("Seabass could not read the Engine library on this stick."));
        assert(!why.contains(QStringLiteral("so nothing can be changed")) && "why is the reason alone");
        assert(info.value(QStringLiteral("refusal")).toString() == why.chopped(1) + QStringLiteral(", so nothing can be changed here."));
        QThreadPool::globalInstance()->waitForDone();
        std::cout << "case 6b (a failed read keeps its reason apart from what follows) OK\n";
    }

    // 7. The same, reached while a read of a stick library is still
    //    running: the read lands for the old paths, is dropped, and the
    //    pathless answer it settles on reaches the pane (published), not
    //    the "reading" the switch published.
    {
        std::promise<void> entered;
        std::promise<void> release;
        std::shared_future<void> released = release.get_future().share();
        std::atomic<bool> enteredOnce{false};
        TrackEditController::setIndexBuildGateForTesting([&entered, &enteredOnce, released]() {
            if (!enteredOnce.exchange(true)) {
                entered.set_value();
            }
            released.wait();
        });
        TrackEditController switching;
        switching.lookUpTrack(pioneer, engine, file);
        assert(entered.get_future().wait_for(seabass::tests::HangLimit) == std::future_status::ready);
        switching.lookUpTrack(QString(), QString(), file);
        assert(switching.commentLimit().value(QStringLiteral("reading")).toBool() && "while the old read runs");
        TrackEditController::setIndexBuildGateForTesting({});
        release.set_value();
        assert(waitFor(&switching, &TrackEditController::commentLimitChanged, [&] {
            return switching.commentLimit().value(QStringLiteral("failed")).toBool();
        }) && "the pathless answer is published once the old read lands");
        assert(!switching.commentLimit().value(QStringLiteral("reading")).toBool());
        QThreadPool::globalInstance()->waitForDone();
        std::cout << "case 7 (a switch to no paths mid-read is answered once the read lands) OK\n";
    }

    // 8.
    {
        registry->discardAll();
        TrackEditController agreeing;
        const auto ready = [&] {
            agreeing.lookUpTrack(pioneer, engine, file);
            assert(waitFor(&agreeing, &TrackEditController::commentLimitChanged,
                           [&] { return agreeing.commentLimit().value(QStringLiteral("known")).toBool(); }));
        };
        ready();
        const QString shown = QString::fromStdString(track.comment);
        // As the fixture came: export.pdb has no comment for the track (the
        // anonymizer could not fit its placeholder), OneLibrary and Engine
        // have one.
        assert(buildStickPathIndex(pioneer, engine).rowsFor(file.toStdString()).commentsDisagree());
        assert(agreeing.commentLimit().value(QStringLiteral("commentsDiffer")).toBool());
        assert(agreeing.setComment(pioneer, engine, file, QStringLiteral("T"), shown, shown));
        assert(agreeing.hasStagedComment(file) && "disagreeing: the comment shown is staged for all of them");
        QSignalSpy wrote(session, &LibraryEditSession::saveFinished);
        session->save();
        assert(waitFor(session, &LibraryEditSession::saveFinished, [&] { return !wrote.isEmpty(); }));
        assert(wrote.takeFirst().at(0).toMap().value(QStringLiteral("error")).toString().isEmpty());
        assert(!buildStickPathIndex(pioneer, engine).rowsFor(file.toStdString()).commentsDisagree()
               && "the save made them agree");
        ready();
        assert(!agreeing.commentLimit().value(QStringLiteral("commentsDiffer")).toBool());
        assert(agreeing.setComment(pioneer, engine, file, QStringLiteral("T"), shown, shown));
        assert(!agreeing.hasStagedComment(file) && session->pendingCount() == 0 && "agreeing: no edit");
        registry->discardAll();
        QThreadPool::globalInstance()->waitForDone();
        std::cout << "case 8 (the comment shown stages only where the catalogs disagree) OK\n";
    }

    // 8b. The genre (#370): staged, staged again (one change, the latest
    //     value), back to the genre shown (taken back), another case (an
    //     edit), cleaned as a comment is; one unit with the track's rating;
    //     saved into every library and reported as "genre".
    {
        registry->discardAll();
        TrackEditController genres;
        genres.lookUpTrack(pioneer, engine, file);
        assert(waitFor(&genres, &TrackEditController::commentLimitChanged,
                       [&] { return genres.commentLimit().value(QStringLiteral("known")).toBool(); }));
        const TrackRows rows = buildStickPathIndex(pioneer, engine).rowsFor(file.toStdString());
        assert(!rows.genresDisagree() && "the fixture's track has no genre anywhere");
        const QString shown = QString::fromStdString(track.genre);
        assert(genres.setGenre(pioneer, engine, file, QStringLiteral("T"), shown, QStringLiteral("House")));
        assert(genres.hasStagedGenre(file) && genres.stagedGenre(file) == QStringLiteral("House"));
        assert(genres.setGenre(pioneer, engine, file, QStringLiteral("T"), shown, QStringLiteral("  Deep\nHouse ")));
        assert(session->pendingCount() == 1 && genres.stagedGenre(file) == QStringLiteral("Deep House")
               && "staged again: one change, the latest genre, cleaned");
        // Longer than Seabass writes (#370 S1), here more than an export.pdb
        // page holds: refused, and the genre staged stays as it was.
        {
            const QString tooLong(MaxGenreLength + 1, QChar(0xe9));
            assert(!genres.setGenre(pioneer, engine, file, QStringLiteral("T"), shown, tooLong));
            assert(!genres.setGenre(pioneer, engine, file, QStringLiteral("T"), shown, QString(2100, QChar(0xe9))));
            assert(genres.errorMessage().contains(QStringLiteral("at most 255 characters")));
            assert(session->pendingCount() == 1 && genres.stagedGenre(file) == QStringLiteral("Deep House")
                   && "a genre too long is not staged");
            assert(genres.setGenre(pioneer, engine, file, QStringLiteral("T"), shown,
                                   QString(MaxGenreLength, QChar(0xe9)))
                   && "one at the cap is");
        }
        assert(genres.setGenre(pioneer, engine, file, QStringLiteral("T"), shown, shown));
        assert(!genres.hasStagedGenre(file) && session->pendingCount() == 0 && "the genre shown takes it back");
        assert(genres.setGenre(pioneer, engine, file, QStringLiteral("T"), QStringLiteral("house"), QStringLiteral("House"))
               && genres.hasStagedGenre(file) && "another case is an edit");
        assert(genres.setRating(pioneer, engine, file, QStringLiteral("T"), original, stars));
        assert(session->pendingCount() == 2);
        const QString genreId = trackFieldChangeId(TrackField::Genre, file.toStdString());
        const QString ratingId = trackFieldChangeId(TrackField::Rating, file.toStdString());
        const auto changeOf = [&](const QString &changeId) -> const TrackFieldEditChange * {
            for (const auto &change : session->pendingChanges()) {
                if (change->id() == changeId) {
                    return dynamic_cast<const TrackFieldEditChange *>(change.get());
                }
            }
            return nullptr;
        };
        const auto *genreChange = changeOf(genreId);
        const auto *ratingChange = changeOf(ratingId);
        assert(genreChange && ratingChange && genreChange->unitKeys() == ratingChange->unitKeys()
               && "a track's genre and rating are one edit of it");
        assert(genres.setGenre(pioneer, engine, file, QStringLiteral("T"), shown, QStringLiteral("Deep House")));
        QSignalSpy savedGenre(&genres, &TrackEditController::fieldSaved);
        QSignalSpy wrote(session, &LibraryEditSession::saveFinished);
        session->save();
        assert(waitFor(session, &LibraryEditSession::saveFinished, [&] { return !wrote.isEmpty(); }));
        assert(wrote.takeFirst().at(0).toMap().value(QStringLiteral("error")).toString().isEmpty());
        bool saidGenre = false;
        for (const auto &signal : savedGenre) {
            saidGenre = saidGenre
                || (signal.at(1).toString() == QStringLiteral("genre") && signal.at(3).toString() == QStringLiteral("Deep House"));
        }
        assert(saidGenre && "the pane hears the genre is on the stick");
        const TrackRows after = buildStickPathIndex(pioneer, engine).rowsFor(file.toStdString());
        for (const CatalogRows *catalog : {&after.rekordbox, &after.oneLibrary, &after.engine}) {
            if (catalog->state == CatalogRows::State::Listed) {
                assert(!catalog->genres.empty());
                for (const auto &genre : catalog->genres) {
                    assert(genre == "Deep House");
                }
            }
        }
        registry->discardAll();
        QThreadPool::globalInstance()->waitForDone();
        std::cout << "case 8b (a genre staged, staged again, taken back, saved everywhere) OK\n";
    }

    // 8c. A genre Seabass cannot read (#370 R2-S2), on a stick of its own:
    //     export.pdb's track row names a genre_id no genres row has.
    //     setGenre refuses it, for every caller, saying why and what to do.
    {
        registry->discardAll();
        const fs::path unread = scratch / "stick-genre-unread";
        testing::copyPioneerFixture(fixture / "rekordbox", unread / "PIONEER", ec);
        assert(!ec);
        fs::copy(fixture / "engine", unread / "Engine Library", fs::copy_options::recursive, ec);
        assert(!ec);
        const QString unreadPioneer = pathToQString(unread / "PIONEER");
        const QString unreadEngine = pathToQString(unread / "Engine Library");
        const fs::path pdb = unread / "PIONEER" / "rekordbox" / "export.pdb";
        const auto id = static_cast<uint32_t>(std::stoul(track.sourceId));
        const QString unreadFile = QString::fromStdString(
            std::string(track.filePath).replace(0, pathToUtf8(stick).size(), pathToUtf8(unread)));
        {
            infrastructure::rekordbox::PdbRowWriter writer(pathToUtf8(pdb));
            assert(writer.setTrackGenre(id, "Doomed"));
            assert(writer.commit());
        }
        // The track row (subtype 0x24, id at 72) given genre_id 9999 at 60.
        std::string bytes;
        {
            std::ifstream in(pdb, std::ios::binary);
            bytes.assign(std::istreambuf_iterator<char>(in), {});
        }
        const auto u4 = [&](std::size_t at) {
            std::uint32_t v = 0;
            for (int i = 3; i >= 0; --i) {
                v = (v << 8) | static_cast<unsigned char>(bytes[at + static_cast<std::size_t>(i)]);
            }
            return v;
        };
        std::size_t row = std::string::npos;
        for (std::size_t at = 0; at + 76 <= bytes.size(); ++at) {
            if (bytes[at] == '\x24' && bytes[at + 1] == '\0' && u4(at + 72) == id && u4(at + 60) != 0) {
                assert(row == std::string::npos && "one row matches");
                row = at;
            }
        }
        assert(row != std::string::npos);
        bytes[row + 60] = '\x0f';
        bytes[row + 61] = '\x27';
        bytes[row + 62] = '\0';
        bytes[row + 63] = '\0';
        {
            std::ofstream out(pdb, std::ios::binary | std::ios::trunc);
            out << bytes;
        }
        TrackEditController unreadable;
        unreadable.lookUpTrack(unreadPioneer, unreadEngine, unreadFile);
        assert(waitFor(&unreadable, &TrackEditController::commentLimitChanged,
                       [&] { return unreadable.commentLimit().value(QStringLiteral("known")).toBool(); }));
        assert(!buildStickPathIndex(unreadPioneer, unreadEngine).rowsFor(unreadFile.toStdString()).rekordbox.genresReadable);
        LibraryEditSession *unreadSession = registry->sessionFor(registry->libraryIdForPath(unreadPioneer));
        assert(unreadSession);
        assert(!unreadable.setGenre(unreadPioneer, unreadEngine, unreadFile, QStringLiteral("T"), QString(),
                                    QStringLiteral("Ours")));
        assert(unreadable.errorMessage()
               == QStringLiteral("This genre can't be changed: Seabass can't read it in export.pdb. "
                                 "Set it in rekordbox and export the stick again."));
        // The same words for OneLibrary, naming its file, and for both.
        {
            TrackRows rows;
            rows.oneLibrary.genresReadable = false;
            assert(unreadableGenreRefusal(rows)
                   == QStringLiteral("This genre can't be changed: Seabass can't read it in exportLibrary.db. "
                                     "Set it in rekordbox and export the stick again."));
            rows.rekordbox.genresReadable = false;
            assert(unreadableGenreRefusal(rows)
                   == QStringLiteral("This genre can't be changed: Seabass can't read it in export.pdb and "
                                     "exportLibrary.db. Set it in rekordbox and export the stick again."));
        }
        assert(unreadSession->pendingCount() == 0 && !unreadable.hasStagedGenre(unreadFile));
        // The pane is told so before anyone types (#370 editor): not
        // readable, why and what to do.
        const QVariantMap unreadInfo = unreadable.trackInfo(unreadFile);
        assert(unreadInfo.value(QStringLiteral("genreReadable")).toBool() == false);
        assert(unreadInfo.value(QStringLiteral("genreUnreadable")).toString().contains(QStringLiteral("export.pdb")));
        // The rating stays editable.
        assert(unreadable.setRating(unreadPioneer, unreadEngine, unreadFile, QStringLiteral("T"), original, stars));
        registry->discardAll();
        QThreadPool::globalInstance()->waitForDone();
        std::cout << "case 8c (a genre that cannot be read is refused at staging) OK\n";
    }

    // 8d. What the genre editor asks of the controller (#370), on the
    //     stick 8b gave "Deep House": the stick's genres offered for what
    //     is typed, its own spelling of a genre typed in other capitals
    //     offered and not put in its place, and the genre staged exactly
    //     as typed.
    {
        controller.lookUpTrack(pioneer, engine, file);
        assert(waitFor(&controller, &TrackEditController::commentLimitChanged,
                       [&] { return controller.commentLimit().value(QStringLiteral("known")).toBool(); }));
        const QVariantMap info = controller.trackInfo(file);
        assert(info.value(QStringLiteral("genreReadable")).toBool());
        assert(info.value(QStringLiteral("genreUnreadable")).toString().isEmpty());
        assert(info.value(QStringLiteral("maxGenreLength")).toInt() == 255);
        assert(controller.genreSuggestions(QStringLiteral("deep")).contains(QStringLiteral("Deep House")));
        assert(controller.genreSuggestions(QStringLiteral("EEP h")).contains(QStringLiteral("Deep House")));
        assert(controller.genreSuggestions(QStringLiteral("zzzz")).isEmpty());
        assert(controller.genreSuggestions(QString(), 1).size() == 1);
        assert(controller.genreSpelling(QStringLiteral("  deep HOUSE ")) == QStringLiteral("Deep House"));
        assert(controller.genreSpelling(QStringLiteral("Deep House")).isEmpty() && "the stick's own spelling");
        assert(controller.genreSpelling(QStringLiteral("Deep Houses")).isEmpty() && "another genre");
        // R3-N4: blanks at the ends are cleaned at staging anyway.
        assert(controller.genreSpelling(QStringLiteral(" Deep House ")).isEmpty() && "only blanks differ");
        // R3-N1: a comment and a genre dropped at one switch are both said.
        controller.noteDroppedComment(QStringLiteral("A"));
        controller.noteDroppedGenre(QStringLiteral("B"), true);
        assert(controller.errorMessage().contains(QStringLiteral("The comment typed for \"A\""))
               && controller.errorMessage().contains(QStringLiteral("The genre typed for \"B\"")));
        controller.clearError();
        assert(controller.setGenre(pioneer, engine, file, QStringLiteral("T"), QStringLiteral("Deep House"),
                                   QStringLiteral("deep HOUSE")));
        assert(controller.stagedGenre(file) == QStringLiteral("deep HOUSE") && "written as typed");
        controller.unstageGenre(file);
        assert(!controller.hasStagedGenre(file));
        std::cout << "case 8d (the genre editor's suggestions, spelling and exact staging) OK\n";
    }

    // 8e. One genre for many tracks (#370, Set genre...), on 8c's stick,
    //     where the first track's genre cannot be read: the plan says
    //     before anything is staged how many get it and how many are left
    //     out and why; staging stages only those, exactly as typed; one
    //     Undo takes the batch back and gives a genre staged by hand
    //     before it back; saved, every library has it and the unreadable
    //     one is left as it was.
    {
        registry->discardAll();
        const fs::path unread = scratch / "stick-genre-unread";
        const QString unreadPioneer = pathToQString(unread / "PIONEER");
        const QString unreadEngine = pathToQString(unread / "Engine Library");
        const auto onUnread = [&](const std::string &path) {
            return QString::fromStdString(std::string(path).replace(0, pathToUtf8(stick).size(), pathToUtf8(unread)));
        };
        assert(tracks.size() >= 4);
        const QString bad = onUnread(tracks[0].filePath);
        QStringList files{bad};
        QVariantList rows{QVariantMap{{QStringLiteral("filePath"), bad}, {QStringLiteral("title"), QStringLiteral("T0")}}};
        for (std::size_t i = 1; i < 4; ++i) {
            files << onUnread(tracks[i].filePath);
            rows << QVariantMap{{QStringLiteral("filePath"), files.last()},
                                {QStringLiteral("title"), QStringLiteral("T%1").arg(i)}};
        }
        const QString nowhere = pathToQString(unread / "Contents" / "not-on-the-stick.mp3");
        files << nowhere;
        rows << QVariantMap{{QStringLiteral("filePath"), nowhere}, {QStringLiteral("title"), QStringLiteral("T4")}};

        TrackEditController batch;
        assert(!batch.genreBatchPlan(files, QStringLiteral("Zz Batch")).value(QStringLiteral("known")).toBool()
               && "nothing is counted before the stick is read");
        batch.lookUpTrack(unreadPioneer, unreadEngine, files[1]);
        assert(waitFor(&batch, &TrackEditController::commentLimitChanged,
                       [&] { return batch.commentLimit().value(QStringLiteral("known")).toBool(); }));
        LibraryEditSession *batchSession = registry->sessionFor(registry->libraryIdForPath(unreadPioneer));
        assert(batchSession);

        QVariantMap plan = batch.genreBatchPlan(files, QStringLiteral("Zz Batch"));
        assert(plan.value(QStringLiteral("known")).toBool());
        assert(plan.value(QStringLiteral("tracks")).toInt() == 5);
        assert(plan.value(QStringLiteral("change")).toInt() == 3);
        assert(plan.value(QStringLiteral("unreadable")).toInt() == 1);
        assert(plan.value(QStringLiteral("refused")).toInt() == 1);
        assert(plan.value(QStringLiteral("summary")).toString()
               == QStringLiteral("3 tracks get the genre \u201CZz Batch\u201D. 1 is left out: Seabass can't read its "
                                 "genre. Set it in rekordbox and export the stick again. 1 is left out, as Seabass "
                                 "does not edit it here: no catalog on the stick lists this file."));
        assert(batchSession->pendingCount() == 0 && "the plan stages nothing");
        // Over every track of the stick (wholeLibrary): the genres only the
        // tracks that change hold are then on no track, and are named.
        {
            QStringList everyFile;
            for (const auto &t : tracks) {
                if (!t.filePath.empty()) {
                    everyFile << onUnread(t.filePath);
                }
            }
            const StickPathIndex before = buildStickPathIndex(unreadPioneer, unreadEngine);
            const auto heldBy = [&](const QString &f) {
                std::set<std::string> held;
                const TrackRows r = before.rowsFor(f.toStdString());
                for (const CatalogRows *c : {&r.rekordbox, &r.oneLibrary, &r.engine}) {
                    if (c->state == CatalogRows::State::Listed) {
                        held.insert(c->genres.begin(), c->genres.end());
                    }
                }
                return held;
            };
            std::set<std::string> gone;
            for (const QString &f : everyFile) {
                if (f == bad) {
                    continue;
                }
                for (const std::string &g : heldBy(f)) {
                    if (!g.empty()) {
                        gone.insert(g);
                    }
                }
            }
            for (const std::string &g : heldBy(bad)) {
                gone.erase(g);
            }
            assert(!gone.empty() && "the fixture's tracks have genres");
            const QVariantMap whole = batch.genreBatchPlan(everyFile, QStringLiteral("Zz Batch"), true);
            assert(whole.value(QStringLiteral("genresGone")).toInt() == static_cast<int>(gone.size()));
            const QString said = whole.value(QStringLiteral("summary")).toString();
            assert(said.contains(gone.size() == 1 ? QStringLiteral("1 genre is then on no other track Seabass lists: ")
                                                  : QStringLiteral("%1 genres are then on no other track Seabass lists: ").arg(gone.size())));
            assert(said.contains(QStringLiteral("\u201C%1\u201D").arg(QString::fromStdString(*gone.begin()))));
            assert(plan.value(QStringLiteral("genresGone")).toInt() == 0 && "only said for the whole library");
        }
        // Too long: said, and nothing staged.
        plan = batch.genreBatchPlan(files, QString(MaxGenreLength + 1, QChar(0xe9)));
        assert(plan.value(QStringLiteral("tooLong")).toBool());
        assert(plan.value(QStringLiteral("summary")).toString().startsWith(
            QStringLiteral("A genre can be at most 255 characters long. Shorten it to set it.")));
        assert(batch.setGenreForTracks(unreadPioneer, unreadEngine, rows, QString(MaxGenreLength + 1, QChar(0xe9)),
                                       QStringLiteral("P")) == 0);
        assert(batch.errorMessage().contains(QStringLiteral("at most 255 characters")));
        assert(batchSession->pendingCount() == 0);

        // A genre staged by hand for one of them before the batch.
        const QString shown2 = QString::fromStdString(tracks[2].genre);
        assert(batch.setGenre(unreadPioneer, unreadEngine, files[2], QStringLiteral("T2"), shown2,
                              QStringLiteral("Mine")));
        assert(batch.setGenreForTracks(unreadPioneer, unreadEngine, rows, QStringLiteral("zz BATCH"),
                                       QStringLiteral("P")) == 3);
        assert(batchSession->pendingCount() == 3);
        for (int i = 1; i < 4; ++i) {
            assert(batch.stagedGenre(files[i]) == QStringLiteral("zz BATCH") && "written as typed");
        }
        assert(!batch.hasStagedGenre(bad) && !batch.hasStagedGenre(nowhere));
        assert(batch.genreBatchCount(QStringLiteral("P")) == 3);
        plan = batch.genreBatchPlan(files, QStringLiteral("zz BATCH"));
        assert(plan.value(QStringLiteral("change")).toInt() == 0 && plan.value(QStringLiteral("already")).toInt() == 3);
        assert(plan.value(QStringLiteral("summary")).toString().startsWith(
            QStringLiteral("No track changes. 3 already have it.")));

        // One Undo: the batch goes, the genre staged by hand comes back.
        batch.unstageGenreBatch(QStringLiteral("P"));
        assert(batch.genreBatchCount(QStringLiteral("P")) == 0);
        assert(!batch.hasStagedGenre(files[1]) && !batch.hasStagedGenre(files[3]));
        assert(batch.stagedGenre(files[2]) == QStringLiteral("Mine") && "the hand-staged genre is back");
        assert(batchSession->pendingCount() == 1);
        batch.unstageGenre(files[2]);

        // Staged again and saved: every library holds it, exactly.
        assert(batch.setGenreForTracks(unreadPioneer, unreadEngine, rows, QStringLiteral("zz BATCH"),
                                       QStringLiteral("P")) == 3);
        QSignalSpy wroteBatch(batchSession, &LibraryEditSession::saveFinished);
        batchSession->save();
        assert(waitFor(batchSession, &LibraryEditSession::saveFinished, [&] { return !wroteBatch.isEmpty(); }));
        assert(wroteBatch.takeFirst().at(0).toMap().value(QStringLiteral("error")).toString().isEmpty());
        const StickPathIndex readBack = buildStickPathIndex(unreadPioneer, unreadEngine);
        for (int i = 1; i < 4; ++i) {
            const TrackRows saved = readBack.rowsFor(files[i].toStdString());
            assert(saved.listedAnywhere());
            for (const CatalogRows *catalog : {&saved.rekordbox, &saved.oneLibrary, &saved.engine}) {
                if (catalog->state == CatalogRows::State::Listed) {
                    assert(!catalog->genres.empty());
                    for (const auto &genre : catalog->genres) {
                        assert(genre == "zz BATCH");
                    }
                }
            }
        }
        assert(!readBack.rowsFor(bad.toStdString()).rekordbox.genresReadable && "the unreadable one is left alone");
        registry->discardAll();
        QThreadPool::globalInstance()->waitForDone();
        std::cout << "case 8e (one genre for many tracks: plan, exact staging, one Undo, saved) OK\n";
    }

    // 8f. Review round 4 of the genre batches (#370), on 8c's stick:
    //     a batch takes back only the changes it staged and that are still
    //     staged so (M1: not one discarded and typed again, not one staged
    //     again by hand, nothing after a Save); a track two batches give
    //     the same genre keeps it while either stands (S2); while the
    //     stick is not read nothing is taken back and it says why (S1); an
    //     empty genre is never set (S4); a file named twice or under two
    //     spellings counts once (N1/N2).
    {
        registry->discardAll();
        const fs::path unread = scratch / "stick-genre-unread";
        const QString rb = pathToQString(unread / "PIONEER");
        const QString en = pathToQString(unread / "Engine Library");
        const auto onUnread = [&](const std::string &path) {
            return QString::fromStdString(std::string(path).replace(0, pathToUtf8(stick).size(), pathToUtf8(unread)));
        };
        assert(tracks.size() >= 5);
        const QString x = onUnread(tracks[1].filePath);
        const QString y = onUnread(tracks[2].filePath);
        const QString z = onUnread(tracks[3].filePath);
        const auto row = [](const QString &f) {
            return QVariant(QVariantMap{{QStringLiteral("filePath"), f}, {QStringLiteral("title"), QStringLiteral("T")}});
        };
        const QVariantList p1{row(x), row(y)};
        const QVariantList p2{row(x), row(z)};
        const QString xShown = QString::fromStdString(tracks[1].genre);
        TrackEditController b;
        b.lookUpTrack(rb, en, x);
        assert(waitFor(&b, &TrackEditController::commentLimitChanged,
                       [&] { return b.commentLimit().value(QStringLiteral("known")).toBool(); }));
        LibraryEditSession *s8f = registry->sessionFor(registry->libraryIdForPath(rb));
        assert(s8f);
        const auto settle = [&] {
            QThreadPool::globalInstance()->waitForDone();
            QCoreApplication::processEvents();
        };

        // M1, Discard all: the discarded "Mine" never comes back.
        assert(b.setGenre(rb, en, x, QStringLiteral("T"), xShown, QStringLiteral("Mine")));
        assert(b.setGenreForTracks(rb, en, p1, QStringLiteral("House"), QStringLiteral("P")) == 2);
        s8f->discard();
        settle();
        assert(!b.hasStagedGenre(x) && "discarded");
        assert(b.setGenre(rb, en, x, QStringLiteral("T"), xShown, QStringLiteral("House")));
        assert(b.genreBatchCount(QStringLiteral("P")) == 0 && "a discarded batch names nothing");
        b.unstageGenreBatch(QStringLiteral("P"));
        assert(b.stagedGenre(x) == QStringLiteral("House") && "the hand-typed genre stays, no discarded Mine");
        b.unstageGenre(x);

        // M1, the batch's change staged over by hand and then typed again:
        // no longer the batch's.
        assert(b.setGenreForTracks(rb, en, p1, QStringLiteral("House"), QStringLiteral("P")) == 2);
        assert(b.setGenre(rb, en, x, QStringLiteral("T"), xShown, QStringLiteral("Other")));
        assert(b.setGenre(rb, en, x, QStringLiteral("T"), xShown, QStringLiteral("House")));
        assert(b.genreBatchCount(QStringLiteral("P")) == 1 && "only y is still the batch's");
        b.unstageGenreBatch(QStringLiteral("P"));
        assert(b.stagedGenre(x) == QStringLiteral("House") && !b.hasStagedGenre(y));
        b.unstageGenre(x);

        // S2: x in two batches of one genre keeps it while either stands.
        assert(b.setGenreForTracks(rb, en, p1, QStringLiteral("House"), QStringLiteral("P1")) == 2);
        assert(b.setGenreForTracks(rb, en, p2, QStringLiteral("House"), QStringLiteral("P2")) == 1);
        // R5-N2: each counts what its Undo takes back, x in neither.
        assert(b.genreBatchCount(QStringLiteral("P1")) == 1 && b.genreBatchCount(QStringLiteral("P2")) == 1);
        b.unstageGenreBatch(QStringLiteral("P1"));
        assert(b.stagedGenre(x) == QStringLiteral("House") && "P2 still gives x the genre");
        assert(!b.hasStagedGenre(y) && b.stagedGenre(z) == QStringLiteral("House"));
        assert(b.genreBatchCount(QStringLiteral("P2")) == 2);
        b.unstageGenreBatch(QStringLiteral("P2"));
        assert(!b.hasStagedGenre(x) && !b.hasStagedGenre(z));

        // S1: the stick not read: nothing taken back, said why; then done.
        assert(b.setGenre(rb, en, x, QStringLiteral("T"), xShown, QStringLiteral("Mine")));
        assert(b.setGenreForTracks(rb, en, p1, QStringLiteral("House"), QStringLiteral("P")) == 2);
        b.invalidate();
        assert(!b.unstageGenreBatch(QStringLiteral("P")) && "refused, said so");
        assert(b.stagedGenre(x) == QStringLiteral("House") && b.stagedGenre(y) == QStringLiteral("House")
               && "nothing is taken back unread");
        assert(b.errorMessage().startsWith(QStringLiteral("The genres were not taken back: ")));
        assert(waitFor(&b, &TrackEditController::commentLimitChanged, [&] { return !b.indexReading(); }));
        b.unstageGenreBatch(QStringLiteral("P"));
        assert(b.stagedGenre(x) == QStringLiteral("Mine") && !b.hasStagedGenre(y) && "read: taken back, Mine again");
        b.unstageGenre(x);

        // R5-S2: P2 sets another genre over P1's on x. Taking P2 back gives
        // x P1's genre again and P1 owns it again; then P1's Undo gives
        // the hand-typed one.
        assert(b.setGenre(rb, en, x, QStringLiteral("T"), xShown, QStringLiteral("Mine")));
        assert(b.setGenreForTracks(rb, en, p1, QStringLiteral("House"), QStringLiteral("P1")) == 2);
        assert(b.setGenreForTracks(rb, en, p2, QStringLiteral("Techno"), QStringLiteral("P2")) == 2);
        assert(b.genreBatchCount(QStringLiteral("P1")) == 1 && b.genreBatchCount(QStringLiteral("P2")) == 2);
        assert(b.unstageGenreBatch(QStringLiteral("P2")));
        assert(b.stagedGenre(x) == QStringLiteral("House") && "back where it was before P2");
        assert(!b.hasStagedGenre(z));
        assert(b.genreBatchCount(QStringLiteral("P1")) == 2 && "P1 owns x again");
        assert(b.unstageGenreBatch(QStringLiteral("P1")));
        assert(b.stagedGenre(x) == QStringLiteral("Mine") && !b.hasStagedGenre(y));
        // The other order: P1 taken back under P2 leaves x Techno, and P2's
        // Undo then gives what was under P1.
        assert(b.setGenreForTracks(rb, en, p1, QStringLiteral("House"), QStringLiteral("P1")) == 2);
        assert(b.setGenreForTracks(rb, en, p2, QStringLiteral("Techno"), QStringLiteral("P2")) == 2);
        assert(b.unstageGenreBatch(QStringLiteral("P1")));
        assert(b.stagedGenre(x) == QStringLiteral("Techno") && !b.hasStagedGenre(y));
        assert(b.unstageGenreBatch(QStringLiteral("P2")));
        assert(b.stagedGenre(x) == QStringLiteral("Mine") && !b.hasStagedGenre(z) && "what was under P1");
        b.unstageGenre(x);

        // R5-S1: a Save that fails keeps every change staged, and the batch
        // its one Undo. A file where the backups folder goes fails it.
        assert(b.setGenre(rb, en, x, QStringLiteral("T"), xShown, QStringLiteral("Mine")));
        assert(b.setGenreForTracks(rb, en, p1, QStringLiteral("House"), QStringLiteral("P")) == 2);
        {
            const fs::path backups = pathFromUtf8(infrastructure::backup::backupDirForStickRoot(pathToUtf8(unread)));
            const fs::path aside = backups.parent_path() / "backups-aside";
            const bool had = fs::exists(backups);
            if (had) {
                fs::rename(backups, aside);
            }
            fs::create_directories(backups.parent_path());
            std::ofstream(backups) << "in the way";
            QSignalSpy failed(s8f, &LibraryEditSession::saveFinished);
            s8f->save();
            assert(waitFor(s8f, &LibraryEditSession::saveFinished, [&] { return !failed.isEmpty(); }));
            const QString error = failed.takeFirst().at(0).toMap().value(QStringLiteral("error")).toString();
            std::cerr << "8f failed save: " << error.toStdString() << "\n";
            assert(!error.isEmpty() && "the save failed");
            fs::remove(backups);
            if (had) {
                fs::rename(aside, backups);
            }
        }
        assert(s8f->pendingCount() == 2 && "the session keeps both changes");
        assert(b.stagedGenre(x) == QStringLiteral("House") && b.stagedGenre(y) == QStringLiteral("House"));
        assert(b.genreBatchCount(QStringLiteral("P")) == 2 && "the batch is kept");
        b.readIndex(rb, en);
        assert(waitFor(&b, &TrackEditController::commentLimitChanged, [&] { return !b.indexReading(); }));
        assert(b.unstageGenreBatch(QStringLiteral("P")));
        assert(b.stagedGenre(x) == QStringLiteral("Mine") && !b.hasStagedGenre(y) && "one Undo, Mine again");
        b.unstageGenre(x);

        // R6-S1: three batches on x, two of one genre, over "Mine" typed by
        // hand: P1 and P2 "House", then P3 "Techno". In every order of
        // Undo, x holds the genre of the last batch still there (else
        // Mine), y P1's and z P2's while each stands, and each count is
        // what its Undo would change.
        {
            const QStringList order{QStringLiteral("P1"), QStringLiteral("P2"), QStringLiteral("P3")};
            const std::map<QString, QString> genreOf{{QStringLiteral("P1"), QStringLiteral("House")},
                                                     {QStringLiteral("P2"), QStringLiteral("House")},
                                                     {QStringLiteral("P3"), QStringLiteral("Techno")}};
            QStringList undos = order;
            std::sort(undos.begin(), undos.end());
            do {
                assert(b.setGenre(rb, en, x, QStringLiteral("T"), xShown, QStringLiteral("Mine")));
                assert(b.setGenreForTracks(rb, en, p1, QStringLiteral("House"), QStringLiteral("P1")) == 2);
                assert(b.setGenreForTracks(rb, en, p2, QStringLiteral("House"), QStringLiteral("P2")) == 1);
                assert(b.setGenreForTracks(rb, en, QVariantList{row(x)}, QStringLiteral("Techno"), QStringLiteral("P3")) == 1);
                QStringList left = order;
                const auto check = [&] {
                    const QString top = left.isEmpty() ? QStringLiteral("Mine") : genreOf.at(left.back());
                    if (b.stagedGenre(x) != top) {
                        std::cerr << "after undoing " << undos.join(QLatin1Char(',')).toStdString() << " up to "
                                  << left.join(QLatin1Char(',')).toStdString() << " left: x is "
                                  << b.stagedGenre(x).toStdString() << ", not " << top.toStdString() << "\n";
                        assert(false);
                    }
                    assert(b.hasStagedGenre(y) == left.contains(QStringLiteral("P1")));
                    assert(b.hasStagedGenre(z) == left.contains(QStringLiteral("P2")));
                    for (const QString &batch : order) {
                        int expected = 0;
                        if (left.contains(batch)) {
                            expected = batch == QStringLiteral("P3") ? 0 : 1;  // y or z
                            const QString under = left.size() > 1 ? genreOf.at(left.at(left.size() - 2)) : QStringLiteral("Mine");
                            expected += left.back() == batch && under != genreOf.at(batch) ? 1 : 0;
                        }
                        if (b.genreBatchCount(batch) != expected) {
                            std::cerr << batch.toStdString() << " counts " << b.genreBatchCount(batch) << ", not "
                                      << expected << ", with " << left.join(QLatin1Char(',')).toStdString() << " left\n";
                            assert(false);
                        }
                    }
                };
                check();
                for (const QString &batch : undos) {
                    assert(b.unstageGenreBatch(batch));
                    left.removeAll(batch);
                    check();
                }
                b.unstageGenre(x);
            } while (std::next_permutation(undos.begin(), undos.end()));
        }

        // R6-N1: while a save writes, Undo takes nothing back (the session
        // would keep the change) and says why. The save fails: a file
        // where the backups folder goes.
        assert(b.setGenre(rb, en, x, QStringLiteral("T"), xShown, QStringLiteral("Mine")));
        assert(b.setGenreForTracks(rb, en, p1, QStringLiteral("House"), QStringLiteral("P")) == 2);
        {
            const fs::path backups = pathFromUtf8(infrastructure::backup::backupDirForStickRoot(pathToUtf8(unread)));
            const fs::path aside = backups.parent_path() / "backups-aside";
            const bool had = fs::exists(backups);
            if (had) {
                fs::rename(backups, aside);
            }
            std::ofstream(backups) << "in the way";
            QSignalSpy failed(s8f, &LibraryEditSession::saveFinished);
            s8f->save();
            assert(s8f->writing() && "the save runs");
            assert(!b.unstageGenreBatch(QStringLiteral("P")) && "refused while it writes");
            assert(b.errorMessage().startsWith(QStringLiteral("The genres were not taken back: ")));
            assert(b.stagedGenre(x) == QStringLiteral("House") && b.stagedGenre(y) == QStringLiteral("House")
                   && b.genreBatchCount(QStringLiteral("P")) == 2 && "everything as it was");
            assert(waitFor(s8f, &LibraryEditSession::saveFinished, [&] { return !failed.isEmpty(); }));
            assert(!failed.takeFirst().at(0).toMap().value(QStringLiteral("error")).toString().isEmpty());
            fs::remove(backups);
            if (had) {
                fs::rename(aside, backups);
            }
        }
        assert(s8f->pendingCount() == 2);
        b.readIndex(rb, en);
        assert(waitFor(&b, &TrackEditController::commentLimitChanged, [&] { return !b.indexReading(); }));
        assert(b.unstageGenreBatch(QStringLiteral("P")));
        assert(b.stagedGenre(x) == QStringLiteral("Mine") && !b.hasStagedGenre(y));
        b.unstageGenre(x);

        // After a Save no batch is left: the saved genre is the stick's.
        assert(b.setGenreForTracks(rb, en, QVariantList{row(y)}, QStringLiteral("Zz Saved"), QStringLiteral("P")) == 1);
        QSignalSpy wrote8f(s8f, &LibraryEditSession::saveFinished);
        s8f->save();
        assert(waitFor(s8f, &LibraryEditSession::saveFinished, [&] { return !wrote8f.isEmpty(); }));
        assert(wrote8f.takeFirst().at(0).toMap().value(QStringLiteral("error")).toString().isEmpty());
        assert(b.genreBatchCount(QStringLiteral("P")) == 0);
        b.readIndex(rb, en);
        assert(waitFor(&b, &TrackEditController::commentLimitChanged, [&] { return !b.indexReading(); }));

        // S4: an empty genre is never set.
        const QVariantMap emptyPlan = b.genreBatchPlan(QStringList{x, z}, QStringLiteral("  "));
        assert(emptyPlan.value(QStringLiteral("empty")).toBool());
        assert(emptyPlan.value(QStringLiteral("summary")).toString()
               == QStringLiteral("Type the genre to set. Seabass does not take the genre off many tracks at once."));
        assert(b.setGenreForTracks(rb, en, p2, QString(), QStringLiteral("E")) == 0);
        assert(b.errorMessage().startsWith(QStringLiteral("Type the genre to set.")));
        assert(!b.hasStagedGenre(x) && !b.hasStagedGenre(z));

        // N1/N2: x named twice and under a second spelling counts once.
        const QString xAgain = x.left(x.lastIndexOf(QLatin1Char('/'))) + QStringLiteral("/.")
                               + x.mid(x.lastIndexOf(QLatin1Char('/')));
        const QVariantMap once = b.genreBatchPlan(QStringList{x, x, xAgain, z}, QStringLiteral("Zz Once"));
        assert(once.value(QStringLiteral("tracks")).toInt() == 2);
        assert(once.value(QStringLiteral("change")).toInt() == 2);
        registry->discardAll();
        QThreadPool::globalInstance()->waitForDone();
        std::cout << "case 8f (batches: only their own changes, shared, unread, empty, once each) OK\n";
    }

    // 8g. Several selected tracks (#564), on 8c's stick: "track:" gives each
    //     its own batch, to be taken back by itself or together, with what
    //     lay under it back; staged in one step, and all or none.
    {
        registry->discardAll();
        const fs::path unread = scratch / "stick-genre-unread";
        const QString rb = pathToQString(unread / "PIONEER");
        const QString en = pathToQString(unread / "Engine Library");
        QStringList files;
        QVariantList rows;
        for (std::size_t i = 1; i < 4; ++i) {
            files << QString::fromStdString(std::string(tracks[i].filePath)
                                                .replace(0, pathToUtf8(stick).size(), pathToUtf8(unread)));
            rows << QVariantMap{{QStringLiteral("filePath"), files.last()}, {QStringLiteral("title"), QStringLiteral("T")}};
        }
        const QString each = QStringLiteral("track:");
        const QString several = QStringLiteral("Zz Several");
        TrackEditController b;
        b.lookUpTrack(rb, en, files[0]);
        assert(waitFor(&b, &TrackEditController::commentLimitChanged,
                       [&] { return b.commentLimit().value(QStringLiteral("known")).toBool(); }));
        LibraryEditSession *session = registry->sessionFor(registry->libraryIdForPath(rb));
        assert(session);
        // Under them: one typed by hand, one of a playlist's batch.
        assert(b.setGenre(rb, en, files[0], QStringLiteral("T"), QStringLiteral("no such"), QStringLiteral("Mine")));
        assert(b.setGenreForTracks(rb, en, {rows[1]}, QStringLiteral("House"), QStringLiteral("P")) == 1);

        QSignalSpy staged(session, &LibraryEditSession::pendingChanged);
        assert(b.setGenreForTracks(rb, en, rows, several, each) == 3);
        assert(staged.count() == 1 && "in one step");
        assert(session->pendingCount() == 3);
        assert(b.tracksWithOwnGenre(files) == files);
        assert(b.genreBatchCount(each + files[2]) == 1 && "each is a batch of its own");
        assert(b.unstageGenreBatch(each + files[2]));
        assert(!b.hasStagedGenre(files[2]) && b.stagedGenre(files[0]) == several && b.stagedGenre(files[1]) == several);
        assert(b.tracksWithOwnGenre(files) == files.mid(0, 2));

        // Set again, it replaces their own, and one step takes all back.
        staged.clear();
        assert(b.setGenreForTracks(rb, en, rows, QStringLiteral("Zz Again"), each) == 3);
        assert(staged.count() == 1 && "in one step with the ones it replaces");
        assert(b.genreBatchCount(QStringLiteral("P")) == 0 && b.tracksWithOwnGenre(files) == files);
        // The genre that lies under it, chosen for it: staged as that.
        assert(b.setGenreForTracks(rb, en, {rows[1]}, QStringLiteral("House"), each) == 0);
        assert(b.stagedGenre(files[1]) == QStringLiteral("House"));
        assert(b.setGenreForTracks(rb, en, {rows[0]}, QStringLiteral("Mine"), each) == 0);
        assert(b.stagedGenre(files[0]) == QStringLiteral("Mine"));
        assert(b.setGenreForTracks(rb, en, rows, QStringLiteral("Zz Again"), each) == 3);
        staged.clear();
        assert(b.unstageTrackGenres(files));
        assert(staged.count() <= 2 && "not one signal for each");
        assert(b.stagedGenre(files[0]) == QStringLiteral("Mine") && b.stagedGenre(files[1]) == QStringLiteral("House")
               && !b.hasStagedGenre(files[2]) && "each has what it had before");
        assert(b.genreBatchCount(QStringLiteral("P")) == 1 && b.tracksWithOwnGenre(files).isEmpty());
        session->discard();

        // Set again with nothing else staged: the session is not emptied on
        // the way, which would let go of the stick, where another Seabass
        // could take it and the genre set before be gone.
        assert(b.setGenreForTracks(rb, en, {rows[2]}, several, each) == 1);
        int fewest = session->pendingCount();
        const auto counted = QObject::connect(session, &LibraryEditSession::pendingChanged, session,
                                              [&] { fewest = std::min(fewest, session->pendingCount()); });
        assert(b.setGenreForTracks(rb, en, {rows[2]}, QStringLiteral("Zz Again"), each) == 1);
        QObject::disconnect(counted);
        assert(fewest == 1 && b.stagedGenre(files[2]) == QStringLiteral("Zz Again"));
        session->discard();

        // A playlist's genre set again with the file spelled otherwise, as
        // another library has it: that spelling's genre is not lost with
        // the one before.
        const QString batch = QStringLiteral("P");
        assert(b.setGenreForTracks(rb, en, {rows[2]}, several, batch) == 1);
        const auto slash = files[2].lastIndexOf(QLatin1Char('/'));
        QVariantMap otherwise = rows[2].toMap();
        otherwise.insert(QStringLiteral("filePath"), files[2].left(slash) + QStringLiteral("/.") + files[2].mid(slash));
        assert(b.setGenreForTracks(rb, en, {otherwise}, QStringLiteral("Zz Again"), batch) == 1);
        assert(session->pendingCount() == 1 && b.stagedGenre(files[2]) == QStringLiteral("Zz Again"));
        session->discard();

        // While a save writes: none is staged, and it says so. The save
        // fails: a file where the backups folder goes.
        assert(b.setGenre(rb, en, files[0], QStringLiteral("T"), QStringLiteral("no such"), QStringLiteral("Mine")));
        const fs::path backups = pathFromUtf8(infrastructure::backup::backupDirForStickRoot(pathToUtf8(unread)));
        const fs::path aside = backups.parent_path() / "backups-aside";
        const bool had = fs::exists(backups);
        if (had) {
            fs::rename(backups, aside);
        }
        fs::create_directories(backups.parent_path());
        std::ofstream(backups) << "in the way";
        QSignalSpy failed(session, &LibraryEditSession::saveFinished);
        session->save();
        assert(session->writing() && "the save runs");
        assert(b.setGenreForTracks(rb, en, rows, several, each) == 0);
        std::cout << "8g while the save writes: " << b.errorMessage().toStdString() << std::endl;
        assert(b.errorMessage().startsWith(QStringLiteral("Not changed: Seabass is saving changes to ")));
        assert(b.errorMessage() == session->writeRefusalText());
        assert(b.stagedGenre(files[0]) == QStringLiteral("Mine") && !b.hasStagedGenre(files[1]) && !b.hasStagedGenre(files[2]));
        assert(waitFor(session, &LibraryEditSession::saveFinished, [&] { return !failed.isEmpty(); }));
        fs::remove(backups);
        if (had) {
            fs::rename(aside, backups);
        }
        registry->discardAll();
        QThreadPool::globalInstance()->waitForDone();
        std::cout << "case 8g (several tracks: each its own batch, one step, all or none) OK\n";
    }

    // 9. A save or an unplugged stick (invalidate()) while the read of the
    //    stick is still RUNNING, with a click waiting: asking for the read
    //    again changes nothing and says nothing, so the page's handler for
    //    the signal cannot be called again for ever; the read is started
    //    again when the running one ends, and the answer is published
    //    once, as a finished read.
    {
        registry->discardAll();
        std::promise<void> entered;
        std::promise<void> release;
        std::shared_future<void> released = release.get_future().share();
        std::atomic<bool> enteredOnce{false};
        TrackEditController::setIndexBuildGateForTesting([&entered, &enteredOnce, released]() {
            if (!enteredOnce.exchange(true)) {
                entered.set_value();
            }
            released.wait();
        });
        TrackEditController running;
        running.readIndex(pioneer, engine);
        assert(entered.get_future().wait_for(seabass::tests::HangLimit) == std::future_status::ready);
        assert(running.indexReading() && running.indexBuildsForTesting() == 1);
        running.invalidate();
        assert(running.indexReading() && "a read is under way");
        QSignalSpy changed(&running, &TrackEditController::commentLimitChanged);
        for (int i = 0; i < 5; ++i) {
            running.readIndex(pioneer, engine);
        }
        assert(changed.isEmpty() && "asking again while the read runs changes and says nothing");
        assert(running.indexBuildsForTesting() == 1 && "and starts no second read beside it");
        TrackEditController::setIndexBuildGateForTesting({});
        release.set_value();
        assert(waitFor(&running, &TrackEditController::commentLimitChanged, [&] { return !running.indexReading(); }));
        assert(running.commentLimit().value(QStringLiteral("failed")).toBool() == false);
        assert(running.indexBuildsForTesting() == 2 && "the read was started again when the running one ended");
        assert(changed.size() == 2 && "published twice only: the stale read dropped, the answer");
        QThreadPool::globalInstance()->waitForDone();
        std::cout << "case 9 (a read invalidated while it runs is read again, and asking again is silent) OK\n";
    }

    // 10 to 22 (#425).
    {
        registry->discardAll();
        const QString library = registry->libraryIdForPath(pioneer);
        // As a page holds it: nothing is staged again in a session no page has.
        assert(registry->openSession(library, QStringLiteral("T"), pioneer, engine) == session);
        const QString comment = trackFieldChangeId(TrackField::Comment, file.toStdString());
        const QString note = QStringLiteral("T was left alone: its rating changed on the stick after you chose this. "
                                            "Look at it again on this page and choose anew.");
        TrackEditController page;
        QSignalSpy again(&page, &TrackEditController::stagedAgain);
        const auto known = [&] {
            page.lookUpTrack(pioneer, engine, file);
            assert(waitFor(&page, &TrackEditController::commentLimitChanged,
                           [&] { return page.commentLimit().value(QStringLiteral("known")).toBool(); }));
        };
        // The rating or comment changed on the stick by something other than
        // this session, in every library, as after a set on a player.
        const auto playerSets = [&](const TrackFieldValue &value) {
            QThreadPool::globalInstance()->waitForDone();
            infrastructure::StickReadSnapshots::instance().forget();
            const TrackRows rows = buildStickPathIndex(pioneer, engine).rowsFor(file.toStdString());
            application::CancellationToken token;
            SaveContext ctx(token, application::NullProgressReporter::instance(), nullptr, pioneer, engine);
            const SaveLoopResult done =
                runSaveLoop({std::make_shared<TrackFieldEditChange>(
                                pioneer, engine, file.toStdString(), std::string("T"), value, rows)},
                            ctx);
            assert(done.error.isEmpty() && done.skippedIds.isEmpty() && "the player's value is on the stick");
            infrastructure::StickReadSnapshots::instance().forget();
        };
        // 0 stars: none.
        const auto playerRates = [&](int value) {
            playerSets({TrackField::Rating, value == 0 ? std::nullopt : std::optional<int>(value), {}});
        };
        const auto playerComments = [&](const std::string &text) { playerSets({TrackField::Comment, std::nullopt, text}); };
        // The messages of the last time something was staged again.
        const auto said = [&] { return again.last().at(1).toStringList(); };
        const QString ratingLeft = QStringLiteral("T was left alone: its rating changed on the stick after you chose this. ");
        const QString commentLeft = QStringLiteral("T was left alone: its comment changed on the stick after you chose this. ");
        const QString choice = QStringLiteral(" staged again. Save to write yours, or take it back to keep the stick's.");
        // Starts from the stick rated `value`, that rating shown.
        const auto startFrom = [&](int value) {
            playerRates(value);
            page.invalidate();
            known();
        };
        const auto stickRating = [&] {
            QThreadPool::globalInstance()->waitForDone();
            infrastructure::StickReadSnapshots::instance().forget();
            const TrackRows rows = buildStickPathIndex(pioneer, engine).rowsFor(file.toStdString());
            assert(!rows.rekordbox.ratings.empty());
            return rows.rekordbox.ratings.front().value_or(0);
        };
        const auto save = [&] {
            QSignalSpy done(session, &LibraryEditSession::saveFinished);
            session->save();
            assert(waitFor(session, &LibraryEditSession::saveFinished, [&] { return !done.isEmpty(); }));
            const QVariantMap summary = done.takeFirst().at(0).toMap();
            if (!summary.value(QStringLiteral("error")).toString().isEmpty()) {
                std::cerr << "the save failed: " << summary.value(QStringLiteral("error")).toString().toStdString() << std::endl;
                assert(false);
            }
            return summary;
        };
        const auto rate = [&](int shown, int value) {
            return page.setRating(pioneer, engine, file, QStringLiteral("T"), shown, value);
        };

        // 10.
        startFrom(1);
        const QString commentBefore = QString::fromStdString(track.comment);
        assert(rate(1, 4));
        assert(page.setComment(pioneer, engine, file, QStringLiteral("T"), commentBefore, QStringLiteral("x")));
        assert(page.hasStagedComment(file) && page.stickRatingNow(file).isEmpty() && "nothing to compare with yet");
        playerRates(2);
        QSignalSpy rescan(&page, &TrackEditController::tracksSaved);
        // The read after the save is held, to look at the page before it.
        page.setHoldIndexForTesting(true);
        const QVariantMap summary = save();
        assert(summary.value(QStringLiteral("written")).toInt() == 1 && summary.value(QStringLiteral("leftAlone")).toInt() == 1);
        assert(summary.value(QStringLiteral("notes")).toString().split(QLatin1Char('\n')).contains(note));
        assert(!page.hasStagedRating(file) && again.isEmpty() && "not before the stick has been read again");
        assert(rescan.count() == 1 && "the page reads its list again");
        page.setHoldIndexForTesting(false);
        assert(waitFor(&page, &TrackEditController::stagedAgain, [&] { return !again.isEmpty(); }));
        assert(page.stagedRating(file) == 4 && session->pendingIds() == QStringList{id} && "staged again, and only that one");
        assert(page.stickRatingNow(file) == QStringLiteral("On the stick now: 2 stars"));
        assert(page.stickCommentNow(file).isEmpty() && !session->hasChange(comment));
        assert(again.front().at(0).toStringList() == QStringList{note} && "the line it replaces in the summary");
        assert(said() == QStringList{ratingLeft + QStringLiteral("The stick now has 2 stars, your 4 stars are") + choice}
               && "both values, for a user who opens no panel");
        assert(stickRating() == 2 && "nothing was written over what the user had not seen");
        std::cout << "case 10 (a rating left alone is staged again, with the stick's to compare) OK" << std::endl;

        // 11. Undo Last Save right after it.
        assert(session->canUndo());
        {
            QSignalSpy done(session, &LibraryEditSession::saveFinished);
            session->undoLastSave();
            assert(session->writing() && "the button does something");
            assert(waitFor(session, &LibraryEditSession::saveFinished, [&] { return !done.isEmpty(); }));
            const QVariantMap undone = done.takeFirst().at(0).toMap();
            assert(undone.value(QStringLiteral("error")).toString().isEmpty());
            assert(undone.value(QStringLiteral("notes")).toString().contains(
                       QStringLiteral("The edit staged again after that save was taken back with it."))
                   && "gone from the list, and said");
        }
        known();
        assert(!page.hasStagedRating(file) && page.stickRatingNow(file).isEmpty() && session->pendingCount() == 0);
        assert(again.count() == 1 && "and it is not staged once more");
        assert(stickRating() == 2);
        std::cout << "case 11 (Undo Last Save runs with the edit staged again) OK" << std::endl;

        // 11b. Typed text meets a save that is writing (#538): the refusal
        //      names it, so the window that kept the text can say why.
        startFrom(1);
        assert(rate(1, 4));
        {
            QSignalSpy done(session, &LibraryEditSession::saveFinished);
            session->save();
            assert(session->writing());
            assert(!page.setComment(pioneer, engine, file, QStringLiteral("T"), commentBefore, QStringLiteral("typed late")));
            assert(page.lastRefusal() == QStringLiteral("A save was writing to the stick."));
            assert(!page.hasStagedComment(file) && "nothing staged by the refused text");
            assert(waitFor(session, &LibraryEditSession::saveFinished, [&] { return !done.isEmpty(); }));
            done.takeFirst();
        }
        known();
        std::cout << "case 11b (a refused comment names the save that is writing) OK" << std::endl;

        // 12. Left alone a second time it is only named; the user's own
        //     choice starts afresh, and what is staged again is saved.
        startFrom(1);
        again.clear();
        assert(rate(1, 4));
        playerRates(2);
        save();
        assert(waitFor(&page, &TrackEditController::stagedAgain, [&] { return !again.isEmpty(); }));
        playerRates(3);
        assert(save().value(QStringLiteral("notes")).toString().contains(note) && "named");
        known();
        assert(again.count() == 1 && !page.hasStagedRating(file) && session->pendingCount() == 0 && "never a loop");
        assert(stickRating() == 3);
        assert(rate(3, 5));
        playerRates(1);
        QSignalSpy listAgain(&page, &TrackEditController::tracksSaved);
        assert(save().value(QStringLiteral("written")).toInt() == 0);
        assert(listAgain.count() == 1 && "nothing was written, and the list still shows the old rating: it is read again");
        assert(waitFor(&page, &TrackEditController::stagedAgain, [&] { return again.count() == 2; }));
        assert(page.stickRatingNow(file) == QStringLiteral("On the stick now: 1 star"));
        assert(said() == QStringList{ratingLeft + QStringLiteral("The stick now has 1 star, your 5 stars are") + choice});
        // Set by the user over the one staged again: his, and new.
        assert(rate(1, 4) && page.stickRatingNow(file).isEmpty());
        playerRates(2);
        save();
        assert(waitFor(&page, &TrackEditController::stagedAgain, [&] { return again.count() == 3; }));
        const QVariantMap written = save();
        assert(written.value(QStringLiteral("written")).toInt() == 1 && written.value(QStringLiteral("skipped")).toInt() == 0);
        assert(stickRating() == 4 && "what was staged again is written by the next save");
        std::cout << "case 12 (staged again once, until the user sets it) OK" << std::endl;

        // 13. Leaving with the save, or quitting with it: named, no more.
        again.clear();
        for (const bool quitting : {false, true}) {
            startFrom(1);
            assert(rate(1, 4));
            playerRates(2);
            if (quitting) {
                registry->setQuitAfterSave(true);
            } else {
                page.setProperty("leavingAfterSave", true);
            }
            assert(save().value(QStringLiteral("notes")).toString().contains(note));
            known();
            assert(again.isEmpty() && !page.hasStagedRating(file) && session->pendingCount() == 0);
            registry->setQuitAfterSave(false);
            page.setProperty("leavingAfterSave", false);
            // Nor later, with the next read.
            page.invalidate();
            known();
            assert(again.isEmpty() && session->pendingCount() == 0);
        }
        // Left while the read runs: nobody is there to look at it.
        startFrom(1);
        assert(rate(1, 4));
        playerRates(2);
        page.setHoldIndexForTesting(true);
        save();
        page.setProperty("leavingAfterSave", true);
        page.setHoldIndexForTesting(false);
        known();
        assert(again.isEmpty() && session->pendingCount() == 0);
        page.setProperty("leavingAfterSave", false);
        std::cout << "case 13 (leaving or quitting: nothing is staged again) OK" << std::endl;

        // 14. The words for no rating and for comments, and several edits
        //     of one save in one message.
        again.clear();
        startFrom(3);
        assert(rate(3, 1));
        playerRates(0);
        save();
        assert(waitFor(&page, &TrackEditController::stagedAgain, [&] { return again.count() == 1; }));
        assert(said() == QStringList{ratingLeft + QStringLiteral("The stick now has no rating, your 1 star is") + choice});
        registry->discardAll();
        startFrom(3);
        assert(rate(3, -1));
        playerRates(5);
        save();
        assert(waitFor(&page, &TrackEditController::stagedAgain, [&] { return again.count() == 2; }));
        assert(said()
               == QStringList{ratingLeft + QStringLiteral("The stick now has 5 stars, your choice of no rating is") + choice});
        registry->discardAll();
        // A comment is cut to 60 characters, "%1" in it is only text.
        const std::string mine = "Mine %1 opens with a long pad, then the drums, then the vocal and a break";
        const std::string theirs = "Theirs %2";
        playerComments("before");
        startFrom(3);
        assert(static_cast<std::size_t>(page.commentLimit().value(QStringLiteral("units")).toInt()) >= mine.size() + 5
               && "the fixture's track takes the long comment");
        assert(rate(3, 4));
        assert(page.setComment(pioneer, engine, file, QStringLiteral("T"), QStringLiteral("before"),
                               QString::fromStdString(mine)));
        playerRates(2);
        playerComments(theirs);
        assert(save().value(QStringLiteral("leftAlone")).toInt() == 2);
        assert(waitFor(&page, &TrackEditController::stagedAgain, [&] { return again.count() == 3; }));
        assert(page.hasStagedComment(file) && page.stagedRating(file) == 4 && session->pendingCount() == 2);
        assert(page.stickCommentNow(file) == QStringLiteral("On the stick now: Theirs %2"));
        const QStringList both = said();
        assert(again.last().at(0).toStringList().size() == 2 && both.size() == 2 && "one signal for the whole save");
        assert(both.contains(ratingLeft + QStringLiteral("The stick now has 2 stars, your 4 stars are") + choice));
        const QString cut = QString::fromStdString(mine).left(59).trimmed() + QChar(0x2026);
        assert(both.contains(commentLeft + QStringLiteral("The stick now has the comment \"Theirs %2\", your comment \"")
                             + cut + QStringLiteral("\" is") + choice));
        registry->discardAll();
        // Alike as far as they would be cut, they are said whole; and none.
        const std::string nearly = mine + " more";
        assert(page.setComment(pioneer, engine, file, QStringLiteral("T"), QString::fromStdString(theirs),
                               QString::fromStdString(mine)));
        playerComments(nearly);
        save();
        assert(waitFor(&page, &TrackEditController::stagedAgain, [&] { return again.count() == 4; }));
        assert(said()
               == QStringList{commentLeft + QStringLiteral("The stick now has the comment \"") + QString::fromStdString(nearly)
                              + QStringLiteral("\", your comment \"") + QString::fromStdString(mine) + QStringLiteral("\" is")
                              + choice});
        registry->discardAll();
        assert(page.setComment(pioneer, engine, file, QStringLiteral("T"), QString::fromStdString(nearly), QStringLiteral("x")));
        playerComments("");
        save();
        assert(waitFor(&page, &TrackEditController::stagedAgain, [&] { return again.count() == 5; }));
        assert(said() == QStringList{commentLeft + QStringLiteral("The stick now has no comment, your comment \"x\" is") + choice});
        registry->discardAll();
        std::cout << "case 14 (the message says both values, several edits in one) OK" << std::endl;

        // 15. Discarded or undone before the stick is read again: what the
        //     save left alone goes with it, and stays away.
        again.clear();
        QString shown;
        for (const bool undone : {false, true}) {
            startFrom(1);
            const QString next = undone ? QStringLiteral("second") : QStringLiteral("first");
            assert(rate(1, 4));
            assert(page.setComment(pioneer, engine, file, QStringLiteral("T"), shown, next));
            playerRates(2);
            page.setHoldIndexForTesting(true);
            assert(save().value(QStringLiteral("notes")).toString().contains(note) && session->canUndo());
            if (undone) {
                QSignalSpy done(session, &LibraryEditSession::saveFinished);
                session->undoLastSave();
                assert(waitFor(session, &LibraryEditSession::saveFinished, [&] { return !done.isEmpty(); }));
                assert(done.takeFirst().at(0).toMap().value(QStringLiteral("error")).toString().isEmpty());
            } else {
                QThreadPool::globalInstance()->waitForDone();
                assert(session->stage(std::make_unique<TrackFieldEditChange>(
                    pioneer, engine, file.toStdString(), std::string("T"),
                    TrackFieldValue{TrackField::Comment, std::nullopt, "another"},
                    buildStickPathIndex(pioneer, engine).rowsFor(file.toStdString()))));
                registry->discardAll();
                shown = next;
            }
            assert(again.isEmpty() && "the stick has not been read again yet");
            page.setHoldIndexForTesting(false);
            known();
            assert(again.isEmpty() && !page.hasStagedRating(file) && session->pendingCount() == 0);
            assert(stickRating() == 2);
        }
        std::cout << "case 15 (discarded or undone before the read: nothing is staged again) OK" << std::endl;

        // 16. By the time of that read the stick holds what the user chose:
        //     nothing left to write, and that is what is said, rather than
        //     to choose anew.
        startFrom(1);
        assert(rate(1, 4));
        playerRates(2);
        page.setHoldIndexForTesting(true);
        save();
        playerRates(4);
        page.invalidate();
        page.setHoldIndexForTesting(false);
        known();
        assert(!page.hasStagedRating(file) && session->pendingCount() == 0);
        assert(again.count() == 1 && again.last().at(0).toStringList() == QStringList{note});
        assert(said()
               == QStringList{QStringLiteral("T was left alone: the stick has your rating already, so there is nothing left "
                                             "to save.")});
        again.clear();
        startFrom(1);
        assert(rate(1, -1));
        playerRates(2);
        page.setHoldIndexForTesting(true);
        save();
        playerRates(0);
        page.invalidate();
        page.setHoldIndexForTesting(false);
        known();
        assert(session->pendingCount() == 0 && again.count() == 1);
        assert(said()
               == QStringList{QStringLiteral("T was left alone: the stick has no rating for it, as you chose, so there is "
                                             "nothing left to save.")});
        again.clear();
        // And with no track's details open the stick is read all the same.
        startFrom(1);
        assert(rate(1, 4));
        playerRates(2);
        page.lookUpTrack(pioneer, engine, QString());
        save();
        assert(waitFor(&page, &TrackEditController::stagedAgain, [&] { return !again.isEmpty(); }));
        assert(page.stagedRating(file) == 4);
        registry->discardAll();
        std::cout << "case 16 (staged again only when there is something to write, and with no track shown) OK" << std::endl;

        // 17. The track is gone by the time the stick is read again: another
        //     library's catalogs stand where the stick's were.
        again.clear();
        startFrom(1);
        assert(rate(1, 4));
        playerRates(2);
        const fs::path other = scratch / "other";
        const fs::path otherFixture = fixture.parent_path() / "anonymized_library";
        fs::create_directories(other / "PIONEER");
        fs::create_directories(other / "Engine Library" / "Database2");
        fs::copy(otherFixture / "rekordbox" / "rekordbox", other / "PIONEER" / "rekordbox", fs::copy_options::recursive);
        fs::copy_file(otherFixture / "engine" / "Database2" / "m.db", other / "Engine Library" / "Database2" / "m.db");
        const auto swapWith = [&stick](const fs::path &from, const fs::path &to) {
            for (const char *name : {"PIONEER", "Engine Library"}) {
                fs::rename(stick / name, to / name);
                fs::rename(from / name, stick / name);
            }
            infrastructure::StickReadSnapshots::instance().forget();
        };
        const fs::path was = scratch / "was";
        fs::create_directories(was);
        std::once_flag swapped;
        TrackEditController::setIndexBuildGateForTesting(
            [&]() { std::call_once(swapped, [&] { swapWith(other, was); }); });
        assert(save().value(QStringLiteral("notes")).toString().contains(note) && "the save names it");
        known();
        assert(!page.commentLimit().value(QStringLiteral("editable")).toBool() && "no library lists the track now");
        assert(again.isEmpty() && !page.hasStagedRating(file) && session->pendingCount() == 0);
        QThreadPool::globalInstance()->waitForDone();
        TrackEditController::setIndexBuildGateForTesting({});
        swapWith(was, other);
        std::cout << "case 17 (the track is gone by the read after the save: nothing is staged again) OK" << std::endl;

        // 18. The stick cannot be read after the save, so there is nothing to
        //     show the rating against; nor later, when it can be read again.
        startFrom(1);
        assert(rate(1, 4));
        playerRates(2);
        const fs::path engineDb = stick / "Engine Library" / "Database2" / "m.db";
        const fs::path kept = scratch / "kept-m.db";
        std::once_flag damaged;
        TrackEditController::setIndexBuildGateForTesting([&]() {
            std::call_once(damaged, [&] {
                fs::copy_file(engineDb, kept);
                std::ofstream(engineDb, std::ios::binary | std::ios::trunc) << "not a database";
            });
        });
        save();
        assert(waitFor(&page, &TrackEditController::commentLimitChanged,
                       [&] { return page.commentLimit().value(QStringLiteral("failed")).toBool(); }));
        assert(again.isEmpty() && !page.hasStagedRating(file) && session->pendingCount() == 0);
        QThreadPool::globalInstance()->waitForDone();
        TrackEditController::setIndexBuildGateForTesting({});
        fs::copy_file(kept, engineDb, fs::copy_options::overwrite_existing);
        infrastructure::StickReadSnapshots::instance().forget();
        page.invalidate();
        known();
        assert(again.isEmpty() && !page.hasStagedRating(file) && session->pendingCount() == 0);
        registry->discardAll();
        std::cout << "case 18 (the stick cannot be read after the save: nothing is staged again) OK" << std::endl;

        // 19. The room for the comment shrinks between the save and the read
        //     after it: the comment is not staged again, as it could not be
        //     saved, and the message gives the room there is.
        again.clear();
        playerComments("before");
        startFrom(1);
        const int roomBefore = page.commentLimit().value(QStringLiteral("units")).toInt();
        assert(page.commentLimit().value(QStringLiteral("limited")).toBool() && roomBefore > 1000);
        assert(page.setComment(pioneer, engine, file, QStringLiteral("T"), QStringLiteral("before"),
                               QString(roomBefore, QLatin1Char('u'))));
        playerComments("theirs");
        const fs::path pdb = stick / "PIONEER" / "rekordbox" / "export.pdb";
        const fs::path roomy = scratch / "kept-export.pdb";
        std::once_flag filled;
        TrackEditController::setIndexBuildGateForTesting([&]() {
            std::call_once(filled, [&] {
                fs::copy_file(pdb, roomy);
                testing::leaveNoRoomForANewTrackPage(pdb);
            });
        });
        assert(save().value(QStringLiteral("leftAlone")).toInt() == 1);
        known();
        QThreadPool::globalInstance()->waitForDone();
        TrackEditController::setIndexBuildGateForTesting({});
        const int roomNow = page.commentLimit().value(QStringLiteral("units")).toInt();
        assert(page.commentLimit().value(QStringLiteral("editable")).toBool() && roomNow > 0 && roomNow < roomBefore);
        assert(!page.hasStagedComment(file) && session->pendingCount() == 0);
        assert(again.count() == 1);
        assert(said()
               == QStringList{QStringLiteral("T was left alone: its comment changed on the stick after you chose this, and "
                                             "your new one can no longer be written. DeviceLibrary now has room for %1 "
                                             "characters in this track's comment, and yours has %2. Choose a shorter one.")
                                  .arg(roomNow)
                                  .arg(roomBefore)});
        fs::copy_file(roomy, pdb, fs::copy_options::overwrite_existing);
        infrastructure::StickReadSnapshots::instance().forget();
        std::cout << "case 19 (a comment that no longer fits is not staged again, and the message says so) OK" << std::endl;

        // 20. The libraries hold different values after the save: each is
        //     named with where it is, as the next save replaces them all.
        const auto oneLibraryHolds = [&](const std::optional<int> &value, const std::optional<std::string> &text) {
            QThreadPool::globalInstance()->waitForDone();
            infrastructure::StickReadSnapshots::instance().forget();
            {
                infrastructure::onelibrary::OneLibraryCueWriter writer(pathToUtf8(stick / "PIONEER"));
                writer.writeAnnotationForPath(file.toStdString(), value, text);
                writer.finishWriting();
            }
            infrastructure::StickReadSnapshots::instance().forget();
        };
        again.clear();
        startFrom(1);
        const TrackRows listed = buildStickPathIndex(pioneer, engine).rowsFor(file.toStdString());
        assert(listed.rekordbox.state == CatalogRows::State::Listed && listed.oneLibrary.state == CatalogRows::State::Listed);
        const QString others = listed.engine.state == CatalogRows::State::Listed
            ? QStringLiteral(" in DeviceLibrary and Engine DJ, ")
            : QStringLiteral(" in DeviceLibrary, ");
        assert(rate(1, 5));
        playerRates(2);
        oneLibraryHolds(4, std::nullopt);
        save();
        assert(waitFor(&page, &TrackEditController::stagedAgain, [&] { return again.count() == 1; }));
        assert(page.stickRatingNow(file)
               == QStringLiteral("On the stick now: 2 stars") + others + QStringLiteral("4 stars in OneLibrary"));
        assert(said()
               == QStringList{ratingLeft + QStringLiteral("The stick now has 2 stars") + others
                              + QStringLiteral("4 stars in OneLibrary; your 5 stars are") + choice});
        registry->discardAll();
        playerComments("before");
        startFrom(1);
        assert(page.setComment(pioneer, engine, file, QStringLiteral("T"), QStringLiteral("before"), QStringLiteral("mine")));
        playerComments("theirs");
        oneLibraryHolds(std::nullopt, "another");
        save();
        assert(waitFor(&page, &TrackEditController::stagedAgain, [&] { return again.count() == 2; }));
        assert(said()
               == QStringList{commentLeft + QStringLiteral("The stick now has the comment \"theirs\"") + others
                              + QStringLiteral("the comment \"another\" in OneLibrary; your comment \"mine\" is") + choice});
        registry->discardAll();
        std::cout << "case 20 (libraries that disagree: every value is named) OK" << std::endl;

        // 21. Save All: named, and nothing is staged behind the user, now or
        //     with a later read.
        again.clear();
        startFrom(1);
        assert(rate(1, 4));
        playerRates(2);
        {
            QSignalSpy done(session, &LibraryEditSession::saveFinished);
            registry->saveAll();
            assert(registry->savingAll() && session->writing());
            assert(waitFor(session, &LibraryEditSession::saveFinished, [&] { return !done.isEmpty(); }));
            assert(done.takeFirst().at(0).toMap().value(QStringLiteral("notes")).toString().contains(note));
        }
        known();
        assert(!registry->savingAll());
        page.invalidate();
        known();
        assert(again.isEmpty() && !page.hasStagedRating(file) && session->pendingCount() == 0);
        assert(stickRating() == 2);
        std::cout << "case 21 (Save All: nothing is staged again) OK" << std::endl;

        // 22. By that read OneLibrary holds a rating Seabass cannot read: not
        //     "no rating", so nothing is staged again over it. Rated by the
        //     user after that, it is written.
        startFrom(1);
        assert(rate(1, 4));
        playerRates(2);
        page.setHoldIndexForTesting(true);
        save();
        oneLibraryHolds(9, std::nullopt);
        page.invalidate();
        page.setHoldIndexForTesting(false);
        known();
        assert(!page.hasStagedRating(file) && session->pendingCount() == 0 && again.count() == 1);
        assert(again.last().at(0).toStringList() == QStringList{note});
        assert(said()
               == QStringList{QStringLiteral("T was left alone: OneLibrary holds a rating for it that Seabass cannot read. "
                                             "Look at it again on this page and choose anew.")});
        assert(rate(2, 4));
        assert(save().value(QStringLiteral("written")).toInt() == 1 && stickRating() == 4);
        known();
        registry->discardAll();
        registry->closeSession(library);
        std::cout << "case 22 (a rating that cannot be read is not staged over again) OK" << std::endl;
    }

    return 0;
}
