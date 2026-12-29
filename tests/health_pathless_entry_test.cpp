// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Library Health on OneLibrary rows with no path at all (#417): such a row
// is removed by its id, and only reported as removed when it was. A missing
// file listed under two rows loses both.
// At the end, playlists in Engine whose songs do not read (#643).

#include "onelibrary_rows_fixture.hpp"
#include "engine_change_fixture.hpp"
#include "gui/edit/changes/delete_orphan_change.hpp"
#include "gui/edit/changes/repair_issue_change.hpp"
#include "gui/library_consistency_controller.hpp"
#include "infrastructure/fs_remove.hpp"
#include "infrastructure/paths/twin_names.hpp"
#include "nothing_else_running.hpp"
#include "unread_engine_playlists_fixture.hpp"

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
        " AND (SELECT count(*) FROM content o WHERE o.path = c.path) = 1 ORDER BY content_id LIMIT 16");
    require(own.size() == 16, "the fixture has sixteen rows to work with");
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

    const auto contentPath = [&](std::int64_t row, const std::string &path) {
        sql("UPDATE content SET path = '" + path + "' WHERE content_id = " + id(row));
    };
    const auto title = [&](std::int64_t row, const std::string &to) {
        sql("UPDATE content SET title = '" + to + "' WHERE content_id = " + id(row));
    };
    const auto addToPlaylist = [&](std::int64_t row, std::int64_t instead) {
        sql("DELETE FROM playlist_content WHERE content_id IN (" + id(row) + ", " + id(instead) + ")");
        sql("INSERT INTO playlist_content (playlist_id, content_id, sequenceNo)"
            " SELECT playlist_id, " + id(row) + ", 9000 FROM playlist ORDER BY playlist_id LIMIT 1");
    };
    const auto inPlaylist = [&](std::int64_t row) {
        return !numbers("SELECT playlist_id FROM playlist_content WHERE content_id = " + id(row)).empty();
    };
    // One accent, stored as one code point and as two: two files on exFAT.
    const std::string nfc = "\xC3\x89", nfd = "E\xCC\x81";

    // A missing file under two rows, and another track's row whose file
    // name differs from it only in how the accent is stored.
    const std::int64_t first = own[4], third = own[5];
    contentPath(first, "/Contents/" + nfc + "-417.mp3");
    sql("DELETE FROM cue WHERE content_id = " + id(first));
    const std::int64_t second = std::stoll(seabass::testing::copyOneLibraryRow(root, id(first)));
    contentPath(third, "/Contents/" + nfd + "-417.mp3");
    title(third, "Third417");

    // The same, to be repaired: two rows of a missing file beside a copy
    // of the track that is there, and the row spelled almost like them.
    const std::int64_t kept = own[6], gone = own[7], almost = own[8];
    std::string keptPath;
    {
        ol::SqlCipherLibrary lib;
        ol::SqlCipherDb conn(lib, db, /*readOnly=*/true);
        conn.exec(ol::oneLibraryKeyPragma(db));
        ol::SqlCipherStatement statement(conn, "SELECT path FROM content WHERE content_id = " + id(kept));
        require(statement.step(), "the kept row");
        keptPath = statement.columnText(0);
    }
    seabass::testing::writeSilentWav(seabass::pathFromUtf8(root + keptPath), 44100, 1);
    for (const char *column : {"title", "artist_id_artist", "length", "fileName"}) {
        sql("UPDATE content SET " + std::string(column) + " = (SELECT " + column + " FROM content WHERE content_id = "
            + id(kept) + ") WHERE content_id = " + id(gone));
    }
    sql("DELETE FROM cue WHERE content_id = " + id(gone));
    contentPath(gone, "/Contents/" + nfc + "-repair-417.mp3");
    const std::int64_t goneToo = std::stoll(seabass::testing::copyOneLibraryRow(root, id(gone)));
    contentPath(almost, "/Contents/" + nfd + "-repair-417.mp3");
    title(almost, "Almost417");

    // Paths that name nothing a removal by path could find.
    const std::int64_t slash = own[9], spaces = own[10];
    contentPath(slash, "/");
    contentPath(spaces, "   ");
    // Rows the library changes between the scan and the save.
    const std::int64_t named = own[11], renamed = own[12];
    contentPath(named, "");
    contentPath(renamed, "/Contents/renamed-417.mp3");

    addToPlaylist(broken, survivor);
    addToPlaylist(gone, kept);

    LibraryConsistencyController health;
    const auto scan = [&] {
        health.scan(stick.pioneerPath(), stick.enginePath(), {});
        require(QTest::qWaitFor([&] { return !health.busy(); }, 120000), "the scan ends");
        QCoreApplication::processEvents();
        require(health.errorMessage().isEmpty(), "the scan reads: " + health.errorMessage().toStdString());
    };
    scan();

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
    const auto repairCopy = [&] {
        return save(std::make_shared<seabass::gui::RepairIssueChange>(stick.pioneerPath(), *copy, 1));
    };
    contentPath(broken, "/Contents/came-back-417.mp3");
    result = repairCopy();
    check(result.error.isEmpty() && result.skippedIds.size() == 1 && rowThere(broken),
          "a row given a path after the scan is not repaired away: " + result.error.toStdString());
    contentPath(broken, "");
    result = repairCopy();
    check(result.error.isEmpty() && !rowThere(broken) && rowThere(survivor),
          "the repair removes it and keeps the copy: " + result.error.toStdString());
    check(inPlaylist(survivor), "the copy takes the removed row's place in the playlist");

    const auto removeIssue = [&](std::int64_t row) {
        const auto issue = issueOf("onelibrary", id(row));
        require(issue && issue->kind == LibraryConsistencyIssue::Kind::Missing, "row " + id(row) + " is missing");
        return save(std::make_shared<seabass::gui::DeleteOrphanChange>(stick.pioneerPath(), *issue));
    };
    result = removeIssue(first);
    check(result.error.isEmpty() && !rowThere(first) && !rowThere(second),
          "both rows of the accented file are removed: " + result.error.toStdString());
    check(rowThere(third), "and the other track's row, one accent apart, is left");

    const auto repairable = issueOf("onelibrary", id(gone));
    require(repairable && repairable->kind == LibraryConsistencyIssue::Kind::Repairable
                && repairable->brokenGroup.size() == 2,
            "the two rows beside a good copy are one repair");
    result = save(std::make_shared<seabass::gui::RepairIssueChange>(stick.pioneerPath(), *repairable, 1));
    check(result.error.isEmpty() && !rowThere(gone) && !rowThere(goneToo),
          "the repair removes both rows: " + result.error.toStdString());
    check(rowThere(almost), "and leaves the row one accent apart");
    check(inPlaylist(kept), "the kept copy takes the playlist place");

    result = removeIssue(slash);
    check(result.error.isEmpty() && result.skippedIds.isEmpty() && !rowThere(slash),
          "a row whose path is \"/\" is removed: " + result.error.toStdString());
    result = removeIssue(spaces);
    check(result.error.isEmpty() && result.skippedIds.isEmpty() && !rowThere(spaces),
          "a row whose path is spaces is removed: " + result.error.toStdString());

    contentPath(named, "/Contents/given-417.mp3");
    result = removeIssue(named);
    check(result.error.isEmpty() && result.skippedIds.size() == 1 && rowThere(named),
          "a row given a path after the scan is left: " + result.error.toStdString());
    contentPath(renamed, "/Contents/renamed-again-417.mp3");
    result = removeIssue(renamed);
    check(result.error.isEmpty() && result.skippedIds.size() == 1 && rowThere(renamed),
          "a row given another path after the scan is left: " + result.error.toStdString());

    contentPath(named, "");
    result = removeIssue(named);
    check(result.error.isEmpty() && !rowThere(named), "removed once it reads as scanned: " + result.error.toStdString());
    const auto undone = seabass::testing::undoSave(result, stick.pioneerPath(), {});
    check(undone.error.isEmpty() && rowThere(named), "Undo brings the row back: " + undone.error.toStdString());

    // The rekordbox repair's mirror has no row id, only the path: another
    // spelling is taken only while the file it names is not there, or is
    // the file being removed.
    {
        using Writer = ol::OneLibraryCueWriter;
        const std::int64_t other = third;
        const std::string scanned = root + "/Contents/" + nfc + "-417.mp3";
        const auto mirror = [&] {
            Writer writer(seabass::pathToUtf8(stick.pioneer));
            writer.removeTrackByPathReplacingWith(scanned, root + keptPath);
        };
        const auto there = seabass::pathFromUtf8(root + "/Contents/" + nfd + "-417.mp3");
        // Two files only where the volume keeps the spellings apart; APFS
        // reads them as one, and then it is the scanned file's own row.
        const auto doomed = seabass::pathFromUtf8(scanned);
        std::filesystem::remove(there);
        seabass::testing::writeSilentWav(doomed, 44100, 1);
        if (!std::filesystem::exists(there)) {
            seabass::testing::writeSilentWav(there, 44100, 1);
            bool refused = false;
            try {
                mirror();
            } catch (const ol::OneLibraryRowMissing &) {
                refused = true;
            }
            check(refused && rowThere(other), "a row naming a file that is there is not taken for another spelling");
            std::filesystem::remove(there);
        }
        mirror();
        check(!rowThere(other), "one naming no file, or the file being removed, is taken");
    }

    // The files are looked at again at Save (#477): a missing one that is
    // back or in doubt keeps its row, and so does one whose copy is in doubt.
    {
        namespace infra = seabass::infrastructure;
        const std::int64_t copyKept = own[13], lost = own[14], alone = own[15];
        const auto at = [&](const std::string &name) { return seabass::pathFromUtf8(root + "/Contents/" + name); };
        const auto keptFile = at("kept-477.wav"), lostFile = at("lost-477.wav"), aloneFile = at("alone-477.wav");
        const auto doubt = [](const std::filesystem::path &of, std::error_code trouble) {
            infra::doubtAboutNameForTesting = [of, trouble](const std::filesystem::path &path) {
                return path.filename() == of.filename() ? trouble : std::error_code();
            };
        };
        const auto cannotOpen = infra::nameTroubleCode(infra::NameTrouble::Unopenable);
        for (const char *column : {"title", "artist_id_artist", "length"}) {
            sql("UPDATE content SET " + std::string(column) + " = (SELECT " + column + " FROM content WHERE content_id = "
                + id(copyKept) + ") WHERE content_id = " + id(lost));
        }
        for (const auto &[row, name] : {std::pair{copyKept, "kept-477.wav"}, {lost, "lost-477.wav"}, {alone, "alone-477.wav"}}) {
            contentPath(row, std::string("/Contents/") + name);
            sql("UPDATE content SET fileName = '" + std::string(name) + "' WHERE content_id = " + id(row));
            sql("DELETE FROM cue WHERE content_id = " + id(row));
        }
        seabass::testing::writeSilentWav(keptFile, 44100, 1);

        // The scan first: a missing row beside a copy in doubt is held.
        const auto held = [&](const std::string &why, const std::string &what) {
            scan();
            infra::doubtAboutNameForTesting = nullptr;
            const auto issue = issueOf("onelibrary", id(lost));
            check(issue && issue->kind == LibraryConsistencyIssue::Kind::Held
                      && issue->heldBack.find("kept-477.wav: ") != std::string::npos
                      && issue->heldBack.find(why) != std::string::npos,
                  what + ": the missing row is held, and why: " + (issue ? issue->heldBack : "not listed"));
        };
        doubt(keptFile, cannotOpen);
        held("cannot open it", "a copy this Mac cannot open");
        doubt(keptFile, infra::nameTroubleCode(infra::NameTrouble::Twins));
        held("cannot tell them apart", "a copy that is one of two names");
#if !defined(_WIN32)
        std::filesystem::remove(keptFile);
        std::filesystem::create_symlink(keptFile, keptFile);
        held("Check the stick, then scan again", "a copy that cannot be read");
        std::filesystem::remove(keptFile);
        seabass::testing::writeSilentWav(keptFile, 44100, 1);
#endif

        scan();
        const auto repair = issueOf("onelibrary", id(lost));
        const auto orphan = issueOf("onelibrary", id(alone));
        require(repair && repair->kind == LibraryConsistencyIssue::Kind::Repairable && orphan
                    && orphan->kind == LibraryConsistencyIssue::Kind::Missing,
                "one to repair, one to delete");
        const auto left = [&](const std::string &what, const std::string &why, bool deleting) {
            const auto saved = deleting
                ? save(std::make_shared<seabass::gui::DeleteOrphanChange>(stick.pioneerPath(), *orphan))
                : save(std::make_shared<seabass::gui::RepairIssueChange>(stick.pioneerPath(), *repair, 1));
            infra::doubtAboutNameForTesting = nullptr;
            const std::string notes = saved.notes.join(QStringLiteral("; ")).toStdString();
            check(saved.error.isEmpty() && rowThere(lost) && rowThere(alone), what + ": its row stays: " + saved.error.toStdString());
            check(saved.notes.size() == 1 && notes.find("was left as it was") != std::string::npos
                      && notes.find(why) != std::string::npos,
                  what + ": and the save says why: " + notes);
        };
        for (const bool deleting : {true, false}) {
            const std::string what = deleting ? "delete" : "repair";
            const auto &file = deleting ? aloneFile : lostFile;
            seabass::testing::writeSilentWav(file, 44100, 1);
            left(what + ", the file is back", "the file is there again", deleting);
            std::filesystem::remove(file);
            doubt(file, cannotOpen);
            left(what + ", a name this Mac cannot open", "cannot open it", deleting);
            doubt(file, std::make_error_code(std::errc::io_error));
            left(what + ", a folder that could not be listed", std::make_error_code(std::errc::io_error).message(), deleting);
        }
        doubt(keptFile, infra::nameTroubleCode(infra::NameTrouble::Twins));
        left("repair, the kept copy is one of two names", "cannot tell them apart", false);

        // Still gone, one of them with a folder in its place.
        std::filesystem::create_directory(aloneFile);
        result = save(std::make_shared<seabass::gui::DeleteOrphanChange>(stick.pioneerPath(), *orphan));
        check(result.error.isEmpty() && result.notes.isEmpty() && !rowThere(alone), "a row still missing is deleted");
        result = save(std::make_shared<seabass::gui::RepairIssueChange>(stick.pioneerPath(), *repair, 1));
        check(result.error.isEmpty() && result.notes.isEmpty() && !rowThere(lost) && rowThere(copyKept), "and one repaired");
    }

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

    if (failed != 0) {
        return EXIT_FAILURE;
    }
    std::cout << "OK\n";
    return EXIT_SUCCESS;
}
