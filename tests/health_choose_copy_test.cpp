// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Library Health with several healthy copies of a missing file (#449):
// Repair All takes one only when it alone has the file's name and size,
// leaves the rest for the person, says how many, and a copy chosen by hand
// is the one the repair keeps: through a rescan, against the one that was
// picked for them, and in rekordbox and OneLibrary alike. A chosen file that
// is gone at Save leaves its repair alone.

// The writer before the fixtures: its SQLCipher names clash with <sqlite3.h>.
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "infrastructure/onelibrary/onelibrary_reader.hpp"
#include "onelibrary_rows_fixture.hpp"
#include "engine_change_fixture.hpp"
#include "application/path_key.hpp"
#include "gui/edit/edit_session_registry.hpp"
#include "gui/edit/library_edit_session.hpp"
#include "gui/library_consistency_controller.hpp"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"
#include "infrastructure/rekordbox/pdb_row_writer.hpp"
#include "nothing_else_running.hpp"

#include <QGuiApplication>
#include <QSignalSpy>
#include <QTest>
#include <QVariantMap>

#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <memory>
#include <optional>
#include <set>
#include <algorithm>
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

// Saves what is staged, and returns the save's summary.
QVariantMap save(seabass::gui::LibraryEditSession &session)
{
    QSignalSpy saved(&session, &seabass::gui::LibraryEditSession::saveFinished);
    session.save();
    require(QTest::qWaitFor([&] { return saved.count() > 0; }, 120000), "the save ends");
    const QVariantMap summary = saved.takeFirst().at(0).toMap();
    require(summary.value(QStringLiteral("error")).toString().isEmpty(),
            "the save goes through: " + summary.value(QStringLiteral("error")).toString().toStdString());
    return summary;
}

seabass::gui::LibraryEditSession &sessionFor(const seabass::testing::EngineChangeStick &stick)
{
    auto *registry = seabass::gui::EditSessionRegistry::instance();
    auto *session = registry->openSession(registry->libraryIdForPath(stick.pioneerPath()), QStringLiteral("STICK"),
                                          stick.pioneerPath(), stick.enginePath());
    require(session != nullptr, "the stick's edit session");
    return *session;
}

