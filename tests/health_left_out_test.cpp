// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Library Health calls a track missing, and offers to delete its OneLibrary
// row, only when its file surely is not there (#477). A file that cannot be
// read, one a Mac cannot open or tell from another by name, and a missing one
// whose only copy is such a file are left out and named with the reason.
// At the end, playlists in Engine whose songs do not read (#643).

// First: sqlite3.h would replace constants of sqlcipher_dyn.hpp.
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "infrastructure/onelibrary/onelibrary_key.hpp"
#include "infrastructure/onelibrary/sqlcipher_dyn.hpp"

#include "engine_change_fixture.hpp"
#include "gui/library_consistency_controller.hpp"
#include "infrastructure/fs_remove.hpp"
#include "infrastructure/paths/twin_names.hpp"
#include "unread_engine_playlists_fixture.hpp"

#include <QAbstractItemModel>
#include <QGuiApplication>
#include <QTest>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

using seabass::gui::LibraryConsistencyController;
using seabass::gui::LibraryConsistencyIssueListModel;
using seabass::infrastructure::doubtAboutNameForTesting;
using seabass::infrastructure::NameTrouble;
namespace fs = std::filesystem;

namespace
{

int failed = 0;

void check(bool ok, const std::string &what)
{
    std::cout << (ok ? "ok: " : "FAILED: ") << what << std::endl;
    failed += ok ? 0 : 1;
}

void require(bool ok, const std::string &what)
{
    if (!ok) {
        std::cerr << "FAIL: " << what << std::endl;
        std::exit(1);
    }
}

// Two of the stick's OneLibrary rows become copies of one song, each with a
// file name of its own: the fixture has no such pair.
void makeTwoCopies(const std::string &pioneer)
{
    namespace ol = seabass::infrastructure::onelibrary;
    const ol::SqlCipherLibrary lib;
    ol::SqlCipherDb db(lib, ol::OneLibraryCueWriter::dbPathFor(pioneer), /*readOnly=*/false);
    db.exec("PRAGMA key = '" + ol::deriveOneLibraryKey() + "';");
    std::vector<std::string> ids;
    {
        ol::SqlCipherStatement rows(db, "SELECT content_id FROM content WHERE title <> '' AND length > 0 ORDER BY content_id LIMIT 2");
        while (rows.step()) {
            ids.push_back(std::to_string(rows.columnInt64(0)));
        }
    }
    require(ids.size() == 2, "the fixture has two OneLibrary rows");
    for (const char *column : {"title", "artist_id_artist", "length"}) {
        db.exec("UPDATE content SET " + std::string(column) + " = (SELECT " + column + " FROM content WHERE content_id = " + ids[0]
                + ") WHERE content_id = " + ids[1]);
    }
    for (std::size_t i = 0; i < 2; ++i) {
        const std::string name = "copy-" + std::to_string(i) + "-477.mp3";
        db.exec("UPDATE content SET path = '/Contents/" + name + "', fileName = '" + name + "' WHERE content_id = " + ids[i]);
    }
}

}  // namespace

