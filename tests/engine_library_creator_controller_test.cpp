// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Create Engine Library writes only to the stick its page read (#383): a
// different stick put in at the same place between the page's read and
// Create is refused, on the page, with nothing written and the stick's
// lock left free. A scratch folder stands in for the stick; the stick's
// identity is the registry's test probe.
//
// A create cut short by a pulled stick before its copy onto the stick
// began runs again by itself once that very stick is back (#232). One
// pulled in its copy offers "Carry on", which removes only what that copy
// left, as it left it, after an OK, and then runs again.

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QDir>
#include <QSignalSpy>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <string>
#include <thread>

#include "gui/edit/direct_write_hold.hpp"
#include "gui/edit/edit_session_registry.hpp"
#include "gui/engine_library_creator_controller.hpp"
#include "gui/qt_path.hpp"
#include "gui/stick_events.hpp"
#include "hang_limit.hpp"
#include "nothing_else_running.hpp"
#include "scratch_path.hpp"

using seabass::gui::DirectWriteHold;
using seabass::gui::EditSessionRegistry;
using seabass::gui::EngineLibraryCreatorController;
namespace fs = std::filesystem;

namespace
{

int failures = 0;

void check(bool ok, const std::string &what)
{
    std::cout << (ok ? "ok: " : "FAILED: ") << what << "\n";
    failures += ok ? 0 : 1;
}

void setStick(const char *id)
{
    const QString strongId = QString::fromLatin1(id);
    EditSessionRegistry::setStickIdentityProbeForTesting(
        [strongId](const QString &) { return EditSessionRegistry::ProbedIdentity{strongId, true}; });
}

bool waitUntil(const std::function<bool()> &done, int ms = seabass::tests::HangLimitMs)
{
    QElapsedTimer clock;
    clock.start();
    while (!done() && clock.elapsed() < ms) {
        QCoreApplication::processEvents(QEventLoop::AllEvents, 20);
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return done();
}

void processFor(int ms)
{
    waitUntil([] { return false; }, ms);
}

// The stick goes during the first run of each case: the run hears it
// while it works and ends as `ending` says. The run again, if any, ends
// well. `back` is the strong identity of the stick put back.
void pulledCreateRunsAgain(const fs::path &stick, const QString &rekordbox)
{
    using seabass::gui::EngineLibraryCreationTaskResult;
    const QString root = seabass::gui::pathToQString(stick);
    QStringList toasts;
    QObject listening;
    QObject::connect(EditSessionRegistry::instance(), &EditSessionRegistry::taskRunsAgain, &listening,
                     [&toasts](const QString &message) { toasts << message; });

    enum class Ending { FailedBeforeCopy, FailedInCopy, Cancelled };
    struct Way {
        const char *what;
        Ending ending;
        const char *back;
        bool runsAgain;
        bool problems = false;
    };
    for (const Way way : {Way{"pulled before the copy, the same stick back: ", Ending::FailedBeforeCopy, "one", true},
                          Way{"pulled before the copy, another stick back: ", Ending::FailedBeforeCopy, "two", false},
                          Way{"pulled in the copy, the same stick back: ", Ending::FailedInCopy, "one", false},
                          Way{"pulled in the copy, back with problems: ", Ending::FailedInCopy, "one", false, true},
                          Way{"cancelled, the same stick back: ", Ending::Cancelled, "one", false}}) {
        const std::string what = way.what;
        toasts.clear();
        std::atomic<int> runs{0};
        const Ending ending = way.ending;
        EngineLibraryCreatorController::setRunForTesting([&runs, ending, root](const QString &) {
            EngineLibraryCreationTaskResult result;
            if (++runs > 1) {
                result.tracksCreated = 1;
                result.tracksTotal = 1;
                result.stickWritten = true;
                return result;
            }
            QMetaObject::invokeMethod(
                qApp, [root] { seabass::gui::StickEvents::instance().announceStickGone(root); },
                Qt::QueuedConnection);
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
            switch (ending) {
            case Ending::FailedBeforeCopy:
                result.errorMessage = QStringLiteral("could not read the track");
                break;
            case Ending::FailedInCopy:
                result.errorMessage = QStringLiteral("could not write the database");
                result.stickWritten = true;
                break;
            case Ending::Cancelled:
                result.cancelled = true;
                break;
            }
            return result;
        });
        setStick("one");
        EngineLibraryCreatorController controller;
        const bool problems = way.problems;
        controller.rerunForTesting().watchForTesting().setCheck([problems](const std::string &, const std::string &) {
            return problems ? std::vector<std::string>{"the Engine database is damaged"} : std::vector<std::string>{};
        });
        controller.readStick(rekordbox);
        controller.create(rekordbox, 2, QStringLiteral("T"));
        check(waitUntil([&] { return runs == 1 && !controller.busy(); }), what + "the first run ends");
        processFor(100);
        // Written in the copy, it waits too, only to say what the check
        // finds (S4); a run the user stopped waits for nothing.
        const bool waits = controller.rerunForTesting().waiting();
        check(waits == (ending != Ending::Cancelled),
              what + (ending != Ending::Cancelled ? "it waits for the stick" : "nothing waits"));
        setStick(way.back);
        seabass::gui::StickEvents::instance().announceStickBack(root, QStringLiteral("hardware"),
                                                                QString::fromLatin1(way.back));
        // Wait for what should happen, not for a fixed time: a loaded
        // machine is slow. Only "nothing happens" gets a fixed time.
        if (way.runsAgain) {
            waitUntil([&] { return runs > 1 && !controller.busy(); });
        } else if (way.problems) {
            waitUntil([&] { return controller.errorMessage().contains(QStringLiteral("Check and Repair")); });
        } else if (waits && std::string(way.back) == "one") {
            waitUntil([&] { return !controller.rerunForTesting().waiting(); });
        } else {
            processFor(600);
        }
        processFor(100);
        if (way.runsAgain) {
            check(runs == 2 && controller.errorMessage().isEmpty(), what + "it ran again and ended well");
            check(toasts.size() == 1 && toasts.front().contains(QStringLiteral("Creating the Engine library"))
                      && toasts.front().contains(QStringLiteral("runs again")),
                  what + "one toast: \"" + toasts.join(QStringLiteral(" | ")).toStdString() + "\"");
            check(!controller.rerunForTesting().waiting(), what + "nothing waits after it");
        } else {
            check(runs == 1 && toasts.isEmpty(), what + "nothing runs again, no toast");
            // Another stick back leaves it waiting for its own.
            if (std::string(way.back) == "one") {
                check(!controller.rerunForTesting().waiting(), what + "nothing waits once the stick is back");
            }
            controller.rerunForTesting().cancel();
        }
        if (way.problems) {
            const QString message = controller.errorMessage();
            check(message.contains(QStringLiteral("the Engine database is damaged"))
                      && message.contains(QStringLiteral("Check and Repair")),
                  what + "the page says what the check found: \"" + message.toStdString() + "\"");
        } else if (ending == Ending::FailedInCopy) {
            check(controller.errorMessage() == QStringLiteral("could not write the database"),
                  what + "its own message stays");
        }
        DirectWriteHold after;
        const QString id = EditSessionRegistry::instance()->libraryIdForPath(rekordbox);
        check(!after.acquire({id}, QStringLiteral("T")).has_value(), what + "the stick's lock is left free");
        after.release();
    }
    EngineLibraryCreatorController::setRunForTesting({});

    // The real run on a stick with nothing to read fails before its copy:
    // it waits for the stick, as for a pull.
    {
        setStick("one");
        EngineLibraryCreatorController controller;
        controller.rerunForTesting().watchForTesting().setCheck(
            [](const std::string &, const std::string &) { return std::vector<std::string>{}; });
        controller.readStick(rekordbox);
        controller.create(rekordbox, 2, QStringLiteral("T"));
        seabass::gui::StickEvents::instance().announceStickGone(root);
        check(waitUntil([&] { return !controller.busy(); }), "real run on an empty stick ends");
        processFor(100);
        check(!controller.errorMessage().isEmpty() && controller.rerunForTesting().waiting()
                  && !fs::exists(stick / "Engine Library"),
              "real run failed before its copy, pulled: it waits for the stick (\""
                  + controller.errorMessage().toStdString() + "\")");
        controller.rerunForTesting().cancel();
    }
}

// A create pulled out in its copy onto the stick, that very stick back
// and checked: "Carry on" shows what the stopped copy left, removes it on
// the OK and only then runs again (#232 S4b). Anything not as the copy
// left it, or another stick, and nothing is removed.
void pulledCreateCarriesOn(const fs::path &stick, const QString &rekordbox)
{
    using seabass::gui::EngineLibraryCreationTaskResult;
    using seabass::infrastructure::engine::MadeOnTarget;
    const QString root = seabass::gui::pathToQString(stick);
    const fs::path library = stick / "Engine Library";
    const fs::path database = library / "Database2" / "m.db";
    const auto pathOf = [](const fs::path &place) { return seabass::gui::pathToQString(place); };

    enum class Then { Clean, AppearedBeforeCarryOn, AppearedBeforeOk, AnotherStick, FolderBackBeforeOk, LockedAtOk };
    struct Way {
        const char *what;
        Then then;
    };
    for (const Way way : {Way{"carry on, clean: ", Then::Clean},
                          Way{"carry on, a file appeared in the Engine folder in between: ", Then::AppearedBeforeCarryOn},
                          Way{"carry on, a file appeared between the list and the OK: ", Then::AppearedBeforeOk},
                          Way{"carry on, another stick there: ", Then::AnotherStick},
                          Way{"carry on, a folder not shown came back before the OK: ", Then::FolderBackBeforeOk},
                          Way{"carry on, the lock is taken at the OK: ", Then::LockedAtOk}}) {
        const std::string what = way.what;
        fs::remove_all(library);
        const fs::path extra = library / "Extra";  // made by the copy, already taken back
        std::atomic<int> runs{0};
        std::atomic<bool> libraryThereAtRunAgain{true};
        EngineLibraryCreatorController::setRunForTesting([&, root](const QString &) {
            EngineLibraryCreationTaskResult result;
            if (++runs > 1) {
                libraryThereAtRunAgain = fs::exists(library);
                result.tracksCreated = 1;
                result.tracksTotal = 1;
                result.stickWritten = true;
                return result;
            }
            // The copy got as far as part of the database, then the stick went.
            fs::create_directories(library / "Database2");
            // The record spells paths natively, as the copy does: on
            // Windows backslashes, while the page shows forward slashes.
            const auto native = [](const fs::path &place) {
                return QDir::toNativeSeparators(QString::fromStdString(seabass::pathToUtf8(place))).toStdString();
            };
            MadeOnTarget file{native(database), false, 100, fs::file_time_type::clock::now(), {}};
            { std::ofstream(database, std::ios::binary) << std::string(60, 'd'); }
            file.doneAt = fs::file_time_type::clock::now();
            result.madeOnStick = {{native(library), true, 0, {}, {}},
                                  {native(library / "Database2"), true, 0, {}, {}},
                                  {native(extra), true, 0, {}, {}}, file};
            QMetaObject::invokeMethod(
                qApp, [root] { seabass::gui::StickEvents::instance().announceStickGone(root); },
                Qt::QueuedConnection);
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
            result.errorMessage = QStringLiteral("could not write the database");
            result.stickWritten = true;
            return result;
        });
        setStick("one");
        EngineLibraryCreatorController controller;
        controller.rerunForTesting().watchForTesting().setCheck(
            [](const std::string &, const std::string &) { return std::vector<std::string>{}; });
        controller.readStick(rekordbox);
        controller.create(rekordbox, 2, QStringLiteral("T"));
        check(waitUntil([&] { return runs == 1 && !controller.busy(); }), what + "the first run ends");
        processFor(100);
        seabass::gui::StickEvents::instance().announceStickBack(root, QStringLiteral("hardware"), QStringLiteral("one"));
        check(waitUntil([&] { return controller.canCarryOn(); }), what + "Carry on is offered");

        if (way.then == Then::AppearedBeforeCarryOn) {
            std::ofstream(library / "notes.txt") << "mine";
        }
        if (way.then == Then::AnotherStick) {
            setStick("two");
        }
        controller.carryOn();
        waitUntil([&] { return !controller.errorMessage().isEmpty() || !controller.carryOnRemoves().isEmpty(); });
        processFor(100);
        if (way.then == Then::AppearedBeforeCarryOn || way.then == Then::AnotherStick) {
            const QString message = controller.errorMessage();
            const bool named = way.then == Then::AnotherStick ? message.contains(QStringLiteral("not the one"))
                                                              : message.contains(QStringLiteral("notes.txt"));
            check(named, what + "the page says why: \"" + message.toStdString() + "\"");
            check(controller.carryOnRemoves().isEmpty() && fs::exists(database) && runs == 1,
                  what + "nothing is listed, nothing removed, nothing runs");
            processFor(300);
            check(fs::exists(database) && runs == 1, what + "still nothing removed");
            controller.rerunForTesting().cancel();
            continue;
        }
        const QStringList removes = controller.carryOnRemoves();
        check(removes.contains(pathOf(database)) && removes.contains(pathOf(library)),
              what + "the list names what goes: " + removes.join(QStringLiteral(", ")).toStdString());
        check(fs::exists(database) && runs == 1, what + "nothing is removed before the OK");
        check(!removes.contains(pathOf(extra)), what + "a folder not there is not listed");
        if (way.then == Then::AppearedBeforeOk) {
            std::ofstream(library / "notes.txt") << "mine";
        }
        if (way.then == Then::FolderBackBeforeOk) {
            fs::create_directory(extra);
        }
        if (way.then == Then::LockedAtOk) {
            // Held in this process: the registry says so itself, the
            // controller only must not go on.
            DirectWriteHold other;
            const QString id = EditSessionRegistry::instance()->libraryIdForPath(rekordbox);
            check(!other.acquire({id}, QStringLiteral("other")).has_value(), what + "another task holds the lock");
            controller.confirmCarryOn();
            processFor(200);
            check(!controller.busy() && runs == 1 && fs::exists(database), what + "refused, nothing removed");
            check(controller.canCarryOn() && !controller.carryOnRemoves().isEmpty(),
                  what + "the offer and the list stay for when the lock is free");
            other.release();
            controller.confirmCarryOn();
            check(waitUntil([&] { return runs > 1 && !controller.busy(); }) && !libraryThereAtRunAgain,
                  what + "once it is free, the OK carries on");
            continue;
        }
        controller.confirmCarryOn();
        if (way.then == Then::AppearedBeforeOk || way.then == Then::FolderBackBeforeOk) {
            const QString named = way.then == Then::AppearedBeforeOk ? QStringLiteral("notes.txt")
                                                                     : QStringLiteral("Extra");
            waitUntil([&] { return controller.errorMessage().contains(named); });
            processFor(200);
            check(controller.errorMessage().contains(named),
                  what + "the page says what is there: \"" + controller.errorMessage().toStdString() + "\"");
            check(fs::exists(database) && fs::exists(library / "Database2") && runs == 1,
                  what + "nothing is removed, nothing runs");
            // The leftovers are still there: another pull and return must
            // not start the create by itself, it offers Carry On again.
            seabass::gui::StickEvents::instance().announceStickGone(root);
            processFor(100);
            seabass::gui::StickEvents::instance().announceStickBack(root, QStringLiteral("hardware"),
                                                                    QStringLiteral("one"));
            check(waitUntil([&] { return controller.canCarryOn(); }) && runs == 1,
                  what + "after a refusal the record is kept: back again, Carry On, no run by itself");
            controller.rerunForTesting().cancel();
            continue;
        }
        check(waitUntil([&] { return runs > 1 && !controller.busy(); }), what + "it runs again");
        check(!libraryThereAtRunAgain && fs::exists(stick / "PIONEER"),
              what + "what the copy left went first, the rest of the stick stayed");
        check(controller.errorMessage().isEmpty() && !controller.canCarryOn() && controller.carryOnRemoves().isEmpty(),
              what + "it ended well, nothing more is offered");
    }
    EngineLibraryCreatorController::setRunForTesting({});
    fs::remove_all(library);
}

// #506: tracks created without an artist, album or key export.pdb could
// not read are counted on the page, with what to do about it.
void unreadNamesSaid(const QString &rekordbox)
{
    EngineLibraryCreatorController::setRunForTesting([](const QString &) {
        seabass::gui::EngineLibraryCreationTaskResult result;
        result.tracksCreated = 3;
        result.tracksTotal = 3;
        result.tracksWithNamesUnread = 2;
        result.stickWritten = true;
        return result;
    });
    setStick("one");
    EngineLibraryCreatorController controller;
    controller.readStick(rekordbox);
    controller.create(rekordbox, 2, QStringLiteral("T"));
    check(waitUntil([&] { return !controller.busy() && !controller.statusMessage().isEmpty(); }), "the run ends");
    const QString said = controller.statusMessage();
    check(said.contains(QStringLiteral("The title, artist, album or key of 2 tracks could not be read from export.pdb, so "
                                       "the new library has those tracks without them. To give them those: export "
                                       "your library from rekordbox again, delete the \"Engine Library\" folder "
                                       "on the stick and create the library again, best before the stick is used "
                                       "on a player: what a player saved in that library goes with the folder.")),
          "unread names said with what to do: \"" + said.toStdString() + "\"");
    EngineLibraryCreatorController::setRunForTesting({});
}

// #508: tracks created without a cover export.pdb could not read are
// counted on the page and in the summary, with what to do about it.
void unreadArtworkSaid(const QString &rekordbox)
{
    for (const int tracks : {1, 3}) {
        EngineLibraryCreatorController::setRunForTesting([tracks](const QString &) {
            seabass::gui::EngineLibraryCreationTaskResult result;
            result.tracksCreated = 3;
            result.tracksTotal = 3;
            result.tracksWithArtworkUnread = tracks;
            result.stickWritten = true;
            return result;
        });
        setStick("one");
        EngineLibraryCreatorController controller;
        controller.readStick(rekordbox);
        controller.create(rekordbox, 2, QStringLiteral("T"));
        check(waitUntil([&] { return !controller.busy() && !controller.statusMessage().isEmpty(); }), "the run ends");
        const QString remedy = QStringLiteral(
            "export your library from rekordbox again, delete the \"Engine Library\" folder on the stick and create "
            "the library again, best before the stick is used on a player: what a player saved in that library goes "
            "with the folder.");
        const QString expected = tracks == 1
            ? QStringLiteral("The cover of 1 track could not be read from export.pdb, so the new library has that "
                             "track without one. To give it one: ")
                + remedy
            : QStringLiteral("The covers of 3 tracks could not be read from export.pdb, so the new library has those "
                             "tracks without them. To give them those: ")
                + remedy;
        const QString said = controller.statusMessage();
        check(said.contains(expected), "unread covers said with what to do: \"" + said.toStdString() + "\"");
        check(!said.contains(QStringLiteral("title, artist")), "and no names said unread");
    }
    EngineLibraryCreatorController::setRunForTesting({});
}

// #508, the review's S4: tracks the new library got without cues or a
// comment export.pdb could not read are said too, with what to do.
void unreadCuesAndCommentSaid(const QString &rekordbox)
{
    const QString remedy = QStringLiteral(
        "export your library from rekordbox again, delete the \"Engine Library\" folder on the stick and create "
        "the library again, best before the stick is used on a player: what a player saved in that library goes "
        "with the folder.");
    for (const int tracks : {1, 3}) {
        EngineLibraryCreatorController::setRunForTesting([tracks](const QString &) {
            seabass::gui::EngineLibraryCreationTaskResult result;
            result.tracksCreated = 3;
            result.tracksTotal = 3;
            result.tracksWithCuesUnread = tracks;
            result.tracksWithCommentUnread = tracks;
            result.stickWritten = true;
            return result;
        });
        setStick("one");
        EngineLibraryCreatorController controller;
        controller.readStick(rekordbox);
        controller.create(rekordbox, 2, QStringLiteral("T"));
        check(waitUntil([&] { return !controller.busy() && !controller.statusMessage().isEmpty(); }), "the run ends");
        const QString cues = tracks == 1
            ? QStringLiteral("The cue points of 1 track could not be read from export.pdb, so the new library has "
                             "that track without them. To give it those: ")
                + remedy
            : QStringLiteral("The cue points of 3 tracks could not be read from export.pdb, so the new library has "
                             "those tracks without them. To give them those: ")
                + remedy;
        const QString comment = tracks == 1
            ? QStringLiteral("The comment of 1 track could not be read from export.pdb, so the new library has that "
                             "track without one. To give it one: ")
                + remedy
            : QStringLiteral("The comments of 3 tracks could not be read from export.pdb, so the new library has "
                             "those tracks without them. To give them those: ")
                + remedy;
        const QString said = controller.statusMessage();
        check(said.contains(cues), "unread cues said with what to do: \"" + said.toStdString() + "\"");
        check(said.contains(comment), "an unread comment said with what to do: \"" + said.toStdString() + "\"");
    }
    EngineLibraryCreatorController::setRunForTesting({});
}

} // namespace

int main(int argc, char **argv)
{
    qputenv("SEABASS_IGNORE_REMOVABLE_MEDIA", "1");
    seabass::tests::assumeNothingElseRunning();
    const fs::path scratch = seabass::testing::scratchRoot() / "seabass_engine_library_creator_controller_test";
    fs::remove_all(scratch);
    seabass::testing::sandboxSeabassHome(scratch / "home");
    seabass::testing::sandboxSettings(scratch / "config");
    QCoreApplication app(argc, argv);

    const fs::path stick = scratch / "STICK";
    fs::create_directories(stick / "PIONEER");
    const QString rekordbox = seabass::gui::pathToQString(stick / "PIONEER");
    const QString id = EditSessionRegistry::instance()->libraryIdForPath(rekordbox);
    check(!id.isEmpty(), "the scratch stick has a library id");

    EngineLibraryCreatorController controller;
    QSignalSpy locked(&controller, &EngineLibraryCreatorController::lockRefused);
    setStick("one");
    controller.readStick(rekordbox);
    setStick("two");
    controller.create(rekordbox, 2, QStringLiteral("T"));
    check(!controller.busy() && !fs::exists(stick / "Engine Library"), "another stick there: refused, nothing written");
    check(controller.errorMessage().contains(QStringLiteral("not the one this page read")) && locked.isEmpty(),
          "said once, on the page: \"" + controller.errorMessage().toStdString() + "\"");
    DirectWriteHold after;
    check(!after.acquire({id}, QStringLiteral("T")).has_value(), "the stick's lock is left free");
    after.release();

    pulledCreateRunsAgain(stick, rekordbox);
    pulledCreateCarriesOn(stick, rekordbox);
    unreadNamesSaid(rekordbox);
    unreadArtworkSaid(rekordbox);
    unreadCuesAndCommentSaid(rekordbox);
    EditSessionRegistry::setStickIdentityProbeForTesting({});

    fs::remove_all(scratch);
    std::cout << "engine_library_creator_controller_test: "
              << (failures > 0 ? std::to_string(failures) + " FAILED" : std::string("all passed")) << "\n";
    return failures > 0 ? 1 : 0;
}
