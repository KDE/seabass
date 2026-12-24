// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Library Health holds back a repair OneLibrary would refuse (#444): a
// rekordbox repair takes the broken row out of OneLibrary too, and there the
// copy it keeps is not listed. The scan says so on the row, Repair All leaves
// it and stages the ordinary repair beside it, and the save writes that one.

// The writer before the fixture: its SQLCipher names clash with <sqlite3.h>.
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "engine_change_fixture.hpp"
#include "gui/edit/edit_session_registry.hpp"
#include "gui/edit/library_edit_session.hpp"
#include "gui/library_consistency_controller.hpp"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"
#include "infrastructure/rekordbox/pdb_row_writer.hpp"
#include "infrastructure/onelibrary/onelibrary_key.hpp"
#include "infrastructure/stick_job_gate_hold.hpp"
#include "hang_limit.hpp"
#include "nothing_else_running.hpp"
#include "wal_left_behind.hpp"

#include <QAbstractItemModel>
#include <QGuiApplication>
#include <QSignalSpy>
#include <QTest>
#include <QVariantMap>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <set>
#include <string>
#include <vector>

using seabass::domain::LibraryConsistencyIssue;
using seabass::domain::Track;
using seabass::gui::LibraryConsistencyController;
using seabass::gui::LibraryConsistencyIssueListModel;
namespace fs = std::filesystem;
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

