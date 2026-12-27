// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Library Health on two entries whose files' names differ only in how an
// accent is stored, with one of the two files on the stick (#477). That file
// is the other entry's own, so the first is missing: what the scan offers for
// it, a save has to do, in each library. Without the other entry the file may
// be the first one's, and nothing is removed.
//
// And a missing entry beside another of the same song that is in doubt is
// held, never offered for deletion.

// Before sqlite3.h, whose macros have the names of its constants.
#include "onelibrary_rows_fixture.hpp"

#include "engine_change_fixture.hpp"
#include "gui/edit/changes/delete_orphan_change.hpp"
#include "gui/edit/changes/repair_issue_change.hpp"
#include "gui/library_consistency_controller.hpp"
#include "hang_limit.hpp"
#include "infrastructure/paths/track_path_hook.hpp"
#include "infrastructure/rekordbox/pdb_row_writer.hpp"
#include "nothing_else_running.hpp"

#include <QAbstractItemModel>
#include <QGuiApplication>
#include <QTest>

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

using seabass::domain::LibraryConsistencyIssue;
using seabass::gui::LibraryConsistencyController;
using seabass::gui::LibraryConsistencyIssueListModel;
using Kind = LibraryConsistencyIssue::Kind;
namespace fs = std::filesystem;
namespace ol = seabass::infrastructure::onelibrary;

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

// One name with its accent as one letter, as the stick stores it, and as a Mac
// lists it.
[[maybe_unused]] std::string stored(const std::string &name)
{
    return "/Contents/J\xc3\xb3ga " + name + ".wav";
}
[[maybe_unused]] std::string listed(const std::string &name)
{
    return "/Contents/Jo\xcc\x81ga " + name + ".wav";
}

std::string replaced(std::string text, const std::string &from, const std::string &to)
{
    for (std::size_t at = text.find(from); at != std::string::npos; at = text.find(from, at + to.size())) {
        text.replace(at, from.size(), to);
    }
    return text;
}

// A stick, its Library Health, and the three libraries' ways to have a row.
struct Health
{
    seabass::testing::EngineChangeStick stick;
    std::string root;
    LibraryConsistencyController controller;
    std::map<std::string, seabass::infrastructure::rekordbox::PdbRowWriter::NewTrack> pdbTracks;  // by row id

    Health(const fs::path &fixture, const std::string &name)
        : stick(seabass::testing::makeEngineChangeStick(fixture, name)), root(seabass::pathToUtf8(stick.root))
    {
    }

    fs::path file(const std::string &onStick) const { return seabass::pathFromUtf8(root + onStick); }

    void scan()
    {
        controller.scan(stick.pioneerPath(), stick.enginePath(), {});
        require(QTest::qWaitFor([&] { return !controller.busy(); }, seabass::tests::HangLimitMs), "the scan ends");
        QCoreApplication::processEvents();
        require(controller.errorMessage().isEmpty(), "the scan reads: " + controller.errorMessage().toStdString());
    }

    std::optional<LibraryConsistencyIssue> issueOf(const std::string &format, const std::string &id)
    {
        const auto *model =
            qobject_cast<LibraryConsistencyIssueListModel *>(controller.property("issues").value<QAbstractItemModel *>());
        require(model != nullptr, "the issue list");
        for (const auto &issue : model->issues()) {
            for (const auto &track : issue.brokenGroup) {
                if (track.format == format && track.sourceId == id) {
                    return issue;
                }
            }
        }
        return std::nullopt;
    }

    QString catalog(const std::string &format) const { return format == "engine" ? stick.enginePath() : stick.pioneerPath(); }

    seabass::gui::SaveLoopResult save(const std::string &format, const LibraryConsistencyIssue &issue)
    {
        std::shared_ptr<seabass::gui::PendingChange> change;
        if (issue.kind == Kind::Repairable) {
            change = std::make_shared<seabass::gui::RepairIssueChange>(catalog(format), issue, 1);
        } else {
            change = std::make_shared<seabass::gui::DeleteOrphanChange>(catalog(format), issue);
        }
        return seabass::testing::saveChanges({change}, stick.pioneerPath(), stick.enginePath());
    }

    // The path of the row, empty where there is no such row.
    std::string pathOf(const std::string &format, const std::string &id) const
    {
        if (format == "onelibrary") {
            const std::string db = ol::OneLibraryCueWriter::dbPathFor(seabass::pathToUtf8(stick.pioneer));
            ol::SqlCipherLibrary lib;
            ol::SqlCipherDb conn(lib, db, /*readOnly=*/true);
            conn.exec(ol::oneLibraryKeyPragma(db));
            ol::SqlCipherStatement row(conn, "SELECT path FROM content WHERE content_id = " + id);
            return row.step() ? row.columnText(0) : std::string();
        }
        if (format == "engine") {
            const auto rows = seabass::testing::sqlRows(stick.db, "SELECT path FROM Track WHERE id = " + id);
            return rows.empty() ? std::string() : rows.front().front();
        }
        const seabass::infrastructure::rekordbox::PdbRowWriter pdb(pdbFile());
        for (const auto &row : pdb.trackPathRows()) {
            if (std::to_string(row.id) == id) {
                return row.filePath;
            }
        }
        return {};
    }

