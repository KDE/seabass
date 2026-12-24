// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Library Health on a row whose path cannot be read. Its file may be there:
// the row is not missing, nothing offers to repair it away beside a healthy
// copy, and no file is offered as a moved one, since that file may be the
// row's own.
//
// And (#425): a repair a save left alone is still to be made, so the page
// looks again after that save rather than dropping it from the list. It is
// marked there, and Stage All Safe Repairs leaves it out until it is staged
// on its own.

#include "hang_limit.hpp"
#include "onelibrary_rows_fixture.hpp"
#include "engine_change_fixture.hpp"
#include "gui/edit/edit_session_registry.hpp"
#include "gui/edit/library_edit_session.hpp"
#include "gui/library_consistency_controller.hpp"
#include "infrastructure/paths/track_path_hook.hpp"
#include "leaves_alone_change.hpp"
#include "nothing_else_running.hpp"
#include "progress_wait.hpp"
#include "scratch_path.hpp"

#include <QGuiApplication>
#include <QSignalSpy>
#include <QTest>

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <map>
#include <string>
#include <vector>

using seabass::gui::LibraryConsistencyController;
using seabass::gui::LibraryConsistencyIssueListModel;
namespace ol = seabass::infrastructure::onelibrary;
namespace fs = std::filesystem;

namespace
{

int failed = 0;

void check(bool ok, const std::string &what)
{
    if (!ok) {
        std::cerr << "FAIL: " << what << std::endl;
        ++failed;
    }
}

void require(bool ok, const std::string &what)
{
    if (!ok) {
        std::cerr << "FAIL: " << what << std::endl;
        std::exit(1);
    }
}

}  // namespace