// Every file on the stick, by its path, with its bytes and its time.
std::map<std::string, std::pair<std::string, fs::file_time_type>> everyFile(const fs::path &root)
{
    std::map<std::string, std::pair<std::string, fs::file_time_type>> files;
    for (const auto &entry : fs::recursive_directory_iterator(root)) {
        if (entry.is_regular_file()) {
            std::ifstream in(entry.path(), std::ios::binary);
            files[seabass::pathToGenericUtf8(fs::relative(entry.path(), root))] = {
                std::string(std::istreambuf_iterator<char>(in), {}), fs::last_write_time(entry.path())};
        }
    }
    return files;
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
    const auto stick = seabass::testing::makeEngineChangeStick(seabass::pathFromUtf8(argv[1]), "health_kept_row_held");
    const std::string pioneer = seabass::pathToUtf8(stick.pioneer);
    require(ol::OneLibraryCueWriter::existsFor(pioneer), "the fixture has OneLibrary");

    // Two tracks OneLibrary lists, without cues (cues on a row whose file is
    // gone cannot be lined up with a copy, and that is a conflict), each with
    // a title no other row has.
    std::vector<Track> tracks;
    {
        const auto all = seabass::infrastructure::rekordbox::KaitaiRekordboxReader(pioneer).readAll();
        ol::OneLibraryCueWriter plus(pioneer);
        for (const Track &track : all) {
            int sameTitle = 0;
            for (const Track &other : all) {
                sameTitle += other.title == track.title ? 1 : 0;
            }
            if (sameTitle == 1 && !track.title.empty() && track.cues.empty() && track.durationSeconds > 0
                && !track.filePath.empty() && track.streamingSource.empty() && plus.hasTrackAtPath(track.filePath)) {
                tracks.push_back(track);
            }
            if (tracks.size() == 2) {
                break;
            }
        }
    }
    require(tracks.size() == 2, "the fixture has two tracks to work with");
    const Track &ordinary = tracks[0];
    const Track &held = tracks[1];

    // Each gets a copy whose file is there: the copy a repair keeps. The
    // fixture has no audio, so the track's own row is the broken one. Only
    // the ordinary track's copy is in OneLibrary.
    const auto copyPath = [&](const Track &track) {
        return stick.root / "Contents" / "444" / (track.sourceId + " copy.mp3");
    };
    {
        seabass::infrastructure::rekordbox::PdbRowWriter pdb(pioneer + "/rekordbox/export.pdb");
        for (const Track &track : tracks) {
            seabass::testing::writeSilentWav(copyPath(track), 44100, 1);
            seabass::infrastructure::rekordbox::PdbRowWriter::NewTrack row;
            row.pathOnStick = "/Contents/444/" + track.sourceId + " copy.mp3";
            row.title = track.title;
            row.artist = track.artist;
            row.durationSeconds = static_cast<int>(track.durationSeconds);
            row.fileSizeBytes = static_cast<std::uint64_t>(fs::file_size(copyPath(track)));
            row.date = "2026-12-24";
            pdb.addTrack(row);
        }
        require(pdb.commit(), "export.pdb is written: " + pdb.commitRefusal());
        ol::OneLibraryCueWriter plus(pioneer);
        ol::OneLibraryCueWriter::NewTrack row;
        row.filePath = seabass::pathToUtf8(copyPath(ordinary));
        row.title = ordinary.title;
        row.artist = ordinary.artist;
        row.lengthSeconds = static_cast<int>(ordinary.durationSeconds);
        row.date = "2026-12-24";
        plus.addTrack(row);
    }

    auto *registry = seabass::gui::EditSessionRegistry::instance();
    auto *session = registry->openSession(registry->libraryIdForPath(stick.pioneerPath()), QStringLiteral("STICK"),
                                          stick.pioneerPath(), stick.enginePath());
    require(session != nullptr, "the stick's edit session");

    // OneLibrary as a player leaves it when it is pulled without ejecting:
    // in WAL mode, its last commit in the -wal alone.
    const std::string libraryDb = ol::OneLibraryCueWriter::dbPathFor(pioneer);
    {
        const ol::SqlCipherLibrary lib;
        {
            ol::SqlCipherDb db(lib, libraryDb, /*readOnly=*/false);
            db.exec(ol::oneLibraryKeyPragma(libraryDb));
            db.exec("PRAGMA journal_mode=WAL;");
        }
        seabass::testing::WalLeftBehind left(seabass::pathFromUtf8(libraryDb));
        {
            ol::SqlCipherDb db(lib, libraryDb, /*readOnly=*/false);
            db.exec(ol::oneLibraryKeyPragma(libraryDb));
            db.exec("PRAGMA wal_autocheckpoint=0;");
            db.exec("UPDATE content SET djComment = 'left by a player' WHERE content_id = (SELECT min(content_id) "
                    "FROM content);");
            left.takeLog();
        }
        left.leaveAsPulled();
    }

    LibraryConsistencyController health;
    const auto scan = [&](const std::string &when) {
        health.scan(stick.pioneerPath(), stick.enginePath(), {});
        require(QTest::qWaitFor([&] { return !health.busy(); }, seabass::tests::HangLimitMs), "the scan ends " + when);
        QCoreApplication::processEvents();
        require(health.errorMessage().isEmpty(), "the scan reads " + when + ": " + health.errorMessage().toStdString());
    };

    // The scan asks OneLibrary about the copies to keep on a copy of the
    // database: the stick's files stay as they were, to the byte and the
    // time, the -wal is not folded in and no -shm is made.
    const auto stickBefore = everyFile(stick.root);
    scan("with a -wal on the stick");
    const auto stickAfter = everyFile(stick.root);
    for (const auto &[file, was] : stickBefore) {
        const auto now = stickAfter.find(file);
        check(now != stickAfter.end() && now->second == was, "the scan leaves " + file + " as it was");
    }
    for (const auto &[file, now] : stickAfter) {
        check(stickBefore.count(file) == 1, "the scan makes no " + file);
    }

    // And while a backup holds the stick, which refuses every open for
    // writing, the scan still offers the good repair.
    {
        const auto backup = seabass::infrastructure::holdStickForJob(stick.root, "backup");
        scan("while a backup holds the stick");
    }

    const auto *model =
        qobject_cast<LibraryConsistencyIssueListModel *>(health.property("issues").value<QAbstractItemModel *>());
    require(model != nullptr, "the issue list");
    const auto rowOf = [&](const Track &track) {
        for (int i = 0; i < model->rowCount(); ++i) {
            const auto &issue = model->issues()[static_cast<std::size_t>(i)];
            for (const auto &broken : issue.brokenGroup) {
                if (broken.format == "rekordbox" && broken.sourceId == track.sourceId) {
                    return i;
                }
            }
        }
        return -1;
    };
    const int ordinaryRow = rowOf(ordinary);
    const int heldRow = rowOf(held);
    require(ordinaryRow >= 0 && heldRow >= 0, "both tracks' rekordbox rows are listed");
    const auto data = [&](int row, int role) { return model->index(row, 0).data(role); };

    check(data(ordinaryRow, LibraryConsistencyIssueListModel::KindRole).toString() == QStringLiteral("repairable"),
          "the ordinary repair is offered: "
              + data(ordinaryRow, LibraryConsistencyIssueListModel::KindRole).toString().toStdString());
    const QString kind = data(heldRow, LibraryConsistencyIssueListModel::KindRole).toString();
    const QString why = data(heldRow, LibraryConsistencyIssueListModel::HeldBackRole).toString();
    check(kind == QStringLiteral("held"), "the repair OneLibrary would refuse is held: " + kind.toStdString());
    check(why == QStringLiteral("OneLibrary does not list the copy to keep, so removing the broken rows could lose "
                                "the track there. Export the library from rekordbox to the stick again, then scan "
                                "again."),
          "its row says why: " + why.toStdString());
    check(!why.contains(QStringLiteral("onelibrary:")) && !why.contains(QStringLiteral("content row")),
          "in words, not the database's");

    QSignalSpy saved(session, &seabass::gui::LibraryEditSession::saveFinished);
    health.repairAll();
    check(data(ordinaryRow, LibraryConsistencyIssueListModel::StagedRole).toBool(), "Repair All stages the ordinary one");
    check(!data(heldRow, LibraryConsistencyIssueListModel::StagedRole).toBool(), "and leaves the held one");
    check(health.errorMessage().isEmpty(), "with no refusal: " + health.errorMessage().toStdString());
    const QString status = health.statusMessage();
    check(status.contains(QStringLiteral("held back, each row says why")),
          "and says some are held back: " + status.toStdString());

    session->save();
    require(QTest::qWaitFor([&] { return saved.count() > 0; }, seabass::tests::HangLimitMs), "the save ends");
    const QVariantMap summary = saved.takeFirst().at(0).toMap();
    check(summary.value(QStringLiteral("error")).toString().isEmpty(),
          "the save goes through: " + summary.value(QStringLiteral("error")).toString().toStdString());
    std::set<std::string> rows;
    for (const Track &track : seabass::infrastructure::rekordbox::KaitaiRekordboxReader(pioneer).readAll()) {
        rows.insert(track.sourceId);
    }
    check(rows.count(ordinary.sourceId) == 0, "the ordinary broken row is repaired away");
    check(rows.count(held.sourceId) == 1, "the held one stays");
    check(ol::OneLibraryCueWriter(pioneer).hasTrackAtPath(held.filePath), "in OneLibrary too");

    if (failed != 0) {
        return EXIT_FAILURE;
    }
    std::cout << "OK\n";
    return EXIT_SUCCESS;
}