    std::string pdbFile() const { return seabass::pathToUtf8(stick.pioneer / "rekordbox" / "export.pdb"); }

    // The row `id` with the path `onStick`. In export.pdb a new row in its
    // place, with an id of its own: the writer takes no accent into a row that
    // is there. Nor does it add a name one accent apart from another, as
    // rekordbox may have: so it goes in with a grave accent, made acute after.
    void setPath(const std::string &format, std::string &id, const std::string &onStick)
    {
        const std::string name = onStick.substr(onStick.rfind('/') + 1);
        if (format == "onelibrary") {
            seabass::testing::execOnOneLibrary(root, "UPDATE content SET path = '" + onStick + "', fileName = '" + name
                                                         + "' WHERE content_id = " + id);
        } else if (format == "engine") {
            require(seabass::testing::sqlExec(stick.db, "UPDATE Track SET path = '.." + onStick + "', filename = '" + name
                                                            + "' WHERE id = " + id),
                    "Engine's row is pointed at " + onStick);
        } else {
            seabass::infrastructure::rekordbox::PdbRowWriter pdb(pdbFile());
            auto track = pdbTracks.at(id);
            track.pathOnStick = replaced(replaced(onStick, "\xc3\xb3", "\xc3\xb2"), "\xcc\x81", "\xcc\x80");
            pdb.removeTrack(static_cast<std::uint32_t>(std::stoul(id)));
            id = std::to_string(pdb.addTrack(track));
            require(pdb.commit(), "export.pdb is written");
            pdbTracks[id] = track;
            // UTF-16, low byte first.
            const std::string bytes = seabass::testing::fileBytes(seabass::pathFromUtf8(pdbFile()));
            const std::string acute = replaced(replaced(bytes, std::string("J\0\xf2\0g\0", 6), std::string("J\0\xf3\0g\0", 6)),
                                               std::string("o\0\0\x03g\0", 6), std::string("o\0\x01\x03g\0", 6));
            std::ofstream(seabass::pathFromUtf8(pdbFile()), std::ios::binary | std::ios::trunc) << acute;
            require(pathOf(format, id) == onStick, "export.pdb has " + onStick);
        }
    }

    // `count` rows without cues, all of one song named `title`.
    std::vector<std::string> rowsOf(const std::string &format, const std::string &title, int count)
    {
        std::vector<std::string> ids;
        if (format == "rekordbox") {
            seabass::infrastructure::rekordbox::PdbRowWriter pdb(pdbFile());
            for (int i = 0; i < count; ++i) {
                seabass::infrastructure::rekordbox::PdbRowWriter::NewTrack track;
                track.pathOnStick = "/Contents/placeholder " + title + std::to_string(i) + ".wav";
                track.title = title;
                track.artist = "Accent";
                track.durationSeconds = 200;
                track.date = "2026-12-27";
                ids.push_back(std::to_string(pdb.addTrack(track)));
                pdbTracks[ids.back()] = track;
            }
            require(pdb.commit(), "export.pdb is written");
            return ids;
        }
        const std::string limit = " LIMIT " + std::to_string(count);
        if (format == "engine") {
            for (const auto &row : seabass::testing::sqlRows(stick.db, "SELECT id FROM Track WHERE title NOT LIKE 'Accent%' AND"
                                                                       " coalesce(streamingSource, '') = '' ORDER BY id" + limit)) {
                ids.push_back(row.front());
            }
            for (const std::string &id : ids) {
                require(seabass::testing::sqlExec(stick.db, "UPDATE Track SET title = 'Accent " + title + "', artist = 'Accent', length = 200"
                                                            " WHERE id = " + id + "; UPDATE PerformanceData SET (quickCues, loops) ="
                                                            " (SELECT quickCues, loops FROM PerformanceData WHERE trackId = " + ids.front()
                                                            + ") WHERE trackId = " + id),
                        "Engine's rows are one song");
            }
        } else {
            const std::string db = ol::OneLibraryCueWriter::dbPathFor(seabass::pathToUtf8(stick.pioneer));
            {
                ol::SqlCipherLibrary lib;
                ol::SqlCipherDb conn(lib, db, /*readOnly=*/true);
                conn.exec(ol::oneLibraryKeyPragma(db));
                ol::SqlCipherStatement rows(conn, "SELECT content_id FROM content WHERE title NOT LIKE 'Accent%' ORDER BY content_id" + limit);
                while (rows.step()) {
                    ids.push_back(std::to_string(rows.columnInt64(0)));
                }
            }
            for (const std::string &id : ids) {
                seabass::testing::execOnOneLibrary(root, "UPDATE content SET title = 'Accent " + title + "', length = 200, artist_id_artist ="
                                                         " (SELECT artist_id_artist FROM content WHERE content_id = " + ids.front()
                                                         + "), analysisDataFilePath = '' WHERE content_id = " + id);
                seabass::testing::execOnOneLibrary(root, "DELETE FROM cue WHERE content_id = " + id);
            }
        }
        require(ids.size() == static_cast<std::size_t>(count), "enough rows in " + format);
        return ids;
    }
};