// rekordbox and OneLibrary list the same missing files: one choice for both,
// and what OneLibrary would refuse is held for each copy.
void bothLibraries(const std::filesystem::path &fixture)
{
    using Kind = LibraryConsistencyIssue::Kind;
    const auto stick = seabass::testing::makeEngineChangeStick(fixture, "health_choose_copy_both");
    const std::string pioneer = seabass::pathToUtf8(stick.pioneer);

    std::vector<seabass::domain::Track> tracks;
    {
        const auto all = seabass::infrastructure::rekordbox::KaitaiRekordboxReader(pioneer).readAll();
        ol::OneLibraryCueWriter plus(pioneer);
        for (const auto &track : all) {
            int sameTitle = 0;
            for (const auto &other : all) {
                sameTitle += other.title == track.title ? 1 : 0;
            }
            if (sameTitle == 1 && !track.title.empty() && track.cues.empty() && track.durationSeconds > 0
                && !track.filePath.empty() && track.streamingSource.empty() && plus.hasTrackAtPath(track.filePath)) {
                tracks.push_back(track);
            }
            if (tracks.size() == 3) {
                break;
            }
        }
    }
    require(tracks.size() == 3, "the fixture has three tracks both libraries list");
    // Which copies OneLibrary lists too: both, the first only, the second only.
    const bool inPlus[3][2] = {{true, true}, {true, false}, {false, true}};
    std::string copy[3][2];
    {
        seabass::infrastructure::rekordbox::PdbRowWriter pdb(pioneer + "/rekordbox/export.pdb");
        std::vector<ol::OneLibraryCueWriter::NewTrack> plusRows;
        // OneLibrary matches copies against its own title, artist and length.
        const auto plusTracks = ol::OneLibraryReader(pioneer).readAll();
        for (int t = 0; t < 3; ++t) {
            const auto &track = tracks[static_cast<std::size_t>(t)];
            const auto own = std::find_if(plusTracks.begin(), plusTracks.end(), [&](const auto &row) {
                return seabass::application::normalizedPathKey(row.filePath)
                    == seabass::application::normalizedPathKey(track.filePath);
            });
            require(own != plusTracks.end(), "OneLibrary's row of the same file is there");
            for (int c = 0; c < 2; ++c) {
                // The third track's first copy has the missing file's own
                // name and size, so it is the one picked without a choice.
                const bool named = t == 2 && c == 0;
                const std::string name = named ? track.filename : track.sourceId + "-" + std::to_string(c) + ".wav";
                copy[t][c] = "/Contents/449-" + std::to_string(c) + "/" + name;
                const auto file = stick.root / seabass::pathFromUtf8(copy[t][c].substr(1));
                std::filesystem::create_directories(file.parent_path());
                seabass::testing::writeSilentWav(file, 44100, 1);
                seabass::infrastructure::rekordbox::PdbRowWriter::NewTrack row;
                row.pathOnStick = copy[t][c];
                row.title = track.title;
                row.artist = track.artist;
                row.durationSeconds = static_cast<int>(track.durationSeconds);
                row.fileSizeBytes = named && track.catalogFileBytes != 0
                    ? track.catalogFileBytes
                    : static_cast<std::uint64_t>(std::filesystem::file_size(file));
                row.date = "2026-12-24";
                pdb.addTrack(row);
                if (inPlus[t][c]) {
                    ol::OneLibraryCueWriter::NewTrack plusRow;
                    plusRow.filePath = seabass::pathToUtf8(file);
                    plusRow.title = own->title;
                    plusRow.artist = own->artist;
                    plusRow.lengthSeconds = static_cast<int>(own->durationSeconds);
                    plusRow.date = "2026-12-24";
                    plusRows.push_back(plusRow);
                }
            }
        }
        require(pdb.commit(), "export.pdb is written: " + pdb.commitRefusal());
        ol::OneLibraryCueWriter plus(pioneer);
        for (const auto &row : plusRows) {
            plus.addTrack(row);
        }
    }

    auto &session = sessionFor(stick);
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

    const auto rowOf = [&](const std::string &format, int t) {
        const std::string key = seabass::application::normalizedPathKey(tracks[static_cast<std::size_t>(t)].filePath);
        for (std::size_t i = 0; i < model->issues().size(); ++i) {
            for (const auto &broken : model->issues()[i].brokenGroup) {
                if (broken.format == format && seabass::application::normalizedPathKey(broken.filePath) == key) {
                    return static_cast<int>(i);
                }
            }
        }
        require(false, "the " + format + " row of track " + std::to_string(t) + " is listed");
        return -1;
    };
    const auto issueOf = [&](const std::string &format, int t) {
        return model->issues().at(static_cast<std::size_t>(rowOf(format, t)));
    };
    const auto ends = [](const std::string &path, const std::string &tail) {
        return path.size() >= tail.size() && path.compare(path.size() - tail.size(), tail.size(), tail) == 0;
    };
    const auto keeps = [&](const std::string &format, int t, int c) {
        const auto issue = issueOf(format, t);
        return issue.survivor && ends(issue.survivor->filePath, copy[t][c]);
    };
    const auto choose = [&](const std::string &format, int t, int c) {
        const int row = rowOf(format, t);
        const auto copies = issueOf(format, t).copies;
        for (std::size_t i = 0; i < copies.size(); ++i) {
            if (ends(copies[i].front().filePath, copy[t][c])) {
                health.chooseCopy(row, static_cast<int>(i));
                return;
            }
        }
        require(false, format + " offers " + copy[t][c]);
    };
    const auto staged = [&](const std::string &format, int t) {
        return model->data(model->index(rowOf(format, t)), LibraryConsistencyIssueListModel::StagedRole).toBool();
    };

    // One choice, shown in both libraries, whichever row it is made on.
    check(issueOf("rekordbox", 0).kind == Kind::ChooseCopy && issueOf("onelibrary", 0).kind == Kind::ChooseCopy,
          "both libraries ask");
    choose("rekordbox", 0, 1);
    check(keeps("onelibrary", 0, 1), "a choice in rekordbox is OneLibrary's too");
    choose("onelibrary", 0, 0);
    check(keeps("rekordbox", 0, 0), "a choice in OneLibrary is rekordbox's too");

    // A staged repair's copy is not changed from the other library's row.
    choose("onelibrary", 0, 1);
    health.repairOne(rowOf("onelibrary", 0));
    require(staged("onelibrary", 0), "OneLibrary's repair is staged: " + health.errorMessage().toStdString());
    choose("rekordbox", 0, 0);
    check(keeps("rekordbox", 0, 1) && keeps("onelibrary", 0, 1), "nothing changed");
    check(health.errorMessage().contains(QStringLiteral("staged with another copy")),
          "and it says why: " + health.errorMessage().toStdString());
    scan();
    check(keeps("rekordbox", 0, 1) && keeps("onelibrary", 0, 1), "both show the staged choice after a rescan");
    health.unstageIssue(rowOf("onelibrary", 0));
    choose("rekordbox", 0, 1);
    health.repairOne(rowOf("rekordbox", 0));
    scan();
    check(staged("rekordbox", 0) && keeps("rekordbox", 0, 1) && keeps("onelibrary", 0, 1),
          "the same with rekordbox's row staged");

    // OneLibrary does not list the second copy of the second track.
    check(issueOf("rekordbox", 1).kind == Kind::ChooseCopy, "two copies for the second track");
    choose("rekordbox", 1, 1);
    check(issueOf("rekordbox", 1).kind == Kind::Held
              && issueOf("rekordbox", 1).heldBack.find("OneLibrary does not list the copy to keep") == 0,
          "choosing the unlisted copy is held, with why: " + issueOf("rekordbox", 1).heldBack);
    health.repairOne(rowOf("rekordbox", 1));
    check(!staged("rekordbox", 1), "and is not repaired");
    choose("rekordbox", 1, 0);
    check(issueOf("rekordbox", 1).kind == Kind::Repairable && issueOf("rekordbox", 1).heldBack.empty(),
          "the listed copy is not held");

    // The third track's copy that would be picked is the unlisted one.
    check(issueOf("rekordbox", 2).kind == Kind::Held && !issueOf("rekordbox", 2).heldBack.empty()
              && keeps("rekordbox", 2, 0) && issueOf("rekordbox", 2).copies.size() == 2,
          "a picked copy that is held is not repairable, and the other is offered");
    health.repairAll();
    check(!staged("rekordbox", 2), "Repair All leaves it");
    choose("rekordbox", 2, 1);
    check(issueOf("rekordbox", 2).kind == Kind::Repairable, "the listed one can be kept");
    health.repairAll();
    check(staged("rekordbox", 2), "and is repaired: " + health.errorMessage().toStdString());

    save(session);
    std::set<std::string> left;
    for (const auto &track : seabass::infrastructure::rekordbox::KaitaiRekordboxReader(pioneer).readAll()) {
        left.insert(track.sourceId);
    }
    ol::OneLibraryCueWriter plus(pioneer);
    for (int t = 0; t < 3; ++t) {
        const auto &track = tracks[static_cast<std::size_t>(t)];
        check(left.count(track.sourceId) == 0, "rekordbox lost the missing row of track " + std::to_string(t));
        check(!plus.hasTrackAtPath(track.filePath), "and OneLibrary too");
    }
    check(plus.hasTrackAtPath(seabass::pathToUtf8(stick.root) + copy[0][1]), "the chosen copy is in OneLibrary");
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
        " AND (SELECT count(*) FROM content o WHERE o.path = c.path) = 1 ORDER BY content_id LIMIT 8");
    require(own.size() == 8, "the fixture has eight rows to work with");
    const auto id = [](std::int64_t n) { return std::to_string(n); };
    // The missing rows come last, so the first copy is never the right one
    // by its place in the list.
    const std::int64_t other = own[0], named = own[1], first = own[2], second = own[3];
    const std::int64_t gone = own[4], unsure = own[5];
    // One healthy copy, which goes away between the scan and Save.
    const std::int64_t kept = own[6], lost = own[7];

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
    sameTrack(kept, lost);
    put(kept, "e-449", "kept-449.wav", true);
    put(lost, "gone-449", "kept-449.wav", false);
    sql("DELETE FROM playlist_content WHERE content_id IN (" + id(first) + ", " + id(second) + ", " + id(unsure)
        + ", " + id(other) + ", " + id(named) + ", " + id(gone) + ")");
    sql("INSERT INTO playlist_content (playlist_id, content_id, sequenceNo)"
        " SELECT playlist_id, " + id(gone) + ", 9001 FROM playlist ORDER BY playlist_id LIMIT 1");
    sql("INSERT INTO playlist_content (playlist_id, content_id, sequenceNo)"
        " SELECT playlist_id, " + id(unsure) + ", 9000 FROM playlist ORDER BY playlist_id LIMIT 1");

    auto &session = sessionFor(stick);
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

    // Against the copy that was picked: the choice outlives a rescan, and
    // Repair All does not stage the row a second time.
    health.unstageIssue(rowOf(gone));
    const int otherCopy = issueAt(rowOf(gone)).copies[0].front().sourceId == id(other) ? 0 : 1;
    health.chooseCopy(rowOf(gone), otherCopy);
    health.repairOne(rowOf(gone));
    require(staged(rowOf(gone)), "the other copy's repair is staged: " + health.errorMessage().toStdString());
    scan();
    check(staged(rowOf(gone)) && issueAt(rowOf(gone)).survivor
              && issueAt(rowOf(gone)).survivor->sourceId == id(other),
          "a choice against the picked copy is shown again after a rescan");
    const int stagedBefore = health.stagedIssueCount();
    health.repairAll();
    check(health.stagedIssueCount() == stagedBefore && stagedBefore == 3,
          "Repair All stages nothing twice, " + std::to_string(health.stagedIssueCount()) + " staged");

    // The kept copy's file goes before Save, a folder left in its place.
    require(staged(rowOf(lost)), "the single copy's repair is staged");
    const auto keptFile = seabass::pathFromUtf8(root + "/Contents/e-449/kept-449.wav");
    std::filesystem::remove(keptFile);
    std::filesystem::create_directory(keptFile);

    const QVariantMap summary = save(session);
    const std::string notes = summary.value(QStringLiteral("notes")).toString().toStdString();
    check(rowThere(lost) && rowThere(kept), "the repair with no file to keep is left alone");
    check(notes.find("the file of the copy that would be kept is not on the stick") != std::string::npos,
          "and the save says so: " + notes);
    check(!rowThere(unsure) && rowThere(first) && rowThere(second), "only the missing row goes");
    check(!numbers("SELECT playlist_id FROM playlist_content WHERE content_id = " + id(second)).empty()
              && numbers("SELECT playlist_id FROM playlist_content WHERE content_id = " + id(first)).empty(),
          "the chosen copy takes the playlist place");
    check(!rowThere(gone)
              && !numbers("SELECT playlist_id FROM playlist_content WHERE content_id = " + id(other)).empty()
              && numbers("SELECT playlist_id FROM playlist_content WHERE content_id = " + id(named)).empty(),
          "so does the copy chosen against the picked one");

    bothLibraries(seabass::pathFromUtf8(argv[1]));

    if (failed != 0) {
        return EXIT_FAILURE;
    }
    std::cout << "OK\n";
    return EXIT_SUCCESS;
}
