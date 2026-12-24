// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Library Health with several healthy copies of a missing file (#449):
// Repair All takes one only when it alone has the file's name and size,
// leaves the rest for the person, says how many, and a copy chosen by hand
// is the one the repair keeps.

#include "onelibrary_rows_fixture.hpp"
#include "engine_change_fixture.hpp"
#include "gui/edit/changes/repair_issue_change.hpp"
#include "gui/library_consistency_controller.hpp"
#include "nothing_else_running.hpp"

#include <QGuiApplication>
#include <QTest>

#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <vector>

using seabass::domain::LibraryConsistencyIssue;
using seabass::gui::LibraryConsistencyController;
using seabass::gui::LibraryConsistencyIssueListModel;
namespace ol = seabass::infrastructure::onelibrary;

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
    QGuiApplication app(argc, argv);
    require(argc == 2, "the fixture library is named");
    const auto stick = seabass::testing::makeEngineChangeStick(seabass::pathFromUtf8(argv[1]), "health_choose_copy");
    const std::string root = seabass::pathToUtf8(stick.root);
    const std::string db = ol::OneLibraryCueWriter::dbPathFor(seabass::pathToUtf8(stick.pioneer));

    const auto numbers = [&](const std::string &sql) {
        ol::SqlCipherLibrary lib;
        ol::SqlCipherDb conn(lib, db, /*readOnly=*/true);
        conn.exec(ol::oneLibraryKeyPragma(db));
        ol::SqlCipherStatement statement(conn, sql);
        std::vector<std::int64_t> out;
        while (statement.step()) {
            out.push_back(statement.columnInt64(0));
        }
        return out;
    };
    const auto sql = [&](const std::string &statement) { seabass::testing::execOnOneLibrary(root, statement); };
    const auto rowThere = [&](std::int64_t id) {
        return numbers("SELECT count(*) FROM content WHERE content_id = " + std::to_string(id)).front() == 1;
    };

    // Rows whose title and file name no other row has, so each is its own.
    const std::vector<std::int64_t> own = numbers(
        "SELECT content_id FROM content c WHERE path <> '' AND title <> ''"
        " AND (SELECT count(*) FROM content o WHERE o.title = c.title) = 1"
        " AND (SELECT count(*) FROM content o WHERE o.fileName = c.fileName) = 1"
        " AND (SELECT count(*) FROM content o WHERE o.path = c.path) = 1 ORDER BY content_id LIMIT 6");
    require(own.size() == 6, "the fixture has six rows to work with");
    const auto id = [](std::int64_t n) { return std::to_string(n); };
    // The missing rows come last, so the first copy is never the right one
    // by its place in the list.
    const std::int64_t other = own[0], named = own[1], first = own[2], second = own[3];
    const std::int64_t gone = own[4], unsure = own[5];

    const auto put = [&](std::int64_t row, const std::string &folder, const std::string &name, bool onDisk) {
        const std::string path = "/Contents/" + folder + "/" + name;
        sql("UPDATE content SET path = '" + path + "', fileName = '" + name
            + "', fileSize = 5000, analysisDataFilePath = '' WHERE content_id = " + id(row));
        sql("DELETE FROM cue WHERE content_id = " + id(row));
        if (onDisk) {
            const auto file = seabass::pathFromUtf8(root + path);
            std::filesystem::create_directories(file.parent_path());
            seabass::testing::writeSilentWav(file, 44100, 1);
        }
    };
    const auto sameTrack = [&](std::int64_t row, std::int64_t as) {
        for (const char *column : {"title", "artist_id_artist", "length"}) {
            sql("UPDATE content SET " + std::string(column) + " = (SELECT " + column + " FROM content WHERE content_id = "
                + id(as) + ") WHERE content_id = " + id(row));
        }
    };
    sameTrack(other, gone);
    sameTrack(named, gone);
    put(other, "a-449", "other-449.wav", true);
    put(named, "b-449", "lost-449.wav", true);
    put(gone, "gone-449", "lost-449.wav", false);
    sameTrack(first, unsure);
    sameTrack(second, unsure);
    put(first, "c-449", "one-449.wav", true);
    put(second, "d-449", "two-449.wav", true);
    put(unsure, "gone-449", "three-449.wav", false);
    sql("DELETE FROM playlist_content WHERE content_id IN (" + id(first) + ", " + id(second) + ", " + id(unsure)
        + ")");
    sql("INSERT INTO playlist_content (playlist_id, content_id, sequenceNo)"
        " SELECT playlist_id, " + id(unsure) + ", 9000 FROM playlist ORDER BY playlist_id LIMIT 1");

    LibraryConsistencyController health;
    const auto scan = [&] {
        health.scan(stick.pioneerPath(), stick.enginePath(), {});
        require(QTest::qWaitFor([&] { return !health.busy(); }, 120000), "the scan ends");
        QCoreApplication::processEvents();
        require(health.errorMessage().isEmpty(), "the scan reads: " + health.errorMessage().toStdString());
    };
    scan();

    auto *model =
        qobject_cast<LibraryConsistencyIssueListModel *>(health.property("issues").value<QAbstractItemModel *>());
    require(model != nullptr, "the issue list");
    const auto rowOf = [&](std::int64_t content) {
        for (std::size_t i = 0; i < model->issues().size(); ++i) {
            for (const auto &track : model->issues()[i].brokenGroup) {
                if (track.format == "onelibrary" && track.sourceId == id(content)) {
                    return static_cast<int>(i);
                }
            }
        }
        return -1;
    };
    const auto issueAt = [&](int row) { return model->issues().at(static_cast<std::size_t>(row)); };
    const auto staged = [&](int row) {
        return model->data(model->index(row), LibraryConsistencyIssueListModel::StagedRole).toBool();
    };

    const int plain = rowOf(gone), open = rowOf(unsure);
    require(plain >= 0 && open >= 0, "both missing files are listed");
    check(issueAt(plain).kind == LibraryConsistencyIssue::Kind::Repairable && issueAt(plain).survivor
              && issueAt(plain).survivor->sourceId == id(named),
          "the copy with the name and size is the one taken");
    check(issueAt(open).kind == LibraryConsistencyIssue::Kind::ChooseCopy, "two other names: the person chooses");
    check(health.chooseCount() == 1, "one row to choose for, got " + std::to_string(health.chooseCount()));

    health.repairAll();
    require(health.errorMessage().isEmpty(), "Repair All stages: " + health.errorMessage().toStdString());
    check(staged(plain) && !staged(open), "Repair All leaves the row with no clear copy");
    check(health.statusMessage().contains(QStringLiteral("I left 1 row for you")),
          "and says so: " + health.statusMessage().toStdString());
    health.repairOne(open);
    check(!staged(open), "nor can it be repaired before a copy is chosen");

    const auto copies = issueAt(open).copies;
    require(copies.size() == 2, "both copies are offered");
    const int chosen = copies[0].front().sourceId == id(second) ? 0 : 1;
    health.chooseCopy(open, chosen);
    check(issueAt(open).kind == LibraryConsistencyIssue::Kind::Repairable && issueAt(open).survivor
              && issueAt(open).survivor->sourceId == id(second),
          "the chosen copy is the one to keep");
    check(health.chooseCount() == 0, "nothing left to choose");
    health.repairOne(open);
    require(staged(open), "the chosen repair is staged: " + health.errorMessage().toStdString());
    health.chooseCopy(open, 1 - chosen);
    check(issueAt(open).survivor->sourceId == id(second), "a staged repair's copy does not change under it");

    scan();
    const int again = rowOf(unsure);
    require(again >= 0, "still listed after a rescan");
    check(staged(again) && issueAt(again).survivor && issueAt(again).survivor->sourceId == id(second),
          "the staged choice is shown again after a rescan");

    const auto result = seabass::testing::saveChanges(
        {std::make_shared<seabass::gui::RepairIssueChange>(stick.pioneerPath(), issueAt(again), 1)},
        stick.pioneerPath(), {});
    require(result.error.isEmpty(), "the repair saves: " + result.error.toStdString());
    check(!rowThere(unsure) && rowThere(first) && rowThere(second), "only the missing row goes");
    check(!numbers("SELECT playlist_id FROM playlist_content WHERE content_id = " + id(second)).empty()
              && numbers("SELECT playlist_id FROM playlist_content WHERE content_id = " + id(first)).empty(),
          "the chosen copy takes the playlist place");

    if (failed != 0) {
        return EXIT_FAILURE;
    }
    std::cout << "OK\n";
    return EXIT_SUCCESS;
}
