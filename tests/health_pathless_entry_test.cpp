// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Library Health on OneLibrary rows with no path at all (#417): such a row
// is removed by its id, and only reported as removed when it was. A missing
// file listed under two rows loses both.

#include "onelibrary_rows_fixture.hpp"
#include "engine_change_fixture.hpp"
#include "gui/edit/changes/delete_orphan_change.hpp"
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
#include <set>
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
    const auto stick = seabass::testing::makeEngineChangeStick(seabass::pathFromUtf8(argv[1]), "health_pathless_entry");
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
        " AND (SELECT count(*) FROM content o WHERE o.path = c.path) = 1 ORDER BY content_id LIMIT 4");
    require(own.size() == 4, "the fixture has four rows to work with");
    const std::int64_t pathless = own[0], survivor = own[1], broken = own[2], twice = own[3];
    const auto id = [](std::int64_t n) { return std::to_string(n); };

    // No path at all, alone.
    sql("UPDATE content SET path = '' WHERE content_id = " + id(pathless));
    // No path at all, beside a copy of the track whose file is there.
    std::string survivorPath;
    {
        ol::SqlCipherLibrary lib;
        ol::SqlCipherDb conn(lib, db, /*readOnly=*/true);
        conn.exec(ol::oneLibraryKeyPragma(db));
        ol::SqlCipherStatement statement(conn, "SELECT path FROM content WHERE content_id = " + id(survivor));
        require(statement.step(), "the survivor's row");
        survivorPath = statement.columnText(0);
    }
    seabass::testing::writeSilentWav(seabass::pathFromUtf8(root + survivorPath), 44100, 1);
    for (const char *column : {"title", "artist_id_artist", "length", "fileName"}) {
        sql("UPDATE content SET " + std::string(column) + " = (SELECT " + column + " FROM content WHERE content_id = "
            + id(survivor) + ") WHERE content_id = " + id(broken));
    }
    sql("UPDATE content SET path = '', analysisDataFilePath = '' WHERE content_id = " + id(broken));
    sql("DELETE FROM cue WHERE content_id = " + id(broken));
    // One missing file under two rows.
    const std::int64_t twin = std::stoll(seabass::testing::copyOneLibraryRow(root, id(twice)));

    LibraryConsistencyController health;
    health.scan(stick.pioneerPath(), stick.enginePath(), {});
    require(QTest::qWaitFor([&] { return !health.busy(); }, 120000), "the scan ends");
    QCoreApplication::processEvents();
    require(health.errorMessage().isEmpty(), "the scan reads: " + health.errorMessage().toStdString());

    const auto *model =
        qobject_cast<LibraryConsistencyIssueListModel *>(health.property("issues").value<QAbstractItemModel *>());
    require(model != nullptr, "the issue list");
    const auto issueOf = [&](const std::string &format, const std::string &sourceId) -> std::optional<LibraryConsistencyIssue> {
        for (const auto &issue : model->issues()) {
            for (const auto &track : issue.brokenGroup) {
                if (track.format == format && track.sourceId == sourceId) {
                    return issue;
                }
            }
        }
        return std::nullopt;
    };

    const auto save = [&](std::shared_ptr<seabass::gui::PendingChange> change) {
        return seabass::testing::saveChanges({std::move(change)}, stick.pioneerPath(), {});
    };

    const auto lone = issueOf("onelibrary", id(pathless));
    require(lone && lone->kind == LibraryConsistencyIssue::Kind::Missing, "the row with no path is listed as missing");
    const auto removeLone = std::make_shared<seabass::gui::DeleteOrphanChange>(stick.pioneerPath(), *lone);
    auto result = save(removeLone);
    check(result.error.isEmpty() && !rowThere(pathless),
          "the entry with no path is removed: " + result.error.toStdString());
    check(result.skippedIds.isEmpty(), "and counted as removed");

    result = save(std::make_shared<seabass::gui::DeleteOrphanChange>(stick.pioneerPath(), *lone));
    check(result.error.isEmpty() && result.skippedIds.size() == 1,
          "an entry already gone is skipped, not reported as removed: " + result.error.toStdString());

    const auto pair = issueOf("onelibrary", id(twice));
    require(pair && pair->kind == LibraryConsistencyIssue::Kind::Missing && pair->brokenGroup.size() == 2,
            "the file under two rows is one issue");
    result = save(std::make_shared<seabass::gui::DeleteOrphanChange>(stick.pioneerPath(), *pair));
    check(result.error.isEmpty() && !rowThere(twice) && !rowThere(twin),
          "both rows of the file are removed: " + result.error.toStdString());

    const auto copy = issueOf("onelibrary", id(broken));
    require(copy && copy->kind == LibraryConsistencyIssue::Kind::Repairable,
            "the row with no path beside a good copy is repairable");
    result = save(std::make_shared<seabass::gui::RepairIssueChange>(stick.pioneerPath(), *copy, 1));
    check(result.error.isEmpty() && !rowThere(broken) && rowThere(survivor),
          "the repair removes it and keeps the copy: " + result.error.toStdString());

    if (failed != 0) {
        return EXIT_FAILURE;
    }
    std::cout << "OK\n";
    return EXIT_SUCCESS;
}
