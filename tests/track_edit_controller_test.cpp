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

#include <QCoreApplication>
#include <QSignalSpy>
#include <QThreadPool>

#include <atomic>
#include <chrono>
#include <future>

#include <cassert>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <set>
#include <string>

#include "application/use_cases/scan_library.hpp"
#include "gui/edit/edit_session_registry.hpp"
#include "gui/edit/library_edit_session.hpp"
#include "gui/edit/changes/track_field_edit_change.hpp"
#include "gui/edit/pending_change.hpp"
#include "gui/qt_path.hpp"
#include "gui/track_edit_controller.hpp"
#include "infrastructure/database_read_copy.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"

#include "fixture_copy.hpp"
#include "nothing_else_running.hpp"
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

// Waits for `done` by the signal that can make it true, never by sleeping:
// each wait returns as soon as `signal` fires, and gives up after a minute.
template <typename Object, typename Signal>
bool waitFor(Object *object, Signal signal, const std::function<bool()> &done)
{
    QSignalSpy spy(object, signal);
    for (int i = 0; i < 12 && !done(); ++i) {
        spy.wait(5000);
    }
    return done();
}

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
        assert(entered.get_future().wait_for(std::chrono::seconds(30)) == std::future_status::ready);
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
        assert(entered.get_future().wait_for(std::chrono::seconds(30)) == std::future_status::ready);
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
        assert(entered.get_future().wait_for(std::chrono::seconds(30)) == std::future_status::ready);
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

    return 0;
}
