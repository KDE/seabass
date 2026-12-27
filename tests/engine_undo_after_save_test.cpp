// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Undo Last Save after a save to Engine, with nothing else writing: it is
// not to refuse. m.db in a rollback journal mode is compared by its first
// page and its time, so a time that moves by itself after the save would
// read as another program's write (#491, #492).
//
// 1. A hot cue saved, then undone at once. Four times, the save half a
//    second later each time: wherever it falls in a stick's two-second step.
// 2. The same, undone ten seconds later.
// 3. Only with SEABASS_TEST_REATTACH naming a folder, by hand: the save,
//    then a file "ready" there. The disk of the stick is taken away and
//    attached again, a file "go" made there, and it is undone.
// 4. The time of m.db moves by three seconds as the save closes what it
//    wrote it with, as Windows does it on FAT: undone all the same (#521).
// Each in both of SQLite's ways to keep a journal, rollback and WAL.
//
// usage: engine_undo_after_save_test [folder for the sticks]
// The folder is the scratch one if not given; it may be on a FAT32 or
// exFAT disk, where times go in steps.

#include <QCoreApplication>
#include <QSignalSpy>
#include <QString>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <thread>

#include <djinterop/djinterop.hpp>
#include <sqlite3.h>

#include "gui/edit/changes/add_cue_change.hpp"
#include "gui/edit/edit_session_registry.hpp"
#include "gui/edit/library_edit_session.hpp"
#include "gui/qt_path.hpp"
#include "infrastructure/local/file_library_edit_lock_store.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "nothing_else_running.hpp"
#include "progress_wait.hpp"
#include "scratch_path.hpp"

using namespace seabass;
using namespace seabass::gui;
namespace fs = std::filesystem;

namespace
{

int failures = 0;

void check(bool ok, const std::string &what)
{
    if (!ok) {
        ++failures;
        std::cerr << "FAILED: " << what << "\n";
    }
}

// The first column of the first row of `sql`, as bytes.
std::string ask(const fs::path &mdb, const std::string &sql)
{
    sqlite3 *db = nullptr;
    sqlite3_open_v2(pathToUtf8(mdb).c_str(), &db, SQLITE_OPEN_READWRITE, nullptr);
    sqlite3_stmt *stmt = nullptr;
    std::string out;
    if (sqlite3_prepare_v2(db, sql.c_str(), -1, &stmt, nullptr) == SQLITE_OK && sqlite3_step(stmt) == SQLITE_ROW) {
        const void *bytes = sqlite3_column_blob(stmt, 0);
        out.assign(static_cast<const char *>(bytes), static_cast<std::size_t>(sqlite3_column_bytes(stmt, 0)));
    } else {
        out = std::string("(not asked: ") + sqlite3_errmsg(db) + ")";
    }
    sqlite3_finalize(stmt);
    sqlite3_close(db);
    return out;
}

long long msAfter(fs::file_time_type later, fs::file_time_type earlier)
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(later - earlier).count();
}

QVariantMap finishOne(QSignalSpy &finished)
{
    if (finished.isEmpty() && !finished.wait(seabass::tests::HangLimitMs)) {
        return {{QStringLiteral("error"), QStringLiteral("(not finished)")}};
    }
    return finished.takeFirst().at(0).toMap();
}

// Moves the time of m.db as it goes, like the last connection to it.
struct TimeMovesAtClose
{
    fs::path mdb;
    ~TimeMovesAtClose()
    {
        std::error_code ec;
        fs::last_write_time(mdb, fs::last_write_time(mdb, ec) + std::chrono::seconds(3), ec);
        ++closed;
    }
    static inline int closed = 0;
};

class AddCueThenTimeMoves : public AddCueChange
{
public:
    using AddCueChange::AddCueChange;
    ChangeOutcome apply(SaveContext &ctx) override
    {
        const fs::path mdb = pathFromQString(targetPaths().constFirst()) / "Database2" / "m.db";
        const auto make = [&] { return std::unique_ptr<TimeMovesAtClose>(new TimeMovesAtClose{mdb}); };
        if (wholeSave) {
            (void)ctx.sharedForWholeSave<TimeMovesAtClose>("test:time moves", make);
        } else {
            (void)ctx.shared<TimeMovesAtClose>("test:time moves", make);
        }
        return AddCueChange::apply(ctx);
    }
    bool wholeSave = false;
};

}  // namespace