[[maybe_unused]] std::string notesOf(const seabass::gui::SaveLoopResult &saved)
{
    return saved.error.toStdString() + saved.notes.join(QStringLiteral("; ")).toStdString();
}

#if !defined(__APPLE__)
// On a Mac either form opens the file, and the entry is not missing.

// Both entries are of one song: repaired onto the one whose file it is.
void repairs(const fs::path &fixture, const std::string &format)
{
    Health health(fixture, "accent_twin_" + format);
    // The copy kept is the file one accent apart.
    auto song = health.rowsOf(format, "one", 2);
    health.setPath(format, song[0], stored("one"));
    health.setPath(format, song[1], listed("one"));
    seabass::testing::writeSilentWav(health.file(stored("one")), 44100, 1);
    // The copy kept has another name, and that file is another song's.
    auto copies = health.rowsOf(format, "two", 2);
    auto other = health.rowsOf(format, "three", 1);
    health.setPath(format, copies[0], "/Contents/kept two.wav");
    health.setPath(format, copies[1], listed("two"));
    health.setPath(format, other[0], stored("two"));
    seabass::testing::writeSilentWav(health.file("/Contents/kept two.wav"), 44100, 1);
    seabass::testing::writeSilentWav(health.file(stored("two")), 44100, 1);
    health.scan();

    auto issue = health.issueOf(format, song[1]);
    require(issue && issue->kind == Kind::Repairable && issue->survivor && issue->survivor->sourceId == song[0],
            format + ": the missing entry is to be repaired onto the other");
    auto saved = health.save(format, *issue);
    check(saved.error.isEmpty() && saved.notes.isEmpty() && health.pathOf(format, song[1]).empty() && !health.pathOf(format, song[0]).empty(),
          format + ": the repair takes the missing entry and keeps the other: " + notesOf(saved));
    check(fs::exists(health.file(stored("one"))), format + ": and the file");

    issue = health.issueOf(format, copies[1]);
    require(issue && issue->kind == Kind::Repairable && issue->survivor && issue->survivor->sourceId == copies[0],
            format + ": repaired onto a copy of another name");
    // The entry whose file it is points elsewhere now: nobody's file.
    health.setPath(format, other[0], "/Contents/elsewhere two.wav");
    saved = health.save(format, *issue);
    check(saved.error.isEmpty() && !health.pathOf(format, copies[1]).empty()
              && saved.notes.join(QString()).contains(QStringLiteral("differs only in how an accented letter")),
          format + ": with no entry for that file the repair is left alone: " + notesOf(saved));
    // Only the missing entry itself names it by now, which makes it no other
    // entry's file. (An entry of export.pdb gets another id here.)
    if (format != "rekordbox") {
        health.setPath(format, copies[1], stored("two"));
        saved = health.save(format, *issue);
        check(saved.error.isEmpty() && !health.pathOf(format, copies[1]).empty()
                  && saved.notes.join(QString()).contains(QStringLiteral("differs only in how an accented letter")),
              format + ": an entry pointed at the file since is left alone: " + notesOf(saved));
        health.setPath(format, copies[1], listed("two"));
    }
    health.setPath(format, other[0], stored("two"));
    saved = health.save(format, *issue);
    check(saved.error.isEmpty() && saved.notes.isEmpty() && health.pathOf(format, copies[1]).empty()
              && !health.pathOf(format, copies[0]).empty() && !health.pathOf(format, other[0]).empty(),
          format + ": with it the repair is done, and both others stay: " + notesOf(saved));
}