int main(int argc, char **argv)
{
    seabass::tests::assumeNothingElseRunning();
    const fs::path ownHome = seabass::testing::scratchRoot() / "health_unreadable_entry_home";
    fs::remove_all(ownHome);
    seabass::testing::sandboxSeabassHome(ownHome / "home");
    seabass::testing::sandboxSettings(ownHome / "config");
    QGuiApplication app(argc, argv);
    require(argc == 2, "the fixture library is named");
    const auto stick = seabass::testing::makeEngineChangeStick(seabass::pathFromUtf8(argv[1]), "health_unreadable_entry");
    const std::string root = seabass::pathToUtf8(stick.root);
    const std::string db = ol::OneLibraryCueWriter::dbPathFor(seabass::pathToUtf8(stick.pioneer));

    // OneLibrary: a row to be read as a copy of another, and one that stays missing.
    std::vector<std::string> own;
    {
        ol::SqlCipherLibrary lib;
        ol::SqlCipherDb conn(lib, db, /*readOnly=*/true);
        conn.exec(ol::oneLibraryKeyPragma(db));
        ol::SqlCipherStatement statement(conn,
            "SELECT content_id FROM content c WHERE path <> '' AND title <> ''"
            " AND (SELECT count(*) FROM content o WHERE o.title = c.title) = 1"
            " AND (SELECT count(*) FROM content o WHERE o.path = c.path) = 1 ORDER BY content_id LIMIT 3");
        while (statement.step()) {
            own.push_back(std::to_string(statement.columnInt64(0)));
        }
    }
    require(own.size() == 3, "the fixture has three rows to work with");
    const std::string survivor = own[0], unread = own[1], missing = own[2];
    for (const char *column : {"title", "artist_id_artist", "length"}) {
        seabass::testing::execOnOneLibrary(root, "UPDATE content SET " + std::string(column) + " = (SELECT " + column
                                                     + " FROM content WHERE content_id = " + survivor
                                                     + ") WHERE content_id = " + unread);
    }
    seabass::testing::execOnOneLibrary(root, "DELETE FROM cue WHERE content_id = " + unread);

    // Engine: the same pair.
    const auto engineRows = seabass::testing::sqlRows(stick.db,
        "SELECT id FROM Track t WHERE path <> '' AND title <> ''"
        " AND (SELECT count(*) FROM Track o WHERE o.title = t.title) = 1 ORDER BY id LIMIT 2;");
    require(engineRows.size() == 2, "the fixture has two Engine rows to work with");
    const std::string engineSurvivor = engineRows[0][0], engineUnread = engineRows[1][0];
    require(seabass::testing::sqlExec(stick.db,
                "UPDATE Track SET (title, artist) = (SELECT title, artist FROM Track WHERE id = "
                    + engineSurvivor + ") WHERE id = " + engineUnread + ";"
                    // Rows without a length are not taken for copies of each other.
                    "UPDATE Track SET length = 180 WHERE id IN (" + engineSurvivor + ", " + engineUnread + ");"
                    "UPDATE PerformanceData SET (quickCues, loops) = (SELECT quickCues, loops FROM PerformanceData"
                    " WHERE trackId = " + engineSurvivor + ") WHERE trackId = " + engineUnread + ";"),
            "the Engine pair is made");

    LibraryConsistencyController health;
    int scans = 0;
    const auto scan = [&] {
        // The catalog cache dates a list by its database file: move the date
        // so each scan reads the rows again.
        ++scans;
        for (const fs::path &file : {seabass::pathFromUtf8(db), seabass::pathFromUtf8(stick.db)}) {
            fs::last_write_time(file, fs::last_write_time(file) + std::chrono::seconds(scans * 10));
        }
        health.scan(stick.pioneerPath(), stick.enginePath(), {});
        require(QTest::qWaitFor([&] { return !health.busy(); }, seabass::tests::HangLimitMs), "the scan ends");
        QCoreApplication::processEvents();
        require(health.errorMessage().isEmpty(), "the scan reads: " + health.errorMessage().toStdString());
    };
    // "<format>/<row id>" of every row an issue would act on, to its file.
    const auto listed = [&] {
        const auto *model =
            qobject_cast<LibraryConsistencyIssueListModel *>(health.property("issues").value<QAbstractItemModel *>());
        require(model != nullptr, "the issue list");
        std::map<std::string, std::string> rows;
        for (const auto &issue : model->issues()) {
            for (const auto &track : issue.brokenGroup) {
                rows[track.format + "/" + track.sourceId] = track.filePath;
            }
        }
        return rows;
    };

    scan();
    const auto before = listed();
    for (const std::string &row : {"onelibrary/" + survivor, "onelibrary/" + unread, "onelibrary/" + missing,
                                   "engine/" + engineSurvivor, "engine/" + engineUnread}) {
        require(before.count(row) == 1, "listed as missing before its file is made: " + row);
    }
    for (const std::string &row : {"onelibrary/" + survivor, "onelibrary/" + unread, "engine/" + engineSurvivor,
                                   "engine/" + engineUnread}) {
        seabass::testing::writeSilentWav(seabass::pathFromUtf8(before.at(row)), 44100, 1);
    }
    // A file no library names, called like the missing track's.
    seabass::testing::writeSilentWav(
        stick.root / "Contents" / "Elsewhere" / seabass::pathFromUtf8(before.at("onelibrary/" + missing)).filename(),
        44100, 1);

    // Every path read: the file is offered as the moved one.
    scan();
    require(health.property("movedFileCount").toInt() > 0, "with every path read, the moved file is offered");

    seabass::infrastructure::pathUnreadableForTesting = [&](std::string_view format, std::string_view sourceId) {
        return (format == "onelibrary" && sourceId == unread) || (format == "engine" && sourceId == engineUnread);
    };
    scan();
    const auto after = listed();
    check(after.count("onelibrary/" + unread) == 0, "the OneLibrary row with an unreadable path is not listed");
    check(after.count("engine/" + engineUnread) == 0, "the Engine row with an unreadable path is not listed");
    const QStringList unchecked = health.property("unreadEntries").toStringList();
    const QString said = unchecked.join(QLatin1Char('\n'));
    check(unchecked.size() == 2 && said.contains(QStringLiteral("could not be read"))
              && said.contains(QStringLiteral("in the OneLibrary library"))
              && said.contains(QStringLiteral("in the Engine DJ library"))
              && said.contains(QStringLiteral("add it again in rekordbox"))
              && said.contains(QStringLiteral("add it again in Engine DJ Desktop")),
          "both rows are named, with what to do: " + said.toStdString());
    check(health.property("movedFileCount").toInt() == 0, "no moved file is offered while a path is unread");
    const QString why = health.property("movedFilesError").toString();
    check(why.contains(QStringLiteral("could not be read")) && why.contains(QStringLiteral("No moved files")),
          "and the page says why: " + why.toStdString());

    seabass::infrastructure::pathUnreadableForTesting = nullptr;
    scan();
    check(health.property("unreadEntries").toStringList().isEmpty() && health.property("movedFileCount").toInt() > 0,
          "a new scan starts over");

    // The same for stray cues: a track whose cues the save left alone still
    // has them.
    {
        using seabass::gui::EditSessionRegistry;
        using seabass::gui::LibraryEditSession;
        const auto *cues = qobject_cast<QAbstractItemModel *>(health.property("junkCues").value<seabass::gui::JunkCueIssueListModel *>());
        require(cues != nullptr && cues->rowCount() > 0, "the fixture has stray cues");
        const int all = cues->rowCount();
        auto *registry = EditSessionRegistry::instance();
        LibraryEditSession *session = registry->sessionFor(registry->libraryIdForPath(stick.pioneerPath()));
        require(session != nullptr, "the stick's edit session");
        health.removeJunkCue(0);
        require(session->pendingCount() == 1, "it is staged: " + health.errorMessage().toStdString());
        require(seabass::tests::leaveAllStagedAlone(*session), "the stand-in takes its place");
        QSignalSpy finished(session, &LibraryEditSession::saveFinished);
        session->save();
        require(seabass::tests::waitFor(session, &LibraryEditSession::saveFinished, [&] { return !finished.isEmpty(); }),
                "the save ends");
        require(QTest::qWaitFor([&] { return !health.busy(); }, seabass::tests::HangLimitMs), "the page is done");
        check(cues->rowCount() == all, "stray cues left alone are still listed after the save: "
                  + std::to_string(cues->rowCount()) + " of " + std::to_string(all));
        registry->discardAll();
    }

    // A repair the save left alone: listed again after it.
    {
        using seabass::gui::EditSessionRegistry;
        using seabass::gui::LibraryEditSession;
        const auto *model =
            qobject_cast<LibraryConsistencyIssueListModel *>(health.property("issues").value<QAbstractItemModel *>());
        require(model != nullptr, "the issue list");
        int index = -1;
        std::string row;
        for (std::size_t i = 0; i < model->issues().size() && index < 0; ++i) {
            const auto &issue = model->issues()[i];
            if (issue.kind == seabass::domain::LibraryConsistencyIssue::Kind::Missing && !issue.brokenGroup.empty()
                && issue.brokenGroup.front().format == "onelibrary") {
                index = static_cast<int>(i);
                row = "onelibrary/" + issue.brokenGroup.front().sourceId;
            }
        }
        require(index >= 0, "the fixture has a OneLibrary row whose file is missing");
        auto *registry = EditSessionRegistry::instance();
        LibraryEditSession *session = registry->sessionFor(registry->libraryIdForPath(stick.pioneerPath()));
        require(session != nullptr, "the stick's edit session");
        health.deleteOrphan(index);
        require(session->pendingCount() == 1, "it is staged: " + health.errorMessage().toStdString());
        require(seabass::tests::leaveAllStagedAlone(*session), "the stand-in takes its place");
        QSignalSpy finished(session, &LibraryEditSession::saveFinished);
        session->save();
        require(seabass::tests::waitFor(session, &LibraryEditSession::saveFinished, [&] { return !finished.isEmpty(); }),
                "the save ends");
        const QVariantMap summary = finished.takeFirst().at(0).toMap();
        require(summary.value(QStringLiteral("error")).toString().isEmpty()
                    && summary.value(QStringLiteral("leftAlone")).toInt() == 1,
                "the save leaves it alone: " + summary.value(QStringLiteral("error")).toString().toStdString());
        require(QTest::qWaitFor([&] { return !health.busy(); }, seabass::tests::HangLimitMs), "the page is done");
        check(listed().count(row) == 1, "a repair left alone is still listed after the save");

        // And marked, whatever its place in the list now, until it is
        // staged again.
        const auto markedAt = [&] {
            std::vector<int> marked;
            for (int i = 0; i < model->count(); ++i) {
                if (model->changedSinceChosen(i)) {
                    marked.push_back(i);
                }
            }
            return marked;
        };
        const std::vector<int> marked = markedAt();
        check(marked.size() == 1, "one row is marked as changed since it was chosen: " + std::to_string(marked.size()));
        if (!marked.empty()) {
            const auto &issue = model->issues()[static_cast<std::size_t>(marked.front())];
            check(!issue.brokenGroup.empty() && "onelibrary/" + issue.brokenGroup.front().sourceId == row,
                  "it is the one left alone");
            check(model->data(model->index(marked.front()), LibraryConsistencyIssueListModel::ChangedSinceChosenRole).toBool(),
                  "and the page is told");
            health.deleteOrphan(marked.front());
            check(session->pendingCount() == 1 && markedAt().empty(), "staged again, its mark goes");
        }
        registry->discardAll();
        check(markedAt().empty(), "and stays away when that is discarded");
    }

    // Stage All Safe Repairs leaves a marked one to be staged on its own.
    {
        using seabass::gui::EditSessionRegistry;
        using seabass::gui::LibraryEditSession;
        using Kind = seabass::domain::LibraryConsistencyIssue::Kind;
        // The copies' files go: each has a healthy one beside it.
        fs::remove(seabass::pathFromUtf8(before.at("onelibrary/" + unread)));
        fs::remove(seabass::pathFromUtf8(before.at("engine/" + engineUnread)));
        scan();
        const auto *model =
            qobject_cast<LibraryConsistencyIssueListModel *>(health.property("issues").value<QAbstractItemModel *>());
        require(model != nullptr, "the issue list");
        const auto repairable = [&] {
            std::vector<int> rows;
            for (int i = 0; i < model->count(); ++i) {
                if (model->issues()[static_cast<std::size_t>(i)].kind == Kind::Repairable) {
                    rows.push_back(i);
                }
            }
            return rows;
        };
        const int all = static_cast<int>(repairable().size());
        require(all >= 2, "two safe repairs at least: " + std::to_string(all));
        check(health.unstagedRepairableCount() == all && health.changedRepairableCount() == 0, "all of them to stage");

        auto *registry = EditSessionRegistry::instance();
        LibraryEditSession *session = registry->sessionFor(registry->libraryIdForPath(stick.pioneerPath()));
        health.repairOne(repairable().front());
        require(session->pendingCount() == 1, "one is staged: " + health.errorMessage().toStdString());
        require(seabass::tests::leaveAllStagedAlone(*session), "the stand-in takes its place");
        QSignalSpy finished(session, &LibraryEditSession::saveFinished);
        session->save();
        require(seabass::tests::waitFor(session, &LibraryEditSession::saveFinished, [&] { return !finished.isEmpty(); }),
                "the save ends");
        require(QTest::qWaitFor([&] { return !health.busy(); }, seabass::tests::HangLimitMs), "the page is done");
        require(static_cast<int>(repairable().size()) == all, "all are listed again");
        check(health.changedRepairableCount() == 1 && health.unstagedRepairableCount() == all - 1,
              "one is marked, and not counted among those to stage: "
                  + std::to_string(health.changedRepairableCount()) + ", " + std::to_string(health.unstagedRepairableCount()));

        // Undo Last Save goes back to just before the save, when the change
        // was there already. Told as an undo tells it: this save wrote nothing.
        emit session->changeApplied(QStringLiteral("undo:last-save"));
        require(QTest::qWaitFor([&] { return !health.busy(); }, seabass::tests::HangLimitMs), "the page is done");
        check(static_cast<int>(repairable().size()) == all && health.changedRepairableCount() == 1,
              "an undo leaves the mark: " + std::to_string(health.changedRepairableCount()));

        // Nor does a discard take it.
        health.repairAll();
        check(health.unstagedRepairableCount() == 0, "the others are staged: " + std::to_string(session->pendingCount()));
        session->discard();
        check(health.changedRepairableCount() == 1 && health.unstagedRepairableCount() == all - 1,
              "a discard leaves the mark: " + std::to_string(health.changedRepairableCount()) + ", "
                  + std::to_string(health.unstagedRepairableCount()));

        health.repairAll();
        int left = -1;
        int staged = 0;
        for (const int i : repairable()) {
            if (model->data(model->index(i), LibraryConsistencyIssueListModel::StagedRole).toBool()) {
                ++staged;
            } else {
                left = i;
            }
        }
        check(staged == all - 1 && left >= 0 && model->changedSinceChosen(left),
              "Stage All leaves the marked one out: " + std::to_string(staged) + " staged, "
                  + health.errorMessage().toStdString());
        check(health.statusMessage().endsWith(QStringLiteral(
                  " 1 changed on the stick since you chose it. Look at it, then stage it on its own.")),
              "and says so: " + health.statusMessage().toStdString());
        if (left >= 0) {
            health.repairOne(left);
            check(model->data(model->index(left), LibraryConsistencyIssueListModel::StagedRole).toBool()
                      && health.changedRepairableCount() == 0,
                  "staged on its own, it goes");
        }
        registry->discardAll();
        check(health.unstagedRepairableCount() == all && health.changedRepairableCount() == 0,
              "discarded, all are there to stage again");
    }
    if (failed != 0) {
        return EXIT_FAILURE;
    }
    std::cout << "OK\n";
    return EXIT_SUCCESS;
}