int main(int argc, char **argv)
{
    seabass::tests::assumeNothingElseRunning();
    qputenv("SEABASS_IGNORE_REMOVABLE_MEDIA", "1");
    const fs::path scratch = seabass::testing::scratchRoot() / "engine_undo_after_save_test";
    std::error_code ec;
    fs::remove_all(scratch, ec);
    fs::create_directories(scratch);
    const fs::path sticks = (argc > 1 ? pathFromUtf8(argv[1]) : scratch) / "engine-undo-sticks";
    fs::remove_all(sticks, ec);
    seabass::testing::sandboxSeabassHome(scratch / "home");
    seabass::testing::sandboxSettings(scratch / "config");
    QCoreApplication app(argc, argv);
    EditSessionRegistry::setStickIdentityProbeForTesting(
        [](const QString &) { return EditSessionRegistry::ProbedIdentity{QStringLiteral("uuid-engine-undo"), true}; });
    EditSessionRegistry registry(std::make_unique<infrastructure::local::FileLibraryEditLockStore>(scratch / "locks"));

    // Saves a hot cue to a new Engine library, runs `between`, and undoes it.
    const auto saveAndUndo = [&]<class Change = AddCueChange>(const std::string &name, const std::string &mode, const auto &between,
                                                              const std::function<void(Change &)> &prepare = nullptr) {
        const fs::path root = sticks / (name + "-" + mode);
        const fs::path library = root / "Engine Library";
        fs::create_directories(root);
        std::int64_t id = 0;
        {
            auto db = djinterop::engine::create_database(pathToUtf8(library));
            djinterop::track_snapshot s;
            s.title = "Track";
            s.relative_path = "../Contents/track.flac";
            s.sample_rate = 44100.0;
            s.sample_count = 44100ull * 60;
            s.hot_cues.assign(8, std::nullopt);
            s.hot_cues[0] = djinterop::hot_cue{"One", 44100.0, djinterop::engine::standard_pad_colors::pad_1};
            id = db.create_track(s).id();
        }
        const fs::path mdb = library / "Database2" / "m.db";
        const std::string what = name + ", " + mode;
        check(ask(mdb, "PRAGMA journal_mode = " + mode + ";") == mode, what + ": m.db is in that mode");
        const std::string cues = "SELECT quickCues FROM PerformanceData WHERE trackId = " + std::to_string(id) + ";";
        const std::string before = ask(mdb, cues);

        const QString libraryId = QString::fromStdString("lib-engine-undo-" + name + "-" + mode);
        LibraryEditSession *session = registry.openSession(libraryId, QStringLiteral("EU"), QString(), pathToQString(library));
        QSignalSpy finished(session, &LibraryEditSession::saveFinished);
        auto change = std::make_unique<Change>(QStringLiteral("engine"), pathToQString(library), QString::number(id), 3000.0,
                                               QStringLiteral("hot"), 2, QStringLiteral("#00FF00"), QStringLiteral("Two"), false, 0.0,
                                               QStringLiteral("Track"));
        if (prepare) {
            prepare(*change);
        }
        check(session->stage(std::move(change)), what + ": staged");
        session->save();
        const QString saved = finishOne(finished).value("error").toString();
        const fs::file_time_type atSave = fs::last_write_time(mdb);
        check(saved.isEmpty() && session->canUndo(), what + ": saved, Undo offered: " + saved.toStdString());
        between(session);
        const fs::file_time_type atUndo = fs::last_write_time(mdb);
        // Not asked before: opening it here could be what moves its time.
        session->undoLastSave();
        const QVariantMap undone = finishOne(finished);
        const std::string error = undone.value("error").toString().toStdString();
        const std::string question = undone.value("undoQuestion").toString().toStdString();
        check(error.empty() && question.empty(), what + ": undone, not refused and not asked: " + error + question);
        check(ask(mdb, cues) == before, what + ": the cues are as before the save");
        std::cout << what << ": m.db's time moved " << msAfter(atUndo, atSave) << " ms between the save and Undo, "
                  << (error.empty() && question.empty() ? "undone" : "NOT undone") << std::endl;
        registry.discardAll();
    };

    for (const std::string mode : {"delete", "wal"}) {
        for (int i = 0; i < 4; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(500));
            saveAndUndo("case 1 at once " + std::to_string(i + 1), mode, [](LibraryEditSession *) {});
        }
        saveAndUndo("case 2 ten seconds later", mode,
                    [](LibraryEditSession *) { std::this_thread::sleep_for(std::chrono::seconds(10)); });
        for (const bool wholeSave : {false, true}) {
            const int before = TimeMovesAtClose::closed;
            saveAndUndo(wholeSave ? "case 4 closed with the save" : "case 4 closed with the change", mode, [](LibraryEditSession *) {},
                        std::function<void(AddCueThenTimeMoves &)>([&](AddCueThenTimeMoves &change) { change.wholeSave = wholeSave; }));
            check(TimeMovesAtClose::closed == before + 1, "case 4: the time was moved once");
        }
    }
    if (const QString by = qEnvironmentVariable("SEABASS_TEST_REATTACH"); !by.isEmpty()) {
        const fs::path hand = pathFromQString(by);
        for (const std::string mode : {"delete", "wal"}) {
            saveAndUndo("case 3 attached again", mode, [&](LibraryEditSession *session) {
                fs::remove(hand / "go", ec);
                std::ofstream(hand / "ready") << mode;
                while (!fs::exists(hand / "go", ec)) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(200));
                }
                fs::remove(hand / "ready", ec);
                session->setStickPresent(false, QStringLiteral("hardware"));
                session->setStickPresent(true, QStringLiteral("hardware"));
            });
        }
    }

    fs::remove_all(sticks, ec);
    if (failures > 0) {
        std::cerr << "engine_undo_after_save_test: " << failures << " FAILED\n";
        return 1;
    }
    fs::remove_all(scratch, ec);
    std::cout << "engine_undo_after_save_test: all passed\n";
    return 0;
}