int main(int argc, char **argv)
{
    QGuiApplication app(argc, argv);
    require(argc == 2, "the fixture library is named");
    const auto stick = seabass::testing::makeEngineChangeStick(seabass::pathFromUtf8(argv[1]), "health_left_out");
    makeTwoCopies(seabass::pathToUtf8(stick.pioneer));

    LibraryConsistencyController health;
    const auto rows = [&] { return health.property("issues").value<QAbstractItemModel *>(); };
    // The paths of row `i`'s tracks, and whether the page can delete it.
    const auto pathsOf = [&](int i) {
        QStringList paths;
        for (const auto &track : rows()->index(i, 0).data(LibraryConsistencyIssueListModel::BrokenTracksRole).toList()) {
            paths << track.toMap().value(QStringLiteral("filePath")).toString();
        }
        return paths;
    };
    const auto rowOf = [&](const QString &path) {
        for (int i = 0; i < rows()->rowCount(); ++i) {
            if (pathsOf(i).contains(path)) {
                return i;
            }
        }
        return -1;
    };
    const auto scan = [&] {
        health.scan(stick.pioneerPath(), {}, {});
        require(QTest::qWaitFor([&] { return !health.busy(); }, 120000), "the scan ends");
        QCoreApplication::processEvents();
        require(health.errorMessage().isEmpty(), "the scan reads: " + health.errorMessage().toStdString());
    };

    // The fixture has no music: every track is missing, as it should be.
    scan();
    const int before = rows()->rowCount();
    check(before > 2 && health.leftOut().isEmpty() && health.leftOutText().isEmpty(), "a file that is not there is missing");
    QString lone;    // the only track of its row
    QStringList two;  // two copies of one song, both missing
    for (int i = 0; i < before; ++i) {
        const QStringList paths = pathsOf(i);
        if (paths.size() == 1 && lone.isEmpty() && !paths.front().isEmpty()) {
            lone = paths.front();
        } else if (paths.size() == 2 && paths[0].contains(QStringLiteral("-477.mp3")) && paths[1].contains(QStringLiteral("-477.mp3"))) {
            two = paths;
        }
    }
    require(!lone.isEmpty() && two.size() == 2, "a track alone, and two copies of one song in one row");

    const auto leftOut = [&](const QString &path, const QString &why, const std::string &what) {
        const QStringList named = health.leftOut();
        check(rowOf(path) < 0, what + ": not listed as missing");
        check(named.filter(path + QStringLiteral(": ")).filter(why).size() == 1,
              what + ": named, with why: " + named.join(QStringLiteral("; ")).toStdString());
    };

    const fs::path file = seabass::pathFromUtf8(lone.toStdString());
    fs::create_directories(file.parent_path());
#if !defined(_WIN32)
    // A link to itself: the system answers with an error, not "not there".
    fs::create_symlink(file, file);
    scan();
    leftOut(lone, QStringLiteral("could not be read ("), "a file that cannot be read");
    check(health.leftOutText().startsWith(QStringLiteral("One track is left out of this check"))
              && health.leftOutText().endsWith(QStringLiteral("Check the stick, then scan again.")),
          "one, and what to do: " + health.leftOutText().toStdString());
    fs::remove(file);
#endif

    for (const NameTrouble trouble : {NameTrouble::Unopenable, NameTrouble::Twins}) {
        const bool twins = trouble == NameTrouble::Twins;
        if (twins) {
            std::ofstream(file, std::ios::binary) << "audio";
        }
        doubtAboutNameForTesting = [&](const fs::path &path) {
            return path == file ? seabass::infrastructure::nameTroubleCode(trouble) : std::error_code();
        };
        scan();
        doubtAboutNameForTesting = nullptr;
        leftOut(lone, twins ? QStringLiteral("cannot tell them apart") : QStringLiteral("cannot open it"),
                twins ? "one of two names a Mac takes for one" : "a file a Mac cannot open");
    }
    fs::remove(file);

    // A folder that could not be listed: a look alone would say "not there".
    doubtAboutNameForTesting = [&](const fs::path &path) {
        return path == file ? std::make_error_code(std::errc::io_error) : std::error_code();
    };
    scan();
    doubtAboutNameForTesting = nullptr;
    leftOut(lone, QStringLiteral("could not be read ("), "a file in a folder that cannot be read");

    // The other copy of a missing track cannot be opened: deleting the
    // missing one's row would lose its playlist places.
    const fs::path other = seabass::pathFromUtf8(two[1].toStdString());
    doubtAboutNameForTesting = [&](const fs::path &path) {
        return path == other ? seabass::infrastructure::nameTroubleCode(NameTrouble::Unopenable) : std::error_code();
    };
    scan();
    doubtAboutNameForTesting = nullptr;
    leftOut(two[1], QStringLiteral("cannot open it"), "the copy a Mac cannot open");
    leftOut(two[0], QStringLiteral("the copy it could be repaired from"), "the missing one beside it");
    check(health.leftOutText().startsWith(QString::number(health.leftOut().size()) + QStringLiteral(" tracks are left out")),
          "how many: " + health.leftOutText().toStdString());

    // Really there, really a folder, and a new scan.
    std::ofstream(file, std::ios::binary) << "audio";
    scan();
    check(rowOf(lone) < 0 && health.leftOut().isEmpty(), "a file that is there is neither missing nor left out");
    fs::remove(file);
    fs::create_directories(file);
    scan();
    check(rowOf(lone) >= 0 && health.leftOut().isEmpty(), "a folder in its place is a missing file");
    fs::remove(file);
    scan();
    check(rows()->rowCount() == before && health.leftOut().isEmpty(), "a new scan starts over");

    // The songs in Engine's playlists do not read (#643): no playlist is
    // called missing there and no track one in no playlist.
    {
        const seabass::testing::UnreadEnginePlaylists damage(stick.db);
        health.scan(stick.pioneerPath(), stick.enginePath(), {});
        require(QTest::qWaitFor([&] { return !health.busy(); }, 120000), "the scan of unread playlists ends");
        QCoreApplication::processEvents();
        check(health.playlistsError().contains(QStringLiteral("could not be read"))
                  && health.playlistsError().contains(QStringLiteral("did not compare the playlists")),
              "Library Health says that the playlists were not compared: " + health.playlistsError().toStdString());
        check(!health.playlistsChecked() && health.playlistDifferenceCount() == 0 && health.noPlaylistTrackCount() == 0,
              "and finds nothing by them: " + std::to_string(health.playlistDifferenceCount()));
    }

    std::cout << (failed == 0 ? "all ok" : "FAILED") << std::endl;
    return failed == 0 ? 0 : 1;
}