// A library that cannot be read by the save: left alone, and that is why.
void unreadAtSave(const fs::path &fixture, const std::string &format)
{
    Health health(fixture, "accent_twin_unread_" + format);
    auto song = health.rowsOf(format, "one", 2);
    health.setPath(format, song[0], stored("one"));
    health.setPath(format, song[1], listed("one"));
    seabass::testing::writeSilentWav(health.file(stored("one")), 44100, 1);
    health.scan();
    const auto issue = health.issueOf(format, song[1]);
    require(issue && issue->kind == Kind::Repairable, format + ": to be repaired");
    const fs::path database = format == "engine"
                                  ? seabass::pathFromUtf8(health.stick.db)
                                  : seabass::pathFromUtf8(ol::OneLibraryCueWriter::dbPathFor(seabass::pathToUtf8(health.stick.pioneer)));
    std::ofstream(database, std::ios::binary | std::ios::trunc) << std::string(8192, 'x');
    const auto saved = health.save(format, *issue);
    check(saved.notes.join(QString()).contains(QStringLiteral("the library could not be read again")),
          format + ": the note says that the library could not be read: " + notesOf(saved));
}

// The other entry is another song: the missing one is deleted.
void deletes(const fs::path &fixture)
{
    const std::string format = "onelibrary";
    Health health(fixture, "accent_twin_delete");
    auto lost = health.rowsOf(format, "lost", 1);
    auto other = health.rowsOf(format, "other", 2);
    health.setPath(format, lost[0], "/Contents/Jo\xcc\x81ga J\xc3\xb3ga.wav");
    health.setPath(format, other[0], "/Contents/J\xc3\xb3ga J\xc3\xb3ga.wav");
    health.setPath(format, other[1], "/Contents/Jo\xcc\x81ga Jo\xcc\x81ga.wav");
    // Two files one accent apart, each with its entry.
    seabass::testing::writeSilentWav(health.file("/Contents/J\xc3\xb3ga J\xc3\xb3ga.wav"), 44100, 1);
    seabass::testing::writeSilentWav(health.file("/Contents/Jo\xcc\x81ga Jo\xcc\x81ga.wav"), 44100, 1);
    health.scan();
    const auto issue = health.issueOf(format, lost[0]);
    require(issue && issue->kind == Kind::Missing, "the entry is missing");

    for (std::string &one : other) {
        const std::string path = health.pathOf(format, one);
        health.setPath(format, one, "/Contents/elsewhere.wav");
        const auto saved = health.save(format, *issue);
        check(saved.error.isEmpty() && !health.pathOf(format, lost[0]).empty()
                  && saved.notes.join(QString()).contains(QStringLiteral("differs only in how an accented letter")),
              "one of the two files has no entry any more, so nothing is deleted: " + notesOf(saved));
        health.setPath(format, one, path);
    }
    const auto saved = health.save(format, *issue);
    check(saved.error.isEmpty() && saved.notes.isEmpty() && health.pathOf(format, lost[0]).empty()
              && !health.pathOf(format, other[0]).empty() && !health.pathOf(format, other[1]).empty(),
          "the missing entry is deleted, and the others stay: " + notesOf(saved));
}
#endif

// A missing entry beside another of the song that is in doubt.
void held(const fs::path &fixture)
{
    const std::string format = "onelibrary";
    Health health(fixture, "accent_twin_held");
    auto song = health.rowsOf(format, "held", 2);
    health.setPath(format, song[0], "/Contents/missing.wav");
    const auto isHeld = [&](const std::string &why, const std::string &what) {
        health.scan();
        const auto issue = health.issueOf(format, song[0]);
        check(issue && issue->kind == Kind::Held && issue->heldBack.find(why) != std::string::npos,
              what + ": the missing entry is held, and why: " + (issue ? issue->heldBack : "not listed"));
        check(!health.issueOf(format, song[1]), what + ": the other is not listed as missing");
    };
#if !defined(__APPLE__)
    health.setPath(format, song[1], listed("held"));
    seabass::testing::writeSilentWav(health.file(stored("held")), 44100, 1);
    isHeld("differs only in how an accented letter is written", "a file under the other accent form");
#endif
    health.setPath(format, song[1], "/Contents/other.wav");
    seabass::testing::writeSilentWav(health.file("/Contents/other.wav"), 44100, 1);
    seabass::infrastructure::pathUnreadableForTesting = [&](std::string_view of, std::string_view id) {
        return of == format && id == song[1];
    };
    isHeld("could not be read", "a path that could not be read");
    seabass::infrastructure::pathUnreadableForTesting = nullptr;
}

}  // namespace

int main(int argc, char **argv)
{
    seabass::tests::assumeNothingElseRunning();
    QGuiApplication app(argc, argv);
    require(argc == 2, "the fixture library is named");
    const fs::path fixture = seabass::pathFromUtf8(argv[1]);
#if !defined(__APPLE__)
    for (const char *format : {"onelibrary", "engine", "rekordbox"}) {
        repairs(fixture, format);
    }
    for (const char *format : {"onelibrary", "engine"}) {
        unreadAtSave(fixture, format);
    }
    deletes(fixture);
#endif
    held(fixture);
    return failed == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
