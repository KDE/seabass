// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// The playlist changes of a save share one export.pdb writer whose rows are
// held and written once (sharedPdbRows()). Before that, every change opened
// and committed a writer of its own, and that is the file a save has to
// leave.
//
// 1. Saves of several playlist changes, on a copy of the anonymized
//    fixture's rekordbox library: each change in a save of its own, and all
//    of them in one save. The app's reader reads the same playlists from
//    both export.pdb files. They are the same bytes too, the sequence
//    numbers included, unless one save writes a whole playlist more than
//    once: it then uses the rows it added again (#599), and the file is no
//    larger than the other. The saves: remove A then add B to one playlist;
//    add then remove one track; reorder then add; delete a playlist and
//    create one of its name; rename then add; add two at the top; changes
//    to two playlists whose entries share a page; a playlist created and
//    300 tracks added to it (new pages started), one taken out again.
//    1b. A hundred tracks taken out of one playlist in one save, then a new
//       order: one new page in export.pdb (#599). The same with a change
//       between them that deletes a track through a writer of its own. And
//       with no room for the playlist: the save goes back whole.
// 2. On a stick with the same playlists in all three libraries (rekordbox's
//    own 3-folder.pdb, OneLibrary and Engine made to match):
//    a. a save of Browse's edits (rename, move, remove, delete, add at a
//       place) with a change between them that opens export.pdb itself:
//       that change sees the rows held before it, and the playlists end the
//       same in all three libraries, and in export.pdb the same as after
//       the same changes saved one by one;
//    b. the held rows not written, for each of the three reasons the writer
//       gives (the file changed since it was read, the edited copy does not
//       read back, the write fails): the save says which and names the
//       change whose rows were held, before a change that never ran or at
//       the end, and goes back whole without rolling back a change that was
//       not open;
//    c. a change that fails after it changed the held rows: nothing of the
//       save reaches the file, and the next save works;
//    d. a cancel with rows held: the changes before it land;
//    e. Undo Last Save after a save made only of changes that share the
//       rows: the stick as it was;
//    f. after a save that went back, landing the held rows again is a
//       no-op: the writers they were in are gone;
//    g. a removal, a move, an add at a place, another removal and another
//       move on one playlist in one save: the same order in all three
//       libraries, the playlist written anew once in export.pdb, and Undo
//       Last Save gives its bytes back; a removal and then the playlist's
//       delete: gone from all three, no row of it left.
// 3. A save made of playlist edits alone builds exportLibrary.db and m.db on
//    a scratch copy and puts each on the stick whole, whatever the number of
//    edits (FormatWriteSession, sharedOneLibraryWriter()):
//    a. adds, a move, a remove and a create in one save: both copies taken
//       and committed, the playlists alike in all three libraries, and no
//       -wal, -shm or -journal left beside either database;
//    b. Undo Last Save after it: all three catalogs the bytes they were;
//    c. a change that wrote both copies and then fails: the save goes back
//       whole, the three catalogs the bytes they were, nothing beside them;
//    d. one add takes the copies too; a save that also holds a OneLibrary
//       change that is not a playlist edit writes exportLibrary.db in place;
//    e. a change that opens the save's OneLibrary writer on the stick's own
//       file without declaring OneLibrary (a rekordbox restore does), then
//       a OneLibrary playlist add: no copy taken, the add in the live file
//       (and the rating the restore writes);
//    f. a log appearing beside the live exportLibrary.db during the save:
//       the copy is not put over it, and what the save wrote goes back,
//       m.db (whose copy was already committed) included. The log is the
//       other program's and stays (#271);
//    g. a copy that cannot be folded into one file (a reader holds a read
//       transaction on it): refused, and the save goes back whole;
//    h. the restore of e after the add: it gets the add's writer on the
//       copy, and the copy put on the stick holds its rating and the add;
//    i. the copy's writer dropped mid-save (a change meets a damaged Engine
//       row and is skipped), then a restore writes the live file: the copy
//       is not put over that write, and the save goes back whole;
//    j. a -journal left beside m.db: Engine written directly, no copy;
//    k. frames in the live exportLibrary.db's -wal: OneLibrary written
//       directly, no copy;
//    l. one add against an m.db too large for it to pay for a copy: Engine
//       written directly;
//    m. the live m.db written beside the save, no log left: the copy is not
//       put over it, m.db stays as the other program wrote it (#271) and
//       the rest goes back;
//    n. to s. the measured route, and the undo copy taken alongside;
//    t. that copy meeting a file another program has open: taken again on
//       the save's own thread; u. changed by that program before: left;
//    v. what waited for an open file is not measured as the stick's speed;
//    w. let go of with another time on the same bytes: the save goes on;
//    x. with other bytes of the same size, then or before the save put its
//    own copy aside: left;
//    y. rows landing between two changes wait for the undo copy alongside;
//    z. export.pdb changed while its landing waited is named as changed.

#include <algorithm>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <djinterop/djinterop.hpp>

#include "application/ports/cancellation_token.hpp"
#include "application/ports/progress_reporter.hpp"
#include "gui/edit/changes/change_helpers.hpp"
#include "gui/edit/changes/playlist_edit_changes.hpp"
#include "gui/edit/save_context.hpp"
#include "gui/edit/save_loop.hpp"
#include "gui/qt_path.hpp"
#include "infrastructure/backup/stick_locks.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/engine/engine_blob_check.hpp"
#include "infrastructure/engine/engine_import_state.hpp"
#include "infrastructure/engine/engine_playlists.hpp"
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "infrastructure/onelibrary/onelibrary_key.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"
#include "infrastructure/rekordbox/pdb_row_writer.hpp"
#include "infrastructure/unreadable_for_testing.hpp"
#include "infrastructure/work_counters.hpp"
#include "engine_change_fixture.hpp"
#include "fixture_copy.hpp"
#include "scratch_path.hpp"

// After the project's headers: sqlcipher_dyn.hpp (through the OneLibrary
// writer) declares names sqlite3.h defines as macros.
#include <sqlite3.h>

using namespace seabass;
using namespace seabass::gui;
namespace fs = std::filesystem;
using infrastructure::rekordbox::PdbRowWriter;

namespace
{

// A path a hook is given, by `/` or by `\`: the same file on Windows.
bool isFile(const std::string &path, const fs::path &file)
{
    return fs::path(pathFromUtf8(path)) == file;
}

const QStringList RekordboxOnly{QStringLiteral("rekordbox")};
const QStringList All{QStringLiteral("rekordbox"), QStringLiteral("onelibrary"), QStringLiteral("engine")};

using Changes = std::vector<std::shared_ptr<PendingChange>>;

SaveLoopResult save(const Changes &changes, const QString &pioneer, const QString &engine,
                    SaveContext::WriteMeasurements *measured = nullptr)
{
    application::CancellationToken token;
    SaveContext ctx(token, application::NullProgressReporter::instance(), nullptr, pioneer, engine);
    SaveLoopResult result = runSaveLoop(changes, ctx);
    if (measured) {
        *measured = ctx.writeMeasurements();
    }
    return result;
}

void requireSaved(const SaveLoopResult &saved)
{
    if (!saved.error.isEmpty()) {
        std::cerr << "save: " << saved.error.toStdString() << "\n";
    }
    assert(saved.error.isEmpty());
}

// The file with every sequence number zeroed: the header's and each page's.
std::string withoutSequences(std::string pdb)
{
    const size_t lenPage = static_cast<unsigned char>(pdb[4]) | (static_cast<unsigned char>(pdb[5]) << 8);
    for (size_t at : {size_t(20)}) {
        std::fill_n(pdb.begin() + static_cast<std::ptrdiff_t>(at), 4, '\0');
    }
    for (size_t base = 0; base + lenPage <= pdb.size(); base += lenPage) {
        std::fill_n(pdb.begin() + static_cast<std::ptrdiff_t>(base + 16), 4, '\0');
    }
    return pdb;
}

// What the app's reader says of every playlist: its name and its files in
// their order, each from the stick's root.
std::map<std::string, std::vector<std::string>> playlistsRead(const fs::path &pioneer)
{
    const std::string root = pathToUtf8(pioneer.parent_path());
    std::map<std::string, std::vector<std::pair<int, std::string>>> at;
    for (const auto &t : infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(pioneer)).readAll()) {
        assert(t.filePath.rfind(root, 0) == 0);
        for (const auto &p : t.playlists) {
            at[p.name].emplace_back(p.position, t.filePath.substr(root.size()));
        }
    }
    std::map<std::string, std::vector<std::string>> read;
    for (auto &[name, entries] : at) {
        std::sort(entries.begin(), entries.end());
        for (const auto &[position, file] : entries) {
            read[name].push_back(file);
        }
    }
    return read;
}

std::string exportPdbOf(const fs::path &pioneer)
{
    return testing::fileBytes(pioneer / "rekordbox" / "export.pdb");
}

// Whether `saved`, one save of several changes to `original`, differs from
// `each`, the same changes saved one by one, in the playlist entries alone,
// and those pages add up: a changed count, or a page of another table, the
// reader would not notice. Says on stderr what is wrong.
bool onlyEntriesDiffer(const std::string &saved, const std::string &each, const std::string &original)
{
    const auto number = [](const std::string &b, size_t at, int bytes) {
        std::uint32_t v = 0;
        for (int i = bytes - 1; i >= 0; --i) {
            v = v << 8 | static_cast<unsigned char>(b[at + static_cast<size_t>(i)]);
        }
        return v;
    };
    const size_t lenPage = number(saved, 4, 4);
    const auto isEntries = [&](const std::string &b, size_t base) {
        return base > 0 && base + lenPage <= b.size() && number(b, base + 8, 4) == 8;
    };
    // The header page, but for the next unused page and the entries' table.
    const auto header = [&](std::string page) {
        std::fill_n(page.begin() + 12, 4, '\0');
        for (std::uint32_t t = 0; t < number(page, 8, 4); ++t) {
            if (number(page, 28 + 16 * t, 4) == 8) {
                std::fill_n(page.begin() + 28 + 16 * static_cast<std::ptrdiff_t>(t), 16, '\0');
            }
        }
        return page;
    };
    // How many rows more a data page says it has than are present: not none
    // on every page the fixture came with.
    const auto countedTooMany = [&](const std::string &b, size_t base) {
        const std::uint32_t word = number(b, base + 24, 4);
        int present = 0;
        for (std::uint32_t r = 0; r < (word & 0x1FFF); ++r) {
            present += static_cast<int>(number(b, base + lenPage - (r / 16) * 0x24 - 4, 2) >> (r % 16) & 1);
        }
        return static_cast<int>(word >> 13 & 0x7FF) - present;
    };
    bool fine = header(saved.substr(0, lenPage)) == header(each.substr(0, lenPage));
    if (!fine) {
        std::cerr << "    the header page differs\n";
    }
    int entriesPages = 0;
    for (size_t base = lenPage; base + lenPage <= std::max(saved.size(), each.size()); base += lenPage) {
        if (!isEntries(saved, base) && !isEntries(each, base)
            && (base + lenPage > saved.size() || base + lenPage > each.size()
                    ? std::max(saved, each, [](const auto &a, const auto &b) { return a.size() < b.size(); })
                              .compare(base, lenPage, std::string(lenPage, '\0')) != 0
                    : saved.compare(base, lenPage, each, base, lenPage) != 0)) {
            std::cerr << "    page " << base / lenPage << ", not of the playlist entries, differs\n";
            fine = false;
        }
        if (!isEntries(saved, base) || (static_cast<unsigned char>(saved[base + 27]) & 0x40) != 0) {
            continue;
        }
        ++entriesPages;
        const std::uint32_t offsets = number(saved, base + 24, 4) & 0x1FFF;
        const std::uint32_t taken = number(saved, base + 30, 2) + (offsets + 15) / 16 * 4 + offsets * 2;
        if (countedTooMany(saved, base) != (isEntries(original, base) ? countedTooMany(original, base) : 0)
            || number(saved, base + 28, 2) + taken != lenPage - 40) {
            std::cerr << "    page " << base / lenPage << " of the playlist entries does not add up\n";
            fine = false;
        }
    }
    return fine && entriesPages > 0;
}

// A stick holding the fixture's rekordbox library and nothing else.
fs::path rekordboxStick(const fs::path &fixture, const std::string &name)
{
    const fs::path root = testing::scratchRoot() / name;
    fs::remove_all(root);
    fs::create_directories(root);
    std::error_code ec;
    testing::copyPioneerFixture(fixture / "rekordbox", root / "PIONEER", ec);
    if (ec) {
        std::cerr << "the fixture was not copied to " << pathToUtf8(root) << ": " << ec.message() << "\n";
    }
    assert(!ec);
    fs::remove(root / "PIONEER" / "rekordbox" / "exportLibrary.db");
    fs::remove(root / "PIONEER" / "rekordbox" / "exportLibrary.db-wal");
    return root;
}

// The fixture's track files, from the stick's root, and its top-level
// playlists by size, with their tracks' files.
struct Library
{
    std::vector<std::string> files;
    std::vector<std::pair<std::string, std::vector<std::string>>> playlists;
};
Library libraryOf(const fs::path &stick)
{
    Library library;
    PdbRowWriter w(pathToUtf8(stick / "PIONEER" / "rekordbox" / "export.pdb"));
    std::map<std::uint32_t, std::string> fileOf;
    for (const auto &row : w.trackPathRows()) {
        fileOf[row.id] = row.filePath.substr(1);
        library.files.push_back(fileOf[row.id]);
    }
    // Only names the top level holds once: a change names a playlist by
    // its path, and refuses one that names several.
    std::map<std::string, int> named;
    for (const auto &n : w.playlistTree()) {
        named[n.name] += n.parentId == 0 ? 1 : 0;
    }
    for (const auto &n : w.playlistTree()) {
        if (n.parentId == 0 && !n.isFolder && named[n.name] == 1) {
            std::vector<std::string> files;
            for (const std::uint32_t id : w.playlistTrackIds(n.id)) {
                files.push_back(fileOf.at(id));
            }
            library.playlists.emplace_back(n.name, files);
        }
    }
    std::stable_sort(library.playlists.begin(), library.playlists.end(),
                     [](const auto &a, const auto &b) { return a.second.size() > b.second.size(); });
    return library;
}

// A change of the test's own that shares the held rows: `act` runs with
// the save's writer and says whether the change succeeded.
class Sharing : public PendingChange
{
public:
    Sharing(QString pioneer, QString name, std::function<bool(SaveContext &, FormatWriteSession &, PdbRowWriter &)> act)
        : m_pioneer(std::move(pioneer)), m_name(std::move(name)), m_act(std::move(act))
    {
    }
    QString id() const override { return QStringLiteral("test:") + m_name; }
    QString description() const override { return m_name; }
    QString unit() const override { return QStringLiteral("edits"); }
    QStringList formatsTouched() const override { return RekordboxOnly; }
    std::vector<BackupTarget> filesToBackup(SaveContext &) const override
    {
        return {{pathToUtf8(pathFromUtf8(m_pioneer.toStdString()) / "rekordbox" / "export.pdb"), "test-sharing"}};
    }
    bool sharesHeldWrites() const override { return true; }
    ChangeOutcome apply(SaveContext &ctx) override
    {
        FormatWriteSession &session = sharedFormatWriteSession(ctx, "rekordbox", m_pioneer.toStdString(), 1, "test-sharing");
        if (!m_act(ctx, session, sharedPdbRows(ctx, session))) {
            return ChangeOutcome::failure(m_name + QStringLiteral(" failed on purpose"));
        }
        return ChangeOutcome::success();
    }

private:
    QString m_pioneer;
    QString m_name;
    std::function<bool(SaveContext &, FormatWriteSession &, PdbRowWriter &)> m_act;
};

// A change that opens export.pdb with a writer of its own, as most changes
// other than the playlist edits and the import do: `act` reads and writes
// through it, and says whether it found what it expected.
class OpensItself : public PendingChange
{
public:
    OpensItself(QString pioneer, std::function<bool(PdbRowWriter &)> act, bool *ran)
        : m_pioneer(std::move(pioneer)), m_act(std::move(act)), m_ran(ran)
    {
    }
    QString id() const override { return QStringLiteral("test:opens-itself"); }
    QString description() const override { return QStringLiteral("Opens export.pdb itself"); }
    QString unit() const override { return QStringLiteral("edits"); }
    QStringList formatsTouched() const override { return RekordboxOnly; }
    std::vector<BackupTarget> filesToBackup(SaveContext &) const override
    {
        return {{pathToUtf8(pathFromUtf8(m_pioneer.toStdString()) / "rekordbox" / "export.pdb"), "test-own"}};
    }
    ChangeOutcome apply(SaveContext &ctx) override
    {
        *m_ran = true;
        FormatWriteSession &session = sharedFormatWriteSession(ctx, "rekordbox", m_pioneer.toStdString(), 1, "test-own");
        PdbRowWriter rows(pathToUtf8(pathFromUtf8(session.writeRoot()) / "rekordbox" / "export.pdb"));
        if (!m_act(rows)) {
            return ChangeOutcome::failure(QStringLiteral("export.pdb is not as the changes before left it"));
        }
        if (rows.hasEdits() && !rows.commit()) {
            return ChangeOutcome::failure(QString::fromStdString(rows.commitRefusal()));
        }
        session.noteItemApplied();
        return ChangeOutcome::success();
    }

private:
    QString m_pioneer;
    std::function<bool(PdbRowWriter &)> m_act;
    bool *m_ran;
};

// The stick of playlist_edit_changes_test: rekordbox's own 3-folder.pdb
// (Q1 with a01..a05, folder F1 holding F1A with b01 and c01), OneLibrary
// and Engine made to hold the same.
struct File
{
    const char *relative;  // under the stick's Contents/
};
const File A01{"Tone Artist 01/Tone Album 01/a01.mp3"};
const File A02{"Tone Artist 02/Tone Album 02/a02.mp3"};
const File A03{"Tone Artist 03/Tone Album 03/a03.mp3"};
const File A04{"Tone Artist 04/Tone Album 04/a04.mp3"};
const File A05{"Tone Artist 05/Tone Album 01/a05.mp3"};
const File B01{"Nouvel Artiste/Nouvel Album/b01.mp3"};
const File C01{"Tone Artist 01/Tone Album 01/c01.mp3"};
const File A10{"Tone Artist 05/Tone Album 02/a10.mp3"};

struct ThreeStick
{
    fs::path root;
    fs::path pioneer;
    fs::path library;
    std::map<std::string, std::int64_t> engineId;  // by relative path
    QString pioneerQ() const { return pathToQString(pioneer); }
    QString libraryQ() const { return pathToQString(library); }
    // In the system's separators, as the readers give a file (#208).
    std::string file(const File &f) const { return pathToUtf8((root / "Contents" / f.relative).make_preferred()); }
};

ThreeStick threeStick(const fs::path &pdbFixtures, const fs::path &olFixture, const std::string &name)
{
    ThreeStick s;
    s.root = testing::scratchRoot() / name;
    fs::remove_all(s.root);
    s.pioneer = s.root / "PIONEER";
    s.library = s.root / "Engine Library";
    fs::create_directories(s.pioneer / "rekordbox");
    fs::copy_file(pdbFixtures / "3-folder.pdb", s.pioneer / "rekordbox" / "export.pdb");
    for (const char *db : {"exportLibrary.db", "exportLibrary.db-wal"}) {
        fs::copy_file(olFixture / "0-base" / "PIONEER" / "rekordbox" / db, s.pioneer / "rekordbox" / db);
    }
    {
        infrastructure::onelibrary::OneLibraryCueWriter w(pathToUtf8(s.pioneer));
        w.createPlaylist("", "Q1", false);
        for (const File &f : {A01, A02, A03, A04, A05}) {
            w.addToPlaylist("Q1", s.file(f));
        }
        w.createPlaylist("", "F1", true);
        w.createPlaylist("F1", "F1A", false);
        w.addToPlaylist("F1/F1A", s.file(B01));
        w.addToPlaylist("F1/F1A", s.file(C01));
    }
    {
        auto db = djinterop::engine::create_database(pathToUtf8(s.library));
        auto q1 = db.create_root_playlist("Q1");
        auto f1 = db.create_root_playlist("F1");
        auto f1a = f1.create_sub_playlist("F1A");
        for (const File &f : {A01, A02, A03, A04, A05, B01, C01, A10}) {
            djinterop::track_snapshot snapshot;
            snapshot.relative_path = std::string("../Contents/") + f.relative;
            auto t = db.create_track(snapshot);
            s.engineId[f.relative] = t.id();
            if (std::string(f.relative).find("b01") != std::string::npos || std::string(f.relative).find("c01") != std::string::npos) {
                f1a.add_track_back(t);
            } else if (std::string(f.relative).find("a10") == std::string::npos) {
                q1.add_track_back(t);
            }
        }
    }
    return s;
}

// A playlist's files in their order, in each of the three libraries; a
// library without the playlist gives {"<none>"}.
struct InThree
{
    std::vector<std::string> rekordbox;
    std::vector<std::string> oneLibrary;
    std::vector<std::string> engine;
    bool operator==(const InThree &) const = default;
};
InThree playlistInThree(const ThreeStick &s, const std::string &path)
{
    InThree in;
    {
        PdbRowWriter rows(pathToUtf8(s.pioneer / "rekordbox" / "export.pdb"));
        std::map<std::uint32_t, std::string> fileOf;
        for (const auto &row : rows.trackPathRows()) {
            fileOf[row.id] = pathToUtf8(pathFromUtf8(row.filePath).filename());
        }
        std::optional<std::uint32_t> node;
        std::uint32_t parent = 0;
        size_t start = 0;
        while (start <= path.size()) {
            const size_t slash = path.find('/', start);
            const std::string part = path.substr(start, slash == std::string::npos ? std::string::npos : slash - start);
            node.reset();
            for (const auto &n : rows.playlistTree()) {
                if (n.parentId == parent && n.name == part) {
                    node = n.id;
                }
            }
            if (!node || slash == std::string::npos) {
                break;
            }
            parent = *node;
            start = slash + 1;
        }
        if (!node) {
            in.rekordbox = {"<none>"};
        } else {
            for (const std::uint32_t id : rows.playlistTrackIds(*node)) {
                in.rekordbox.push_back(fileOf.at(id));
            }
        }
    }
    infrastructure::onelibrary::OneLibraryCueWriter w(pathToUtf8(s.pioneer));
    std::map<std::int64_t, std::string> contentFile;
    for (const auto &[id, file] : w.contentPaths()) {
        contentFile[id] = pathToUtf8(pathFromUtf8(file).filename());
    }
    if (w.playlistCountAtPath(path) == 0) {
        in.oneLibrary = {"<none>"};
    } else {
        auto content = w.playlistContent(path);
        std::sort(content.begin(), content.end(), [](const auto &a, const auto &b) { return a.second < b.second; });
        for (const auto &[id, number] : content) {
            in.oneLibrary.push_back(contentFile.at(id));
        }
    }
    std::map<std::int64_t, std::string> engineFile;
    for (const auto &[relative, id] : s.engineId) {
        engineFile[id] = pathToUtf8(pathFromUtf8(relative).filename());
    }
    auto db = djinterop::engine::load_database(pathToUtf8(s.library));
    std::optional<djinterop::playlist> list;
    size_t start = 0;
    while (start <= path.size()) {
        const size_t slash = path.find('/', start);
        const std::string part = path.substr(start, slash == std::string::npos ? std::string::npos : slash - start);
        list = list ? list->sub_playlist_by_name(part) : db.root_playlist_by_name(part);
        if (!list || slash == std::string::npos) {
            break;
        }
        start = slash + 1;
    }
    if (!list) {
        in.engine = {"<none>"};
    } else {
        for (const auto &t : list->tracks()) {
            in.engine.push_back(engineFile.at(t.id()));
        }
    }
    return in;
}

std::string logOf(const fs::path &root)
{
    std::error_code ec;
    return fs::exists(root / "Seabass" / "seabass.log", ec) ? testing::fileBytes(root / "Seabass" / "seabass.log") : std::string();
}

fs::path oneLibraryDb(const ThreeStick &s)
{
    return s.pioneer / "rekordbox" / "exportLibrary.db";
}
fs::path engineDb(const ThreeStick &s)
{
    return s.library / "Database2" / "m.db";
}

// The sidecars beside the stick's two SQLite databases, by name.
std::vector<std::string> sidecarsOf(const ThreeStick &s)
{
    std::vector<std::string> there;
    for (const fs::path &db : {oneLibraryDb(s), engineDb(s)}) {
        for (const char *suffix : {"-wal", "-shm", "-journal"}) {
            std::error_code ec;
            if (fs::exists(pathFromUtf8(pathToUtf8(db) + suffix), ec)) {
                there.push_back(pathToUtf8(db.filename()) + suffix);
            }
        }
    }
    return there;
}

// The stick's OneLibrary database as one file, the state a save that wrote
// it leaves: the fixture carries a -wal, and a database with a log beside it
// is written in place (FormatWriteSession).
void foldOneLibrary(const ThreeStick &s)
{
    infrastructure::onelibrary::OneLibraryCueWriter::foldLogOf(pathToUtf8(oneLibraryDb(s)));
    if (!sidecarsOf(s).empty()) {
        for (const auto &f : sidecarsOf(s)) {
            std::cerr << "left beside: " << f << "\n";
        }
    }
    assert(sidecarsOf(s).empty() && "precondition: both databases one file");
}

// The stick made in the state a save leaves it in: Engine's import record
// level with export.pdb. The fixture's is not, so any save, Undo Last
// Save included, levels it (keepImportLevel()), and the Undo would not
// end on the bytes the save started from.
void levelImportRecord(const ThreeStick &s)
{
    namespace engine = infrastructure::engine;
    const auto state = engine::readRekordboxImportState(pathToUtf8(s.library), pathToUtf8(s.pioneer),
                                                        infrastructure::ReadFor::Writing);
    assert(state.error.empty() && state.hasEngineLibrary && state.hasRekordboxLibrary);
    std::string error;
    assert(engine::markRekordboxLibraryImported(pathToUtf8(s.library), state.librarySequence, &error) && error.empty());
    assert(sidecarsOf(s).empty());
}

struct Catalogs
{
    std::string pdb;
    std::string oneLibrary;
    std::string engine;
    bool operator==(const Catalogs &) const = default;
};
Catalogs catalogsOf(const ThreeStick &s)
{
    return {exportPdbOf(s.pioneer), testing::fileBytes(oneLibraryDb(s)), testing::fileBytes(engineDb(s))};
}

// A playlist edit of the test's own that writes OneLibrary and Engine as the
// real ones do, through the save's shared writer and session, and then fails.
class WritesThenFails : public PendingChange
{
public:
    explicit WritesThenFails(const ThreeStick &s) : m_pioneer(pathToUtf8(s.pioneer)), m_library(pathToUtf8(s.library)) {}
    QString id() const override { return QStringLiteral("test:writes-then-fails"); }
    QString description() const override { return QStringLiteral("Writes both databases, then fails"); }
    QString unit() const override { return QStringLiteral("edits"); }
    QStringList formatsTouched() const override { return {QStringLiteral("onelibrary"), QStringLiteral("engine")}; }
    QString playlistEdited() const override { return QStringLiteral("Ghost"); }
    bool writesRows() const override { return false; }  // playlist tables only, like the real playlist edits
    std::vector<BackupTarget> filesToBackup(SaveContext &) const override
    {
        return {{infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(m_pioneer), "test-fails"},
                {pathToUtf8(pathFromUtf8(m_library) / "Database2" / "m.db"), "test-fails"}};
    }
    ChangeOutcome apply(SaveContext &ctx) override
    {
        ctx.backupOnce(infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(m_pioneer), "test-fails");
        sharedOneLibraryWriter(ctx, m_pioneer).createPlaylist("", "Ghost", false);
        FormatWriteSession &engine = sharedFormatWriteSession(ctx, "engine", m_library, 1, "test-fails");
        infrastructure::engine::createEnginePlaylist(engine.writeRoot(), std::vector<std::string>{"Ghost"});
        engine.noteItemApplied();
        return ChangeOutcome::failure(QStringLiteral("failed on purpose after writing"));
    }

private:
    std::string m_pioneer;
    std::string m_library;
};

// A OneLibrary change that is not a playlist edit, and writes nothing.
class NotAPlaylistEdit : public PendingChange
{
public:
    QString id() const override { return QStringLiteral("test:not-a-playlist-edit"); }
    QString description() const override { return QStringLiteral("Not a playlist edit"); }
    QString unit() const override { return QStringLiteral("edits"); }
    QStringList formatsTouched() const override { return {QStringLiteral("onelibrary")}; }
    std::vector<BackupTarget> filesToBackup(SaveContext &) const override { return {}; }
    ChangeOutcome apply(SaveContext &) override { return ChangeOutcome::success(); }
};

// What RestoreMetadataChange does with a rekordbox restore: declares only
// rekordbox, and opens the save's OneLibrary writer on the stick's own
// exportLibrary.db (realStickRoot given) to mirror into it. With a file
// named, it writes that file's rating through the writer it got, as a
// restore writes the backed-up ratings. Which database that writer was on
// is kept for the case to look at: a writer already open under the key
// (one a playlist add made on the scratch copy) is the one it gets.
class OpensLiveWriter : public PendingChange
{
public:
    explicit OpensLiveWriter(const ThreeStick &s, std::string ratedFile = {}, int stars = 0)
        : m_pioneer(pathToUtf8(s.pioneer)), m_stick(pathToUtf8(s.root)), m_ratedFile(std::move(ratedFile)), m_stars(stars)
    {
    }
    QString id() const override { return QStringLiteral("test:opens-live-writer"); }
    QString description() const override { return QStringLiteral("Opens the live OneLibrary writer"); }
    QString unit() const override { return QStringLiteral("edits"); }
    QStringList formatsTouched() const override { return {QStringLiteral("rekordbox")}; }
    std::vector<BackupTarget> filesToBackup(SaveContext &) const override
    {
        return {{infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(m_pioneer), "test-restore"}};
    }
    ChangeOutcome apply(SaveContext &ctx) override
    {
        ctx.backupOnce(infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(m_pioneer), "test-restore");
        auto &writer = sharedOneLibraryWriter(ctx, m_pioneer, m_stick);
        m_wroteOn = writer.dbPath();
        (void)writer.contentPaths();
        if (!m_ratedFile.empty()) {
            writer.writeAnnotationForPath(m_ratedFile, m_stars, std::nullopt);
        }
        return ChangeOutcome::success();
    }
    const std::string &wroteOn() const { return m_wroteOn; }

private:
    std::string m_pioneer;
    std::string m_stick;
    std::string m_ratedFile;
    int m_stars;
    std::string m_wroteOn;
};

// A change that meets a damaged Engine row (#107) and is skipped by the save
// loop: SaveContext::rollBackChange(true) drops every writer of the save,
// the scratch copy's OneLibrary writer with them, while the save's
// FormatWriteSessions stay (they are kept for the whole save).
class ChangedAsTheSaveBegins : public AddToPlaylistChange
{
public:
    ChangedAsTheSaveBegins(const QString &pioneer, const QString &engine, const std::string &file, std::function<void()> then)
        : AddToPlaylistChange(pioneer, engine, "Q1", file, QStringLiteral("a10"), All), m_then(std::move(then))
    {
    }
    void beforeSave(SaveContext &ctx) override
    {
        AddToPlaylistChange::beforeSave(ctx);
        if (m_then) {
            m_then();
        }
    }

private:
    std::function<void()> m_then;
};

class ThenAtItsEnd : public AddToPlaylistChange
{
public:
    ThenAtItsEnd(const QString &pioneer, const QString &engine, const std::string &file, std::function<void()> then)
        : AddToPlaylistChange(pioneer, engine, "Q1", file, QStringLiteral("a10"), All), m_then(std::move(then))
    {
    }
    ChangeOutcome apply(SaveContext &ctx) override
    {
        ChangeOutcome outcome = AddToPlaylistChange::apply(ctx);
        m_then();
        return outcome;
    }

private:
    std::function<void()> m_then;
};

class LandsTheRowsBefore : public RemoveFromPlaylistChange
{
public:
    using RemoveFromPlaylistChange::RemoveFromPlaylistChange;
    bool sharesHeldWrites() const override { return false; }
};

class MeetsDamagedRow : public PendingChange
{
public:
    QString id() const override { return QStringLiteral("test:meets-damaged-row"); }
    QString description() const override { return QStringLiteral("Meets a damaged Engine row"); }
    QString unit() const override { return QStringLiteral("edits"); }
    QStringList formatsTouched() const override { return {}; }
    std::vector<BackupTarget> filesToBackup(SaveContext &) const override { return {}; }
    ChangeOutcome apply(SaveContext &) override
    {
        throw infrastructure::engine::DamagedEngineRowError("test: a damaged Engine row");
    }
};

// The rating column of the content row of `fileName` in a OneLibrary
// database, as stored.
std::optional<std::int64_t> storedRatingOf(const fs::path &db, const std::string &fileName)
{
    namespace ol = infrastructure::onelibrary;
    ol::SqlCipherLibrary lib;
    ol::SqlCipherDb conn(lib, pathToUtf8(db), /*readOnly=*/true);
    conn.exec(ol::oneLibraryKeyPragma(pathToUtf8(db)));
    ol::SqlCipherStatement read(conn, "SELECT rating FROM content WHERE fileName = ?;");
    read.bindText(1, fileName);
    if (!read.step()) {
        return std::nullopt;
    }
    return read.columnInt64(0);
}

// Something other than the save writing the stick's exportLibrary.db while
// the save builds its copy: a log appears beside it. Not a log SQLite
// would read -- what the commit looks at is that one is there.
class PutsLogBesideLive : public PendingChange
{
public:
    explicit PutsLogBesideLive(const ThreeStick &s) : m_db(pathToUtf8(oneLibraryDb(s))) {}
    QString id() const override { return QStringLiteral("test:puts-log-beside-live"); }
    QString description() const override { return QStringLiteral("Puts a log beside the live database"); }
    QString unit() const override { return QStringLiteral("edits"); }
    QStringList formatsTouched() const override { return {}; }
    std::vector<BackupTarget> filesToBackup(SaveContext &) const override { return {}; }
    ChangeOutcome apply(SaveContext &) override
    {
        std::ofstream(pathFromUtf8(m_db + "-wal"), std::ios::binary) << std::string(4096, 'x');
        return ChangeOutcome::success();
    }

private:
    std::string m_db;
};

// A reader holding a read transaction open on the save's scratch copy of
// exportLibrary.db until the test lets it go: no checkpoint can empty the
// copy's log while it does, so the copy never becomes one file. A lock on
// the file, the way another program reading it would hold one.
class HoldsScratchOpen : public PendingChange
{
public:
    explicit HoldsScratchOpen(const ThreeStick &s) : m_pioneer(pathToUtf8(s.pioneer)) {}
    QString id() const override { return QStringLiteral("test:holds-scratch-open"); }
    QString description() const override { return QStringLiteral("Holds the scratch copy open"); }
    QString unit() const override { return QStringLiteral("edits"); }
    QStringList formatsTouched() const override { return {}; }
    std::vector<BackupTarget> filesToBackup(SaveContext &) const override { return {}; }
    ChangeOutcome apply(SaveContext &ctx) override
    {
        namespace ol = infrastructure::onelibrary;
        FormatWriteSession *session = existingFormatWriteSession(ctx, "onelibrary", m_pioneer);
        assert(session != nullptr && session->usesScratch() && "precondition: the copy was taken");
        const std::string scratchDb = ol::OneLibraryCueWriter::dbPathFor(session->writeRoot());
        assert(FormatWriteSession::walBytesOf(scratchDb).value_or(0) > 0 && "precondition: the copy has a log");
        m_lib = std::make_unique<ol::SqlCipherLibrary>();
        m_db = std::make_unique<ol::SqlCipherDb>(*m_lib, scratchDb, /*readOnly=*/true);
        m_db->exec(ol::oneLibraryKeyPragma(scratchDb));
        m_read = std::make_unique<ol::SqlCipherStatement>(*m_db, "SELECT name FROM sqlite_master;");
        assert(m_read->step() && "the read transaction is open");
        return ChangeOutcome::success();
    }
    void release()
    {
        m_read.reset();
        m_db.reset();
        m_lib.reset();
    }

private:
    std::string m_pioneer;
    std::unique_ptr<infrastructure::onelibrary::SqlCipherLibrary> m_lib;
    std::unique_ptr<infrastructure::onelibrary::SqlCipherDb> m_db;
    std::unique_ptr<infrastructure::onelibrary::SqlCipherStatement> m_read;
};

// Something other than the save writing the stick's m.db while the save
// builds its copy: a rollback-journal database, so the write leaves no log
// behind, only a file that changed.
class WritesLiveEngine : public PendingChange
{
public:
    explicit WritesLiveEngine(const ThreeStick &s) : m_db(pathToUtf8(engineDb(s))) {}
    QString id() const override { return QStringLiteral("test:writes-live-engine"); }
    QString description() const override { return QStringLiteral("Writes the live m.db"); }
    QString unit() const override { return QStringLiteral("edits"); }
    QStringList formatsTouched() const override { return {}; }
    std::vector<BackupTarget> filesToBackup(SaveContext &) const override { return {}; }
    ChangeOutcome apply(SaveContext &) override
    {
        sqlite3 *db = nullptr;
        assert(sqlite3_open(m_db.c_str(), &db) == SQLITE_OK);
        assert(sqlite3_exec(db, "CREATE TABLE TestForeign (x INTEGER); INSERT INTO TestForeign VALUES (1);", nullptr,
                            nullptr, nullptr)
               == SQLITE_OK);
        sqlite3_close(db);
        return ChangeOutcome::success();
    }

private:
    std::string m_db;
};

bool contains(const std::string &text, const std::string &part)
{
    return text.find(part) != std::string::npos;
}

// Deletes the playlist these titles name, as Browse stages it.
std::shared_ptr<PendingChange> deleteOf(const QString &pioneer, const QString &engine, const std::vector<std::string> &titles,
                                        const QStringList &libraries)
{
    const auto path = domain::PlaylistPath::of(titles);
    auto change = std::make_shared<DeletePlaylistChange>(pioneer, engine, path->shown(), libraries);
    change->onlyOf(path);
    return change;
}

}  // namespace

int main(int argc, char **argv)
{
    if (argc < 4) {
        std::cerr << "usage: held_playlist_saves_test <tests/fixtures/anonymized_library> <tests/fixtures/pdb_playlist_tree> "
                     "<tests/fixtures/onelibrary_playlist_tree>\n";
        return 2;
    }
    qputenv("SEABASS_IGNORE_REMOVABLE_MEDIA", "1");
    const fs::path anonymized = pathFromUtf8(argv[1]);
    const fs::path pdbFixtures = pathFromUtf8(argv[2]);
    const fs::path olFixture = pathFromUtf8(argv[3]);
    testing::sandboxSeabassHome(testing::scratchRoot() / "held_playlist_saves_home");
    // SEABASS_HELD_CASES ("1 2c", say) runs only those cases, for a red
    // check of one; every case runs without it.
    const QStringList only = qEnvironmentVariable("SEABASS_HELD_CASES").split(QLatin1Char(' '), Qt::SkipEmptyParts);
    const auto wanted = [&](const char *name) { return only.isEmpty() || only.contains(QString::fromLatin1(name)); };

    // 1. Each save one change at a time and all at once.
    if (wanted("1")) {
        const fs::path probe = rekordboxStick(anonymized, "held_saves_probe");
        const Library library = libraryOf(probe);
        assert(library.playlists.size() >= 2 && library.files.size() > 300);
        const std::string p1 = library.playlists[0].first;
        const std::string p2 = library.playlists[1].first;
        const auto &in1 = library.playlists[0].second;
        const auto &in2 = library.playlists[1].second;
        std::vector<std::string> outside;
        for (const std::string &f : library.files) {
            if (std::find(in1.begin(), in1.end(), f) == in1.end() && std::find(in2.begin(), in2.end(), f) == in2.end()) {
                outside.push_back(f);
            }
        }
        assert(in1.size() >= 2 && in2.size() >= 2 && outside.size() >= 2);
        const std::string b = outside[0];
        const std::string d = outside[1];
        // Each change made for the stick it is saved on, by its root; a file
        // named from the root.
        using Make = std::function<std::shared_ptr<PendingChange>(const fs::path &root)>;
        const auto pioneerOf = [](const fs::path &root) { return pathToQString(root / "PIONEER"); };
        const auto fileOn = [](const fs::path &root, const std::string &file) { return pathToUtf8(root / pathFromUtf8(file)); };
        const auto add = [=](std::string playlist, std::string file, std::optional<int> at = std::nullopt) -> Make {
            return [=](const fs::path &root) {
                return std::make_shared<AddToPlaylistChange>(pioneerOf(root), QString(), playlist, fileOn(root, file),
                                                             QStringLiteral("t"), RekordboxOnly, at);
            };
        };
        const auto remove = [=](std::string playlist, std::string file) -> Make {
            return [=](const fs::path &root) {
                return std::make_shared<RemoveFromPlaylistChange>(pioneerOf(root), QString(), playlist, fileOn(root, file),
                                                                  QStringLiteral("t"), RekordboxOnly);
            };
        };
        const auto move = [=](std::string playlist, std::string file, int to) -> Make {
            return [=](const fs::path &root) {
                return std::make_shared<MoveInPlaylistChange>(pioneerOf(root), QString(), playlist, fileOn(root, file),
                                                              QStringLiteral("t"), to, RekordboxOnly);
            };
        };
        const auto create = [=](std::string playlist) -> Make {
            return [=](const fs::path &root) {
                return std::make_shared<CreatePlaylistChange>(pioneerOf(root), QString(), playlist, RekordboxOnly);
            };
        };
        const auto erase = [=](std::string playlist) -> Make {
            return [=](const fs::path &root) {
                return std::make_shared<DeletePlaylistChange>(pioneerOf(root), QString(), playlist, RekordboxOnly);
            };
        };
        const auto rename = [=](std::string playlist, std::string to) -> Make {
            return [=](const fs::path &root) {
                return std::make_shared<RenamePlaylistChange>(pioneerOf(root), QString(), playlist, to, RekordboxOnly);
            };
        };
        std::vector<std::pair<std::string, std::vector<Make>>> scenarios{
            {"remove A then add B", {remove(p1, in1.front()), add(p1, b)}},
            {"add then remove one track", {add(p1, b), remove(p1, b)}},
            {"reorder then add", {move(p1, in1.back(), 0), add(p1, b)}},
            {"delete a playlist and create one of its name", {erase(p1), create(p1)}},
            {"rename then add", {rename(p1, "Renamed One"), add("Renamed One", b)}},
            {"add two at the top", {add(p1, b, 0), add(p1, d, 1)}},
            {"two playlists whose entries share a page",
             {remove(p1, in1.front()), add(p2, b), remove(p2, in2.front()), add(p1, d), move(p1, in1.back(), 0), add(p2, in1.front())}},
        };
        {
            std::vector<Make> big{create("Three Hundred")};
            for (size_t i = 0; i < 300; ++i) {
                big.push_back(add("Three Hundred", library.files[i]));
            }
            big.push_back(remove("Three Hundred", library.files[3]));
            big.push_back(add(p1, b));
            scenarios.emplace_back("a playlist created, 300 added, one taken out", big);
        }
        // These write a whole playlist more than once in the one save.
        const std::set<std::string> writtenAgain{"add two at the top", "two playlists whose entries share a page",
                                                 "a playlist created, 300 added, one taken out"};
        // Every scenario's answer is said before any is held against it, so
        // a failing run shows all that differ.
        struct Found
        {
            bool same = false;
            bool sameBut = false;
            bool readSame = false;
            bool again = false;
            bool noLarger = false;
            bool onlyEntries = false;
        };
        std::vector<Found> found;
        int k = 0;
        for (const auto &[name, makes] : scenarios) {
            const fs::path one = rekordboxStick(anonymized, "held_saves_each_" + std::to_string(k));
            const fs::path all = rekordboxStick(anonymized, "held_saves_all_" + std::to_string(k));
            ++k;
            const QString oneQ = pathToQString(one / "PIONEER");
            const QString allQ = pathToQString(all / "PIONEER");
            for (const Make &make : makes) {
                requireSaved(save({make(one)}, oneQ, QString()));
            }
            Changes changes;
            for (const Make &make : makes) {
                changes.push_back(make(all));
            }
            const auto before = infrastructure::WorkCounters::instance().snapshot();
            const SaveLoopResult saved = save(changes, allQ, QString());
            requireSaved(saved);
            assert(saved.appliedIds.size() == static_cast<int>(changes.size()));
            const auto commits = infrastructure::WorkCounters::instance().snapshot().pdbWriterCommits - before.pdbWriterCommits;
            if (commits != 1) {
                std::cerr << "  " << name << ": export.pdb written " << commits << " times, skipped "
                          << saved.skippedIds.join(QStringLiteral(", ")).toStdString() << "\n" << logOf(all) << "\n";
            }
            assert(commits == 1 && "the save wrote export.pdb once");
            const std::string eachBytes = exportPdbOf(one / "PIONEER");
            const std::string allBytes = exportPdbOf(all / "PIONEER");
            assert(eachBytes != exportPdbOf(probe / "PIONEER") && "the changes changed the file");
            const bool same = allBytes == eachBytes;
            const bool sameBut = withoutSequences(allBytes) == withoutSequences(eachBytes);
            const bool readSame = playlistsRead(one / "PIONEER") == playlistsRead(all / "PIONEER");
            std::cerr << "  " << name << ": the same bytes " << same << ", but for the sequence numbers " << sameBut
                      << ", read the same " << readSame << "\n";
            found.push_back({same, sameBut, readSame, writtenAgain.contains(name), allBytes.size() <= eachBytes.size(),
                             onlyEntriesDiffer(allBytes, eachBytes, exportPdbOf(probe / "PIONEER"))});
            // Two sticks a scenario: on a FAT32 disk with large clusters
            // each takes 255 MB.
            std::error_code ec;
            fs::remove_all(one, ec);
            fs::remove_all(all, ec);
        }
        for (const Found &f : found) {
            assert(f.readSame && "the reader reads the same playlists from both");
            assert(f.onlyEntries && "no page of another table differs, and the entries' pages add up");
            if (f.again) {
                assert(f.noLarger && "one save leaves no larger a file than one for each change");
                continue;
            }
            assert(f.sameBut && "nothing differs but the sequence numbers");
            assert(f.same && "and not those either");
        }
        std::cout << "case 1 (eight saves of several playlist changes: export.pdb reads as after the same changes saved "
                     "one by one, the same bytes where no playlist is written twice) OK\n";
    }

    // 1b. Many removals from one playlist in one save (#599).
    if (wanted("1b")) {
        enum class Way { Plain, TrackDeletedBetween, NoRoom };
        for (const Way way : {Way::Plain, Way::TrackDeletedBetween, Way::NoRoom}) {
            const fs::path stick = rekordboxStick(anonymized, "held_saves_many_" + std::to_string(static_cast<int>(way)));
            const fs::path pdb = stick / "PIONEER" / "rekordbox" / "export.pdb";
            const QString pioneer = pathToQString(stick / "PIONEER");
            const Library library = libraryOf(stick);
            const auto &[name, files] = library.playlists.at(0);
            assert(files.size() > 200 && std::set<std::string>(files.begin(), files.end()).size() == files.size()
                   && "precondition: a long playlist, each track once");
            if (way == Way::NoRoom) {
                // The entries' last page not leading to the table's empty
                // one: no page is started there.
                std::string bytes = testing::fileBytes(pdb);
                const auto u32At = [&](size_t at) {
                    std::uint32_t v = 0;
                    for (int i = 3; i >= 0; --i) {
                        v = v << 8 | static_cast<unsigned char>(bytes[at + static_cast<size_t>(i)]);
                    }
                    return v;
                };
                bool shut = false;
                for (std::uint32_t t = 0; t < u32At(8); ++t) {
                    if (u32At(28 + 16 * t) == 8) {
                        const size_t link = size_t(u32At(4)) * u32At(28 + 16 * t + 12) + 12;
                        bytes[link] = static_cast<char>(bytes[link] ^ 1);
                        shut = true;
                    }
                }
                assert(shut);
                std::ofstream(pdb, std::ios::binary | std::ios::trunc) << bytes;
            }
            const std::string before = testing::fileBytes(pdb);
            const auto fileOn = [&](const std::string &file) { return pathToUtf8(stick / pathFromUtf8(file)); };
            std::vector<std::string> order = files;
            Changes changes;
            bool ran = false;
            if (way == Way::NoRoom) {
                // Rows held already when the refusal comes.
                changes.push_back(std::make_shared<RenamePlaylistChange>(pioneer, QString(), library.playlists.at(1).first,
                                                                         "Renamed Before", RekordboxOnly));
            }
            for (size_t i = 0; i < 100; ++i) {
                const size_t at = i % 2 == 0 ? 0 : order.size() / 2;
                changes.push_back(std::make_shared<RemoveFromPlaylistChange>(pioneer, QString(), name, fileOn(order[at]),
                                                                             QStringLiteral("t"), RekordboxOnly));
                order.erase(order.begin() + static_cast<std::ptrdiff_t>(at));
                if (way == Way::TrackDeletedBetween && i == 49) {
                    // As a track's deletion does it, with its own writer.
                    const std::string doomed = order[3];
                    const size_t left = order.size();
                    order.erase(order.begin() + 3);
                    changes.push_back(std::make_shared<OpensItself>(
                        pioneer,
                        [doomed, left, name = name](PdbRowWriter &rows) {
                            const auto ids = rows.trackIdsWithFilePath("/" + doomed);
                            if (ids.size() != 1) {
                                return false;
                            }
                            bool seen = false;
                            for (const auto &n : rows.playlistTree()) {
                                seen = seen || (n.name == name && rows.playlistTrackIds(n.id).size() == left);
                            }
                            for (const auto &[playlist, leaving] : rows.playlistsHoldingAnyOf({ids.front()})) {
                                rows.removePlaylistEntries(playlist, leaving);
                            }
                            return seen && rows.removeTracks({ids.front()}).size() == 1;
                        },
                        &ran));
                }
            }
            const std::string last = order.back();
            changes.push_back(std::make_shared<MoveInPlaylistChange>(pioneer, QString(), name, fileOn(last), QStringLiteral("t"), 0,
                                                                     RekordboxOnly));
            order.pop_back();
            order.insert(order.begin(), last);

            const SaveLoopResult saved = save(changes, pioneer, QString());
            if (way == Way::NoRoom) {
                assert(!saved.error.isEmpty() && saved.rolledBack);
                assert(testing::fileBytes(pdb) == before && "no room for the playlist: the save went back whole");
                continue;
            }
            requireSaved(saved);
            assert(saved.appliedIds.size() == static_cast<int>(changes.size()));
            assert(ran == (way == Way::TrackDeletedBetween));
            const Library after = libraryOf(stick);
            const auto list = std::find_if(after.playlists.begin(), after.playlists.end(),
                                           [n = name](const auto &p) { return p.first == n; });
            assert(list != after.playlists.end() && list->second == order && "each removal and the move, in their order");
            const auto pagesOf = [](const std::string &bytes) {
                return static_cast<unsigned char>(bytes[12]) | static_cast<unsigned char>(bytes[13]) << 8;
            };
            const int started = pagesOf(testing::fileBytes(pdb)) - pagesOf(before);
            std::cerr << "  100 removals and a move" << (ran ? ", a track deleted between" : "") << ": " << started
                      << " pages started\n";
            if (way == Way::Plain) {
                assert(started == 1 && "the playlist is written anew once");
            } else {
                // Once before the deletion, once by it, once after it:
                // what has landed is never written over.
                assert(started == 3);
            }
        }
        std::cout << "case 1b (100 removals and a new order in one save: the playlist written anew once; with no room, "
                     "the save back whole) OK\n";
    }

    // 2a. Browse's edits with a change between them that opens the file.
    if (wanted("2a")) {
        const ThreeStick held = threeStick(pdbFixtures, olFixture, "held_saves_browse_all");
        const ThreeStick each = threeStick(pdbFixtures, olFixture, "held_saves_browse_each");
        // A second playlist in folder F1, F1B with a02, in all three: the
        // delete of F1/F1A takes neither it nor F1 along.
        for (const ThreeStick *s : {&held, &each}) {
            {
                PdbRowWriter rows(pathToUtf8(s->pioneer / "rekordbox" / "export.pdb"));
                std::uint32_t f1 = 0;
                for (const auto &n : rows.playlistTree()) {
                    f1 = n.parentId == 0 && n.name == "F1" ? n.id : f1;
                }
                assert(f1 != 0);
                const std::uint32_t f1b = rows.createPlaylist(f1, "F1B", false);
                const auto a02 = rows.trackIdsWithFilePath(std::string("/Contents/") + A02.relative);
                assert(a02.size() == 1);
                rows.appendPlaylistEntries(f1b, {a02.front()});
                assert(rows.commit());
            }
            infrastructure::onelibrary::OneLibraryCueWriter w(pathToUtf8(s->pioneer));
            w.createPlaylist("F1", "F1B", false);
            w.addToPlaylist("F1/F1B", s->file(A02));
            auto db = djinterop::engine::load_database(pathToUtf8(s->library));
            auto f1 = db.root_playlist_by_name("F1");
            assert(f1);
            auto a02 = db.track_by_id(s->engineId.at(A02.relative));
            assert(a02);
            f1->create_sub_playlist("F1B").add_track_back(*a02);
        }
        const InThree f1b{{"a02.mp3"}, {"a02.mp3"}, {"a02.mp3"}};
        assert(playlistInThree(held, "F1/F1B") == f1b && "precondition: F1B with a02 in all three");
        bool ranHeld = false;
        bool ranEach = false;
        const auto changesFor = [&](const ThreeStick &s, bool *ran) {
            const QString p = s.pioneerQ();
            const QString e = s.libraryQ();
            return Changes{
                std::make_shared<RenamePlaylistChange>(p, e, "Q1", "Q One", All),
                std::make_shared<MoveInPlaylistChange>(p, e, "Q One", s.file(A05), QStringLiteral("a05"), 0, All),
                std::make_shared<RemoveFromPlaylistChange>(p, e, "Q One", s.file(A03), QStringLiteral("a03"), All),
                // Sees the held rows: "Q One" is there, a05 first, a03 gone;
                // and rates a01 through a writer of its own.
                std::make_shared<OpensItself>(
                    p,
                    [](PdbRowWriter &rows) {
                        std::optional<std::uint32_t> qOne;
                        for (const auto &n : rows.playlistTree()) {
                            if (n.name == "Q One") {
                                qOne = n.id;
                            }
                        }
                        const auto a01 = rows.trackIdsWithFilePath(std::string("/Contents/") + A01.relative);
                        const auto a05 = rows.trackIdsWithFilePath(std::string("/Contents/") + A05.relative);
                        if (!qOne || a01.size() != 1 || a05.size() != 1) {
                            return false;
                        }
                        const auto order = rows.playlistTrackIds(*qOne);
                        if (order.size() != 4 || order.front() != a05.front()) {
                            return false;
                        }
                        return rows.setTrackRating(a01.front(), 4);
                    },
                    ran),
                deleteOf(p, e, {"F1", "F1A"}, All),
                std::make_shared<AddToPlaylistChange>(p, e, "Q One", s.file(A10), QStringLiteral("a10"), All, 1),
            };
        };
        const std::string pdbAtFirst = exportPdbOf(held.pioneer);
        const Changes all = changesFor(held, &ranHeld);
        const auto before = infrastructure::WorkCounters::instance().snapshot();
        const SaveLoopResult saved = save(all, held.pioneerQ(), held.libraryQ());
        requireSaved(saved);
        assert(ranHeld && saved.appliedIds.size() == static_cast<int>(all.size()));
        // The held rows before the change that opens the file, its own
        // writer, the held rows of the two after it.
        assert(infrastructure::WorkCounters::instance().snapshot().pdbWriterCommits - before.pdbWriterCommits == 3);
        for (const auto &change : changesFor(each, &ranEach)) {
            requireSaved(save({change}, each.pioneerQ(), each.libraryQ()));
        }
        const InThree expected{{"a05.mp3", "a10.mp3", "a01.mp3", "a02.mp3", "a04.mp3"},
                               {"a05.mp3", "a10.mp3", "a01.mp3", "a02.mp3", "a04.mp3"},
                               {"a05.mp3", "a10.mp3", "a01.mp3", "a02.mp3", "a04.mp3"}};
        const InThree got = playlistInThree(held, "Q One");
        for (const auto *list : {&got.rekordbox, &got.oneLibrary, &got.engine}) {
            for (const auto &f : *list) {
                std::cerr << f << " ";
            }
            std::cerr << "\n";
        }
        assert(got == expected && "Q One alike in all three libraries");
        assert(playlistInThree(held, "F1/F1A") == (InThree{{"<none>"}, {"<none>"}, {"<none>"}}) && "F1A gone from all three");
        assert(playlistInThree(held, "F1/F1B") == f1b && "F1's other playlist stays, with its track, in all three");
        {
            const auto f1 = playlistWhereabouts(held.pioneerQ(), held.libraryQ(), "F1");
            assert(f1.having == All && "F1 stays in all three");
            assert((f1.folders == QStringList{QStringLiteral("rekordbox"), QStringLiteral("onelibrary")})
                   && "a folder still in rekordbox and OneLibrary");
            assert(f1.holdingOthers == All && "holding F1B in each");
        }
        assert(playlistInThree(held, "Q1") == (InThree{{"<none>"}, {"<none>"}, {"<none>"}}) && "Q1 renamed in all three");
        assert(playlistInThree(each, "Q One") == expected);
        assert(playlistsRead(held.pioneer) == playlistsRead(each.pioneer) && "export.pdb reads as after the changes saved one by one");
        assert(exportPdbOf(held.pioneer).size() <= exportPdbOf(each.pioneer).size());
        assert(onlyEntriesDiffer(exportPdbOf(held.pioneer), exportPdbOf(each.pioneer), pdbAtFirst)
               && "no page of another table differs, and the entries' pages add up");
        bool rated = false;
        for (const auto &t : infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(held.pioneer)).readAll()) {
            rated = rated || (t.filePath == held.file(A01) && t.rating.value_or(0) == 4);
        }
        assert(rated && "the change between kept its rating");
        std::cout << "case 2a (Browse's edits with a change between them that opens export.pdb: it sees the held rows, "
                     "the playlists alike in all three libraries, export.pdb as after the changes saved one by one) OK\n";
    }

    // 2b. The held rows not written, for each of the writer's three
    //     reasons, before a change that opens the file and at the end.
    if (wanted("2b")) {
        struct Reason
        {
            std::string name;
            std::function<bool(SaveContext &, FormatWriteSession &, PdbRowWriter &)> act;
            std::string said;
        };
        const std::vector<Reason> reasons{
            {"the file changed",
             [](SaveContext &, FormatWriteSession &session, PdbRowWriter &) {
                 // Something else writes the file after the writer read it.
                 const fs::path pdb = pathFromUtf8(session.writeRoot()) / "rekordbox" / "export.pdb";
                 std::string bytes = testing::fileBytes(pdb);
                 bytes.back() = static_cast<char>(bytes.back() ^ 0x5A);
                 std::ofstream(pdb, std::ios::binary | std::ios::trunc) << bytes;
                 return true;
             },
             "export.pdb changed on the stick after Seabass read it"},
            {"the copy does not read back",
             [](SaveContext &, FormatWriteSession &, PdbRowWriter &rows) {
                 // As a bug in the writer could leave it: the tracks table's
                 // first page past the end of the file.
                 std::string &buffer = rows.bufferForTesting();
                 for (std::uint32_t t = 0; t < 20; ++t) {
                     const size_t entry = 28 + 16 * t;
                     if (buffer[entry] == 0 && buffer[entry + 1] == 0 && buffer[entry + 2] == 0 && buffer[entry + 3] == 0) {
                         buffer[entry + 8] = static_cast<char>(0xF0);
                         buffer[entry + 10] = static_cast<char>(0x0F);
                         break;
                     }
                 }
                 return true;
             },
             "export.pdb as edited does not read back with Seabass's own parser"},
            {"the write fails",
             [](SaveContext &, FormatWriteSession &session, PdbRowWriter &) {
                 // A folder where the new copy is written beside the file.
                 fs::create_directories(pathFromUtf8(session.writeRoot()) / "rekordbox" / "export.pdb.tmp-seabass-write" / "in the way");
                 return true;
             },
             "export.pdb could not be written to the stick"},
        };
        int k = 0;
        for (const Reason &reason : reasons) {
            for (const bool beforeAChange : {true, false}) {
                const ThreeStick s = threeStick(pdbFixtures, olFixture, "held_saves_reason_" + std::to_string(k++));
                const std::string pdbBefore = exportPdbOf(s.pioneer);
                bool ran = false;
                Changes changes{
                    std::make_shared<CreatePlaylistChange>(s.pioneerQ(), s.libraryQ(), "Fresh", All),
                    std::make_shared<AddToPlaylistChange>(s.pioneerQ(), s.libraryQ(), "Fresh", s.file(A02), QStringLiteral("a02"), All),
                    std::make_shared<Sharing>(s.pioneerQ(), QString::fromStdString(reason.name), reason.act),
                };
                if (beforeAChange) {
                    changes.push_back(std::make_shared<OpensItself>(s.pioneerQ(), [](PdbRowWriter &) { return true; }, &ran));
                }
                const SaveLoopResult saved = save(changes, s.pioneerQ(), s.libraryQ());
                std::cerr << "  " << reason.name << (beforeAChange ? " (before a change)" : " (at the end)") << ": "
                          << saved.error.toStdString() << "\n";
                assert(saved.error.contains(QString::fromStdString(reason.said)) && "the reason, in its own words");
                assert(saved.error.contains(QStringLiteral("the rows 3 changes held for export.pdb"))
                       && saved.error.contains(QString::fromStdString(reason.name)) && "whose rows they were");
                assert(saved.failedId == changes[2]->id() && "the last change whose rows were held");
                assert(!ran && "the change after them never ran");
                assert(saved.rolledBack && saved.appliedIds.isEmpty());
                fs::remove_all(s.pioneer / "rekordbox" / "export.pdb.tmp-seabass-write");
                assert(exportPdbOf(s.pioneer) == pdbBefore && "nothing of the save on the stick");
                assert(playlistInThree(s, "Fresh") == (InThree{{"<none>"}, {"<none>"}, {"<none>"}}));
                const std::string log = logOf(s.root);
                assert(log.find(beforeAChange ? "save: stopped before \"Opens export.pdb itself\"" : "save: stopped at the end")
                       != std::string::npos);
                assert(log.find("the failed change had written") == std::string::npos
                       && "no change rolled back on its own: none was open");
            }
        }
        std::cout << "case 2b (the held rows not written, for each of the three reasons: said in its own words, the "
                     "changes whose rows they were named, the save back whole) OK\n";
    }

    // 2c. A change that fails after it changed the held rows.
    if (wanted("2c")) {
        const ThreeStick s = threeStick(pdbFixtures, olFixture, "held_saves_fails");
        const std::string pdbBefore = exportPdbOf(s.pioneer);
        const auto commitsBefore = infrastructure::WorkCounters::instance().snapshot().pdbWriterCommits;
        const SaveLoopResult failed = save(
            {std::make_shared<CreatePlaylistChange>(s.pioneerQ(), s.libraryQ(), "Fresh", All),
             std::make_shared<AddToPlaylistChange>(s.pioneerQ(), s.libraryQ(), "Fresh", s.file(A02), QStringLiteral("a02"), All),
             std::make_shared<Sharing>(s.pioneerQ(), QStringLiteral("Ghost then fail"),
                                       [](SaveContext &, FormatWriteSession &, PdbRowWriter &rows) {
                                           rows.createPlaylist(0, "Ghost", false);
                                           rows.endEdit();
                                           return false;
                                       })},
            s.pioneerQ(), s.libraryQ());
        assert(!failed.error.isEmpty() && failed.rolledBack && failed.failedId == QStringLiteral("test:Ghost then fail"));
        assert(infrastructure::WorkCounters::instance().snapshot().pdbWriterCommits == commitsBefore && "never written");
        assert(exportPdbOf(s.pioneer) == pdbBefore);
        assert(playlistInThree(s, "Fresh") == (InThree{{"<none>"}, {"<none>"}, {"<none>"}}));
        requireSaved(save({std::make_shared<CreatePlaylistChange>(s.pioneerQ(), s.libraryQ(), "Later", All)}, s.pioneerQ(),
                          s.libraryQ()));
        assert(playlistInThree(s, "Later") == (InThree{{}, {}, {}}) && "the next save works");
        assert(playlistsRead(s.pioneer).count("Ghost") == 0);
        {
            PdbRowWriter rows(pathToUtf8(s.pioneer / "rekordbox" / "export.pdb"));
            for (const auto &n : rows.playlistTree()) {
                assert(n.name != "Ghost" && n.name != "Fresh");
            }
        }
        std::cout << "case 2c (a change that fails after changing the held rows: none of the save written, the next "
                     "save works) OK\n";
    }

    // 2d. A cancel with rows held: the changes before it land.
    if (wanted("2d")) {
        const ThreeStick s = threeStick(pdbFixtures, olFixture, "held_saves_cancel");
        application::CancellationToken token;
        SaveContext ctx(token, application::NullProgressReporter::instance(), nullptr, s.pioneerQ(), s.libraryQ());
        const SaveLoopResult saved = runSaveLoop(
            {std::make_shared<CreatePlaylistChange>(s.pioneerQ(), s.libraryQ(), "Fresh", All),
             std::make_shared<AddToPlaylistChange>(s.pioneerQ(), s.libraryQ(), "Fresh", s.file(A02), QStringLiteral("a02"), All),
             std::make_shared<Sharing>(s.pioneerQ(), QStringLiteral("cancel"),
                                       [&token](SaveContext &, FormatWriteSession &, PdbRowWriter &) {
                                           token.cancel();
                                           return true;
                                       }),
             std::make_shared<AddToPlaylistChange>(s.pioneerQ(), s.libraryQ(), "Fresh", s.file(A04), QStringLiteral("a04"), All)},
            ctx);
        assert(saved.cancelled && saved.error.isEmpty() && saved.appliedIds.size() == 3);
        assert(playlistInThree(s, "Fresh") == (InThree{{"a02.mp3"}, {"a02.mp3"}, {"a02.mp3"}}) && "what came before the cancel");
        std::cout << "case 2d (a cancel with rows held: the changes before it land in all three) OK\n";
    }

    // 2e. Undo Last Save after a save made only of changes that share the
    //     rows.
    if (wanted("2e")) {
        const ThreeStick s = threeStick(pdbFixtures, olFixture, "held_saves_undo");
        const std::string pdbBefore = exportPdbOf(s.pioneer);
        const InThree q1Before = playlistInThree(s, "Q1");
        const SaveLoopResult saved =
            save({std::make_shared<RemoveFromPlaylistChange>(s.pioneerQ(), s.libraryQ(), "Q1", s.file(A03), QStringLiteral("a03"), All),
                  std::make_shared<AddToPlaylistChange>(s.pioneerQ(), s.libraryQ(), "Q1", s.file(A10), QStringLiteral("a10"), All, 0),
                  std::make_shared<RenamePlaylistChange>(s.pioneerQ(), s.libraryQ(), "Q1", "Q Renamed", All)},
                 s.pioneerQ(), s.libraryQ());
        requireSaved(saved);
        assert(exportPdbOf(s.pioneer) != pdbBefore);
        requireSaved(testing::undoSave(saved, s.pioneerQ(), s.libraryQ()));
        assert(exportPdbOf(s.pioneer) == pdbBefore && "export.pdb the bytes it was");
        assert(playlistInThree(s, "Q1") == q1Before && "Q1 as it was in all three");
        assert(playlistInThree(s, "Q Renamed") == (InThree{{"<none>"}, {"<none>"}, {"<none>"}}));
        std::cout << "case 2e (Undo Last Save after a save of shared rows only: the stick as it was) OK\n";
    }

    // 2f. After a save that went back, landing the held rows is a no-op.
    if (wanted("2f")) {
        const ThreeStick s = threeStick(pdbFixtures, olFixture, "held_saves_after_rollback");
        const std::string pdbBefore = exportPdbOf(s.pioneer);
        application::CancellationToken token;
        SaveContext ctx(token, application::NullProgressReporter::instance(), nullptr, s.pioneerQ(), s.libraryQ());
        const SaveLoopResult failed = runSaveLoop(
            {std::make_shared<CreatePlaylistChange>(s.pioneerQ(), s.libraryQ(), "Fresh", All),
             std::make_shared<Sharing>(s.pioneerQ(), QStringLiteral("fail"),
                                       [](SaveContext &, FormatWriteSession &, PdbRowWriter &) { return false; })},
            ctx);
        assert(failed.rolledBack);
        const auto commitsBefore = infrastructure::WorkCounters::instance().snapshot().pdbWriterCommits;
        ctx.landHeldWrites();
        ctx.landHeldWrites();
        assert(infrastructure::WorkCounters::instance().snapshot().pdbWriterCommits == commitsBefore);
        assert(exportPdbOf(s.pioneer) == pdbBefore);
        std::cout << "case 2f (after a save that went back, landing the held rows does nothing) OK\n";
    }

    // 2g. One playlist changed five times in one save, and one changed and
    //     then deleted (#599).
    if (wanted("2g")) {
        const ThreeStick s = threeStick(pdbFixtures, olFixture, "held_saves_five_edits");
        const std::string pdbBefore = exportPdbOf(s.pioneer);
        const InThree q1Before = playlistInThree(s, "Q1");
        // Rows of the playlist entries, those deleted counted (`all`) or not.
        const auto entryRows = [&](bool all) {
            const std::string bytes = exportPdbOf(s.pioneer);
            const auto u32At = [&](size_t at) {
                std::uint32_t v = 0;
                for (int i = 3; i >= 0; --i) {
                    v = v << 8 | static_cast<unsigned char>(bytes[at + static_cast<size_t>(i)]);
                }
                return v;
            };
            const size_t lenPage = u32At(4);
            std::uint32_t rows = 0;
            for (size_t base = lenPage; base + lenPage <= bytes.size(); base += lenPage) {
                const std::uint32_t word = u32At(base + 24);
                if (u32At(base + 8) == 8 && (word >> 24 & 0x40) == 0) {
                    rows += all ? word & 0x1FFF : word >> 13 & 0x7FF;
                }
            }
            return rows;
        };
        const std::uint32_t allBefore = entryRows(true);
        const std::uint32_t presentBefore = entryRows(false);
        const QString p = s.pioneerQ();
        const QString e = s.libraryQ();
        const SaveLoopResult saved = save(
            {std::make_shared<RemoveFromPlaylistChange>(p, e, "Q1", s.file(A02), QStringLiteral("a02"), All),
             std::make_shared<MoveInPlaylistChange>(p, e, "Q1", s.file(A05), QStringLiteral("a05"), 0, All),
             std::make_shared<AddToPlaylistChange>(p, e, "Q1", s.file(A10), QStringLiteral("a10"), All, 1),
             std::make_shared<RemoveFromPlaylistChange>(p, e, "Q1", s.file(A03), QStringLiteral("a03"), All),
             std::make_shared<MoveInPlaylistChange>(p, e, "Q1", s.file(A04), QStringLiteral("a04"), 1, All)},
            p, e);
        requireSaved(saved);
        assert(saved.appliedIds.size() == 5);
        const std::vector<std::string> order{"a05.mp3", "a04.mp3", "a10.mp3", "a01.mp3"};
        assert(playlistInThree(s, "Q1") == (InThree{order, order, order}) && "one order in all three libraries");
        assert(entryRows(false) == presentBefore - 1);
        std::cerr << "  five edits of Q1: " << entryRows(true) - allBefore << " rows added\n";
        assert(entryRows(true) == allBefore + 5 && "four rows for the first removal, one for the track added");
        requireSaved(testing::undoSave(saved, p, e));
        assert(exportPdbOf(s.pioneer) == pdbBefore && "Undo: export.pdb the bytes it was");
        assert(playlistInThree(s, "Q1") == q1Before && "Undo: Q1 as it was in all three");

        requireSaved(save({std::make_shared<RemoveFromPlaylistChange>(p, e, "Q1", s.file(A02), QStringLiteral("a02"), All),
                           std::make_shared<RemoveFromPlaylistChange>(p, e, "Q1", s.file(A03), QStringLiteral("a03"), All),
                           deleteOf(p, e, {"Q1"}, All)},
                          p, e));
        assert(playlistInThree(s, "Q1") == (InThree{{"<none>"}, {"<none>"}, {"<none>"}}));
        assert(entryRows(false) == presentBefore - 5 && "no row of the deleted playlist is left");
        const std::vector<std::string> f1a{"b01.mp3", "c01.mp3"};
        assert(playlistInThree(s, "F1/F1A") == (InThree{f1a, f1a, f1a}) && "the other playlist is as it was");
        std::cout << "case 2g (five edits of one playlist in one save: one order in all three libraries, written anew "
                     "once, Undo; removals and then its delete) OK\n";
    }

    const std::string oneLibraryCopy = "onelibrary update(s) to a local scratch copy first";
    const std::string engineCopy = "engine update(s) to a local scratch copy first";

    // 3a/3b. A save of playlist edits alone, and Undo Last Save after it.
    if (wanted("3a") || wanted("3b")) {
        const ThreeStick s = threeStick(pdbFixtures, olFixture, "held_saves_scratch");
        foldOneLibrary(s);
        levelImportRecord(s);
        const Catalogs before = catalogsOf(s);
        const QString p = s.pioneerQ();
        const QString e = s.libraryQ();
        const SaveLoopResult saved = save(
            {std::make_shared<CreatePlaylistChange>(p, e, "Fresh", All),
             std::make_shared<AddToPlaylistChange>(p, e, "Fresh", s.file(A02), QStringLiteral("a02"), All),
             std::make_shared<AddToPlaylistChange>(p, e, "Fresh", s.file(A04), QStringLiteral("a04"), All),
             std::make_shared<AddToPlaylistChange>(p, e, "Q1", s.file(A10), QStringLiteral("a10"), All),
             std::make_shared<MoveInPlaylistChange>(p, e, "Q1", s.file(A05), QStringLiteral("a05"), 0, All),
             std::make_shared<RemoveFromPlaylistChange>(p, e, "Q1", s.file(A03), QStringLiteral("a03"), All)},
            p, e);
        requireSaved(saved);
        const std::string log = logOf(s.root);
        assert(contains(log, oneLibraryCopy) && contains(log, "committed the onelibrary scratch copy (")
               && "exportLibrary.db built on a copy and put on the stick whole");
        assert(contains(log, engineCopy) && contains(log, "committed the engine scratch copy (")
               && "m.db built on a copy and put on the stick whole");
        for (const auto &f : sidecarsOf(s)) {
            std::cerr << "left beside: " << f << "\n";
        }
        assert(sidecarsOf(s).empty() && "no -wal, -shm or -journal on the stick");
        assert(playlistInThree(s, "Fresh") == (InThree{{"a02.mp3", "a04.mp3"}, {"a02.mp3", "a04.mp3"}, {"a02.mp3", "a04.mp3"}}));
        const std::vector<std::string> q1{"a05.mp3", "a01.mp3", "a02.mp3", "a04.mp3", "a10.mp3"};
        assert(playlistInThree(s, "Q1") == (InThree{q1, q1, q1}) && "Q1 alike in all three");
        assert(playlistInThree(s, "F1/F1A") == (InThree{{"b01.mp3", "c01.mp3"}, {"b01.mp3", "c01.mp3"}, {"b01.mp3", "c01.mp3"}}));
        std::cout << "case 3a (a save of playlist edits alone: both databases built on a copy and put on the stick "
                     "whole, the playlists alike in all three, nothing left beside them) OK\n";

        requireSaved(testing::undoSave(saved, p, e));
        const Catalogs after = catalogsOf(s);
        assert(after.pdb == before.pdb && "export.pdb the bytes it was");
        assert(after.oneLibrary == before.oneLibrary && "exportLibrary.db the bytes it was");
        assert(after.engine == before.engine && "m.db the bytes it was");
        assert(sidecarsOf(s).empty());
        std::cout << "case 3b (Undo Last Save after it: all three catalogs the bytes they were) OK\n";
    }

    // 3c. A change that wrote both copies and then fails.
    if (wanted("3c")) {
        const ThreeStick s = threeStick(pdbFixtures, olFixture, "held_saves_scratch_fails");
        foldOneLibrary(s);
        const Catalogs before = catalogsOf(s);
        const QString p = s.pioneerQ();
        const QString e = s.libraryQ();
        const SaveLoopResult failed = save({std::make_shared<CreatePlaylistChange>(p, e, "Fresh", All),
                                            std::make_shared<AddToPlaylistChange>(p, e, "Fresh", s.file(A02), QStringLiteral("a02"), All),
                                            std::make_shared<WritesThenFails>(s)},
                                           p, e);
        assert(!failed.error.isEmpty() && failed.rolledBack && failed.failedId == QStringLiteral("test:writes-then-fails"));
        assert(failed.appliedIds.isEmpty());
        const std::string log = logOf(s.root);
        assert(contains(log, oneLibraryCopy) && contains(log, engineCopy) && "the copies were taken");
        assert(!contains(log, "committed the onelibrary scratch copy") && !contains(log, "committed the engine scratch copy"));
        const Catalogs after = catalogsOf(s);
        assert(after.pdb == before.pdb && after.oneLibrary == before.oneLibrary && after.engine == before.engine
               && "the three catalogs the bytes they were");
        assert(sidecarsOf(s).empty());
        assert(playlistInThree(s, "Fresh") == (InThree{{"<none>"}, {"<none>"}, {"<none>"}}));
        assert(playlistInThree(s, "Ghost") == (InThree{{"<none>"}, {"<none>"}, {"<none>"}}));
        std::cout << "case 3c (a change that wrote both copies and then fails: the save back whole, the catalogs the "
                     "bytes they were) OK\n";
    }

    // 3d. One add takes the copies; a save with a OneLibrary change that is
    //     not a playlist edit writes exportLibrary.db in place.
    if (wanted("3d")) {
        {
            const ThreeStick s = threeStick(pdbFixtures, olFixture, "held_saves_scratch_one");
            foldOneLibrary(s);
            requireSaved(save({std::make_shared<AddToPlaylistChange>(s.pioneerQ(), s.libraryQ(), "Q1", s.file(A10),
                                                                     QStringLiteral("a10"), All)},
                              s.pioneerQ(), s.libraryQ()));
            const std::string log = logOf(s.root);
            assert(contains(log, oneLibraryCopy) && contains(log, engineCopy) && "one add takes both copies");
            assert(sidecarsOf(s).empty());
            const std::vector<std::string> q1{"a01.mp3", "a02.mp3", "a03.mp3", "a04.mp3", "a05.mp3", "a10.mp3"};
            assert(playlistInThree(s, "Q1") == (InThree{q1, q1, q1}));
        }
        {
            const ThreeStick s = threeStick(pdbFixtures, olFixture, "held_saves_scratch_mixed");
            foldOneLibrary(s);
            requireSaved(save({std::make_shared<AddToPlaylistChange>(s.pioneerQ(), s.libraryQ(), "Q1", s.file(A10),
                                                                     QStringLiteral("a10"), All),
                               std::make_shared<NotAPlaylistEdit>()},
                              s.pioneerQ(), s.libraryQ()));
            const std::string log = logOf(s.root);
            assert(!contains(log, oneLibraryCopy) && "not playlist edits alone: OneLibrary written in place");
            assert(contains(log, engineCopy) && "Engine's changes are still playlist edits alone");
            const std::vector<std::string> q1{"a01.mp3", "a02.mp3", "a03.mp3", "a04.mp3", "a05.mp3", "a10.mp3"};
            assert(playlistInThree(s, "Q1") == (InThree{q1, q1, q1}));
        }
        std::cout << "case 3d (one add takes the copies; a save with another OneLibrary change writes it in place) OK\n";
    }

    // 3e. A change that opens the save's OneLibrary writer on the stick's
    //     own file without declaring OneLibrary (a rekordbox restore does)
    //     and writes a rating through it, then a OneLibrary playlist add: no
    //     copy, the rating and the add in the live file.
    if (wanted("3e")) {
        const ThreeStick s = threeStick(pdbFixtures, olFixture, "held_saves_live_writer");
        foldOneLibrary(s);
        const QString p = s.pioneerQ();
        const QString e = s.libraryQ();
        const auto ratingBefore = storedRatingOf(oneLibraryDb(s), "a04.mp3");
        assert(ratingBefore.has_value() && "precondition: a04 has a content row");
        const auto restore = std::make_shared<OpensLiveWriter>(s, s.file(A04), 5);
        requireSaved(save({restore, std::make_shared<AddToPlaylistChange>(p, e, "Q1", s.file(A10), QStringLiteral("a10"), All)},
                          p, e));
        assert(restore->wroteOn() == pathToUtf8(oneLibraryDb(s)) && "the writer was opened on the live file");
        const std::string log = logOf(s.root);
        assert(!contains(log, oneLibraryCopy) && "the writer was open on the live file: no copy taken");
        assert(contains(log, engineCopy) && "Engine's changes are still playlist edits alone");
        for (const auto &f : sidecarsOf(s)) {
            std::cerr << "left beside: " << f << "\n";
        }
        assert(sidecarsOf(s).empty());
        const std::vector<std::string> q1{"a01.mp3", "a02.mp3", "a03.mp3", "a04.mp3", "a05.mp3", "a10.mp3"};
        assert(playlistInThree(s, "Q1") == (InThree{q1, q1, q1}) && "the add is in the live exportLibrary.db");
        const auto ratingAfter = storedRatingOf(oneLibraryDb(s), "a04.mp3");
        assert(ratingAfter.has_value() && *ratingAfter != *ratingBefore && "the rating is in the live exportLibrary.db");
        std::cout << "case 3e (a writer already open on the live file: no copy, the rating and the add land in it) OK\n";
    }

    // 3h. The same two changes the other way round: the add opens the
    //     writer on the scratch copy first, the restore gets that writer and
    //     writes its rating through it, and the copy put on the stick holds
    //     both.
    if (wanted("3h")) {
        const ThreeStick s = threeStick(pdbFixtures, olFixture, "held_saves_live_writer_after");
        foldOneLibrary(s);
        const QString p = s.pioneerQ();
        const QString e = s.libraryQ();
        const auto ratingBefore = storedRatingOf(oneLibraryDb(s), "a04.mp3");
        assert(ratingBefore.has_value());
        const auto restore = std::make_shared<OpensLiveWriter>(s, s.file(A04), 5);
        requireSaved(save({std::make_shared<AddToPlaylistChange>(p, e, "Q1", s.file(A10), QStringLiteral("a10"), All), restore},
                          p, e));
        assert(restore->wroteOn() != pathToUtf8(oneLibraryDb(s)) && "the restore got the add's writer, on the copy");
        const std::string log = logOf(s.root);
        assert(contains(log, oneLibraryCopy) && contains(log, "committed the onelibrary scratch copy (")
               && "the copy taken and put on the stick");
        assert(sidecarsOf(s).empty());
        const std::vector<std::string> q1{"a01.mp3", "a02.mp3", "a03.mp3", "a04.mp3", "a05.mp3", "a10.mp3"};
        assert(playlistInThree(s, "Q1") == (InThree{q1, q1, q1}) && "the add is on the stick");
        const auto ratingAfter = storedRatingOf(oneLibraryDb(s), "a04.mp3");
        assert(ratingAfter.has_value() && *ratingAfter != *ratingBefore && "the rating is on the stick");
        std::cout << "case 3h (the restore after the add: it writes through the copy's writer, the copy holds both) OK\n";
    }

    // 3i. The writer on the scratch copy dropped in the middle of the save
    //     (a change after the add meets a damaged Engine row and is skipped,
    //     which drops every writer), then a restore opens a writer on the
    //     live file and writes a rating: the copy is not put over that
    //     write (FormatWriteSession::commit()), and the save goes back
    //     whole.
    if (wanted("3i")) {
        const ThreeStick s = threeStick(pdbFixtures, olFixture, "held_saves_writer_dropped");
        foldOneLibrary(s);
        const Catalogs before = catalogsOf(s);
        const QString p = s.pioneerQ();
        const QString e = s.libraryQ();
        const auto restore = std::make_shared<OpensLiveWriter>(s, s.file(A04), 5);
        const SaveLoopResult failed =
            save({std::make_shared<AddToPlaylistChange>(p, e, "Q1", s.file(A10), QStringLiteral("a10"), All),
                  std::make_shared<MeetsDamagedRow>(), restore},
                 p, e);
        const std::string log = logOf(s.root);
        assert(contains(log, oneLibraryCopy) && "precondition: the copy was taken");
        assert(contains(log, "skipped \"Meets a damaged Engine row\"") && "precondition: the damaged row skipped");
        assert(restore->wroteOn() == pathToUtf8(oneLibraryDb(s)) && "precondition: the restore wrote the live file");
        if (failed.error.isEmpty()) {
            std::cerr << "3i: the save did not refuse\n";
        }
        assert(failed.error.contains(QStringLiteral("written outside the scratch-built copy")) && failed.rolledBack
               && "the copy refused");
        assert(!contains(log, "committed the onelibrary scratch copy"));
        const Catalogs after = catalogsOf(s);
        assert(after.pdb == before.pdb && after.oneLibrary == before.oneLibrary && after.engine == before.engine
               && "the three catalogs the bytes they were, the rating not left behind");
        for (const auto &f : sidecarsOf(s)) {
            std::cerr << "3i left beside: " << f << "\n";
        }
        assert(sidecarsOf(s).empty());
        std::cout << "case 3i (the copy's writer dropped, then a write on the live file: the copy refused, the save "
                     "back whole) OK\n";
    }

    // 3f. A log appears beside the stick's exportLibrary.db while the save
    //     builds its copy: the copy is not put over it, and what the save
    //     wrote goes back, m.db too, whose copy was committed before. The
    //     log is another program's, so it stays and is named (#271).
    if (wanted("3f")) {
        const ThreeStick s = threeStick(pdbFixtures, olFixture, "held_saves_live_log");
        foldOneLibrary(s);
        const Catalogs before = catalogsOf(s);
        const QString p = s.pioneerQ();
        const QString e = s.libraryQ();
        const SaveLoopResult failed =
            save({std::make_shared<AddToPlaylistChange>(p, e, "Q1", s.file(A10), QStringLiteral("a10"), All),
                  std::make_shared<PutsLogBesideLive>(s)},
                 p, e);
        const std::string log = logOf(s.root);
        assert(contains(log, oneLibraryCopy) && "precondition: the copy was taken");
        assert(contains(log, "has a log beside it; not committing") && "the commit refused");
        assert(!contains(log, "committed the onelibrary scratch copy"));
        assert(failed.error.contains(QStringLiteral("changed during the save")));
        assert(failed.error.contains(QStringLiteral("another program changed the rekordbox library")) && !failed.rolledBack);
        const Catalogs after = catalogsOf(s);
        assert(after.pdb == before.pdb && "export.pdb the bytes it was");
        assert(after.oneLibrary == before.oneLibrary && "exportLibrary.db the bytes it was");
        assert(after.engine == before.engine && "m.db the bytes it was, its committed copy put back");
        for (const auto &f : sidecarsOf(s)) {
            std::cerr << "3f left beside: " << f << "\n";
        }
        assert(sidecarsOf(s).size() == 1 && "nothing beside the databases but that log");
        assert(testing::fileBytes(pathFromUtf8(pathToUtf8(oneLibraryDb(s)) + "-wal")) == std::string(4096, 'x')
               && "the log as the other program left it");
        std::cout << "case 3f (a log beside the live database at the commit: the copy refused, the log left, the "
                     "rest back) OK\n";
    }

    // 3g. The scratch copy cannot be folded into one file -- a reader holds
    //     a read transaction on it through the commit: the copy is refused
    //     and the save goes back whole.
    if (wanted("3g")) {
        const ThreeStick s = threeStick(pdbFixtures, olFixture, "held_saves_unfolded");
        foldOneLibrary(s);
        const Catalogs before = catalogsOf(s);
        const QString p = s.pioneerQ();
        const QString e = s.libraryQ();
        const auto holder = std::make_shared<HoldsScratchOpen>(s);
        const SaveLoopResult failed =
            save({std::make_shared<AddToPlaylistChange>(p, e, "Q1", s.file(A10), QStringLiteral("a10"), All), holder},
                 p, e);
        holder->release();
        const std::string log = logOf(s.root);
        assert(contains(log, oneLibraryCopy) && "precondition: the copy was taken");
        assert(contains(log, "the onelibrary scratch copy is not one file") && "the commit refused");
        assert(!contains(log, "committed the onelibrary scratch copy"));
        assert(failed.error.contains(QStringLiteral("could not be folded")) && failed.rolledBack);
        const Catalogs after = catalogsOf(s);
        assert(after.pdb == before.pdb && after.oneLibrary == before.oneLibrary && after.engine == before.engine
               && "the three catalogs the bytes they were");
        for (const auto &f : sidecarsOf(s)) {
            std::cerr << "3g left beside: " << f << "\n";
        }
        assert(sidecarsOf(s).empty());
        std::cout << "case 3g (a scratch copy that cannot be folded: refused, the save back whole) OK\n";
    }

    // 3j. A -journal left beside m.db (a write left half done, which SQLite
    //     puts back on the next open): the copy of m.db alone would not
    //     have it, so Engine is written directly; OneLibrary still takes
    //     its copy.
    if (wanted("3j")) {
        const ThreeStick s = threeStick(pdbFixtures, olFixture, "held_saves_engine_journal");
        foldOneLibrary(s);
        const fs::path journal = pathFromUtf8(pathToUtf8(engineDb(s)) + "-journal");
        std::ofstream(journal, std::ios::binary) << std::string(512, '\0');
        requireSaved(save({std::make_shared<AddToPlaylistChange>(s.pioneerQ(), s.libraryQ(), "Q1", s.file(A10),
                                                                 QStringLiteral("a10"), All)},
                          s.pioneerQ(), s.libraryQ()));
        const std::string log = logOf(s.root);
        assert(!contains(log, engineCopy) && "a -journal beside m.db: no copy, written directly");
        assert(contains(log, oneLibraryCopy) && "OneLibrary is one file and still takes its copy");
        const std::vector<std::string> q1{"a01.mp3", "a02.mp3", "a03.mp3", "a04.mp3", "a05.mp3", "a10.mp3"};
        assert(playlistInThree(s, "Q1") == (InThree{q1, q1, q1}));
        std::cout << "case 3j (a -journal beside m.db: Engine written directly, not through a copy) OK\n";
    }

    // 3k. The stick's exportLibrary.db with frames in its -wal (as the
    //     fixture comes): no copy of it, the add written through SQLite,
    //     which reads the log; Engine still takes its copy.
    if (wanted("3k")) {
        const ThreeStick s = threeStick(pdbFixtures, olFixture, "held_saves_live_wal");
        foldOneLibrary(s);
        {
            // A write left in the log: the pair as it is while the writing
            // connection is open, put back after it closed (closing folds).
            namespace ol = infrastructure::onelibrary;
            const std::string db = pathToUtf8(oneLibraryDb(s));
            const fs::path held = testing::scratchRoot() / "held_saves_live_wal_pair";
            fs::remove_all(held);
            fs::create_directories(held);
            {
                ol::SqlCipherLibrary lib;
                ol::SqlCipherDb conn(lib, db, /*readOnly=*/false);
                conn.exec(ol::oneLibraryKeyPragma(db));
                conn.exec("PRAGMA wal_autocheckpoint=0;");
                conn.exec("CREATE TABLE seabass_test_logged (x INTEGER); INSERT INTO seabass_test_logged VALUES (1);");
                fs::copy_file(pathFromUtf8(db), held / "db");
                fs::copy_file(pathFromUtf8(db + "-wal"), held / "wal");
            }
            fs::copy_file(held / "db", pathFromUtf8(db), fs::copy_options::overwrite_existing);
            fs::copy_file(held / "wal", pathFromUtf8(db + "-wal"), fs::copy_options::overwrite_existing);
            fs::remove(pathFromUtf8(db + "-shm"));
        }
        assert(FormatWriteSession::walBytesOf(pathToUtf8(oneLibraryDb(s))).value_or(0) > 0
               && "precondition: frames in the live -wal");
        requireSaved(save({std::make_shared<AddToPlaylistChange>(s.pioneerQ(), s.libraryQ(), "Q1", s.file(A10),
                                                                 QStringLiteral("a10"), All)},
                          s.pioneerQ(), s.libraryQ()));
        const std::string log = logOf(s.root);
        assert(!contains(log, oneLibraryCopy) && "frames in the live -wal: no copy taken");
        assert(contains(log, engineCopy));
        const std::vector<std::string> q1{"a01.mp3", "a02.mp3", "a03.mp3", "a04.mp3", "a05.mp3", "a10.mp3"};
        assert(playlistInThree(s, "Q1") == (InThree{q1, q1, q1}) && "the add is on the stick");
        {
            namespace ol = infrastructure::onelibrary;
            const std::string db = pathToUtf8(oneLibraryDb(s));
            ol::SqlCipherLibrary lib;
            ol::SqlCipherDb conn(lib, db, /*readOnly=*/true);
            conn.exec(ol::oneLibraryKeyPragma(db));
            ol::SqlCipherStatement read(conn, "SELECT x FROM seabass_test_logged;");
            assert(read.step() && read.columnInt64(0) == 1 && "the row that was in the log is still there");
        }
        std::cout << "case 3k (frames in the live -wal: OneLibrary written directly, not through a copy) OK\n";
    }

    // 3l. A playlist-only save of one add against an m.db too large for one
    //     edit to pay for copying it twice: Engine is written directly.
    //     With nothing measured for the stick, the estimate's own fallbacks
    //     decide.
    if (wanted("3l")) {
        const ThreeStick s = threeStick(pdbFixtures, olFixture, "held_saves_engine_large");
        foldOneLibrary(s);
        {
            sqlite3 *db = nullptr;
            assert(sqlite3_open(pathToUtf8(engineDb(s)).c_str(), &db) == SQLITE_OK);
            assert(sqlite3_exec(db, "CREATE TABLE TestPadding (bytes BLOB); INSERT INTO TestPadding VALUES (zeroblob(8388608));",
                                nullptr, nullptr, nullptr)
                   == SQLITE_OK);
            sqlite3_close(db);
        }
        assert(fs::file_size(engineDb(s)) > 8u * 1024 * 1024 && sidecarsOf(s).empty());
        requireSaved(save({std::make_shared<AddToPlaylistChange>(s.pioneerQ(), s.libraryQ(), "Q1", s.file(A10),
                                                                 QStringLiteral("a10"), All)},
                          s.pioneerQ(), s.libraryQ()));
        const std::string log = logOf(s.root);
        assert(!contains(log, engineCopy) && "one add against a large m.db: written directly");
        assert(contains(log, oneLibraryCopy) && "the small exportLibrary.db still takes its copy");
        const std::vector<std::string> q1{"a01.mp3", "a02.mp3", "a03.mp3", "a04.mp3", "a05.mp3", "a10.mp3"};
        assert(playlistInThree(s, "Q1") == (InThree{q1, q1, q1}));
        std::cout << "case 3l (one add against a large m.db: Engine written directly, the copy declined) OK\n";
    }

    // 3m. Something writes the stick's m.db itself while the save builds its
    //     copy, and leaves no log (m.db keeps a rollback journal): the file
    //     changed since the copy was taken, so the copy is not put over it.
    //     m.db stays as it was written there, and is named (#271); the
    //     other two go back.
    if (wanted("3m")) {
        const ThreeStick s = threeStick(pdbFixtures, olFixture, "held_saves_live_engine_written");
        foldOneLibrary(s);
        const QString p = s.pioneerQ();
        const QString e = s.libraryQ();
        const SaveLoopResult failed =
            save({std::make_shared<AddToPlaylistChange>(p, e, "Q1", s.file(A10), QStringLiteral("a10"), All),
                  std::make_shared<WritesLiveEngine>(s)},
                 p, e);
        const std::string log = logOf(s.root);
        assert(contains(log, engineCopy) && "precondition: the copy was taken");
        assert(contains(log, "was written since the scratch copy was taken") && "the commit refused");
        assert(!contains(log, "committed the engine scratch copy"));
        assert(failed.error.contains(QStringLiteral("changed during the save")));
        assert(failed.error.contains(QStringLiteral("another program changed the Engine library")) && !failed.rolledBack);
        assert(sidecarsOf(s).empty());
        {
            sqlite3 *db = nullptr;
            assert(sqlite3_open_v2(pathToUtf8(engineDb(s)).c_str(), &db, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK);
            assert(sqlite3_exec(db, "SELECT x FROM TestForeign;", nullptr, nullptr, nullptr) == SQLITE_OK
                   && "what the other program wrote is still there");
            sqlite3_close(db);
        }
        const std::vector<std::string> q1{"a01.mp3", "a02.mp3", "a03.mp3", "a04.mp3", "a05.mp3"};
        assert(playlistInThree(s, "Q1") == (InThree{q1, q1, q1}) && "the add went back in all three");
        std::cout << "case 3m (m.db written beside the save: the copy refused, m.db left, the rest back) OK\n";
    }

    // 3n. What saves measured of the stick decides the route, and a save
    //     measures what it wrote. One add against an m.db of about the
    //     size of a real library's (3.6 MB): unmeasured, Engine is written
    //     directly and the save times that edit and its Undo copy; with a
    //     stick measured to write fast and to take half a second per edit,
    //     the same add takes the copy; measured slow to write, OneLibrary
    //     is written directly too and its edit and fold are timed.
    if (wanted("3n")) {
        const auto padded = [&](const char *name) {
            ThreeStick s = threeStick(pdbFixtures, olFixture, name);
            foldOneLibrary(s);
            sqlite3 *db = nullptr;
            assert(sqlite3_open(pathToUtf8(engineDb(s)).c_str(), &db) == SQLITE_OK);
            assert(sqlite3_exec(db, "CREATE TABLE TestPadding (bytes BLOB); INSERT INTO TestPadding VALUES (zeroblob(3670016));",
                                nullptr, nullptr, nullptr)
                   == SQLITE_OK);
            sqlite3_close(db);
            assert(fs::file_size(engineDb(s)) > 3u * 1024 * 1024 && sidecarsOf(s).empty());
            return s;
        };
        const auto addOne = [](const ThreeStick &s) -> Changes {
            return {std::make_shared<AddToPlaylistChange>(s.pioneerQ(), s.libraryQ(), "Q1", s.file(A10),
                                                          QStringLiteral("a10"), All)};
        };
        const std::vector<std::string> q1{"a01.mp3", "a02.mp3", "a03.mp3", "a04.mp3", "a05.mp3", "a10.mp3"};
        {
            const ThreeStick s = padded("held_saves_measured_none");
            const auto mdb = fs::file_size(engineDb(s));
            SaveContext::WriteMeasurements m;
            requireSaved(save(addOne(s), s.pioneerQ(), s.libraryQ(), &m));
            const std::string log = logOf(s.root);
            assert(!contains(log, engineCopy) && "unmeasured: one add written directly");
            assert(contains(log, oneLibraryCopy));
            assert(m.engineEdits == 1 && m.engineEditSeconds > 0.0 && "the direct Engine edit was timed");
            assert(m.oneLibraryEdits == 0 && m.folds == 0 && "OneLibrary went through its copy: no edit to time");
            // The only write sample a save can take is a scratch commit:
            // here OneLibrary's, of exportLibrary.db (or none, under the
            // megabyte a sample needs). Never the Undo copy of m.db.
            const auto exported = fs::file_size(oneLibraryDb(s));
            std::cerr << "3n: " << m.writeBytes << " byte(s) measured written, m.db " << mdb << ", exportLibrary.db "
                      << exported << "\n";
            assert((m.writeBytes == 0 || m.writeBytes == exported) && "only the scratch commit is a write sample");
            assert(playlistInThree(s, "Q1") == (InThree{q1, q1, q1}));
        }
        {
            const ThreeStick s = padded("held_saves_measured_fast");
            SaveContext::StickWriteCosts costs;
            costs.measured.writeBytesPerSec = 30.0 * 1024 * 1024;
            costs.measured.engineEditSeconds = 0.5;
            SaveContext::setDefaultStickWriteCostsForTesting(costs);
            SaveContext::WriteMeasurements m;
            requireSaved(save(addOne(s), s.pioneerQ(), s.libraryQ(), &m));
            SaveContext::setDefaultStickWriteCostsForTesting(std::nullopt);
            const std::string log = logOf(s.root);
            assert(contains(log, engineCopy) && "measured: 0.5 s for the edit against 0.44 s for the copy");
            assert(m.engineEdits == 0 && "an edit on the copy is not a direct edit");
            assert(m.writeBytes >= fs::file_size(engineDb(s)) && "the scratch commit was timed");
            assert(playlistInThree(s, "Q1") == (InThree{q1, q1, q1}));
        }
        {
            const ThreeStick s = padded("held_saves_measured_slow");
            SaveContext::StickWriteCosts costs;
            costs.measured.writeBytesPerSec = 0.5 * 1024 * 1024;
            costs.measured.engineEditSeconds = 0.01;
            costs.measured.oneLibraryEditSeconds = 0.01;
            costs.measured.foldSeconds = 0.01;
            SaveContext::setDefaultStickWriteCostsForTesting(costs);
            SaveContext::WriteMeasurements m;
            requireSaved(save(addOne(s), s.pioneerQ(), s.libraryQ(), &m));
            SaveContext::setDefaultStickWriteCostsForTesting(std::nullopt);
            const std::string log = logOf(s.root);
            assert(!contains(log, engineCopy) && !contains(log, oneLibraryCopy) && "measured slow: both direct");
            assert(m.engineEdits == 1 && m.engineEditSeconds > 0.0);
            assert(m.oneLibraryEdits == 1 && m.oneLibraryEditSeconds > 0.0 && "the direct OneLibrary edit was timed");
            assert(m.folds == 1 && m.foldSeconds > 0.0 && "its fold was timed");
            assert(playlistInThree(s, "Q1") == (InThree{q1, q1, q1}));
        }
        std::cout << "case 3n (measured costs pick the route; a save times its edits, fold and big writes) OK\n";
    }

    const std::string undoAlongside = "taken while the changes were applied to local copies";

    // 3o. A save of playlist edits alone takes its undo copy while the
    //     changes are applied to the local copies: the copy is registered
    //     after them, before the commit, and Undo Last Save restores from it.
    if (wanted("3o")) {
        const ThreeStick s = threeStick(pdbFixtures, olFixture, "held_saves_undo_alongside");
        foldOneLibrary(s);
        levelImportRecord(s);
        const Catalogs before = catalogsOf(s);
        const QString p = s.pioneerQ();
        const QString e = s.libraryQ();
        // The copy waits, so the changes are certain to be applied first.
        SaveContext::setUndoCopyDelayForTesting(std::chrono::milliseconds(300));
        SaveContext::WriteMeasurements m;
        const SaveLoopResult saved = save(
            {std::make_shared<CreatePlaylistChange>(p, e, "Fresh", All),
             std::make_shared<AddToPlaylistChange>(p, e, "Fresh", s.file(A02), QStringLiteral("a02"), All),
             std::make_shared<MoveInPlaylistChange>(p, e, "Q1", s.file(A05), QStringLiteral("a05"), 0, All)},
            p, e, &m);
        SaveContext::setUndoCopyDelayForTesting(std::chrono::milliseconds(0));
        requireSaved(saved);
        const std::string log = logOf(s.root);
        assert(contains(log, undoAlongside) && "the undo copy ran alongside the changes");
        const size_t applied = log.find(engineCopy);
        const size_t backedUp = log.find(": backed up ");
        const size_t committed = log.find("committed the engine scratch copy (");
        assert(applied != std::string::npos && backedUp != std::string::npos && committed != std::string::npos);
        assert(applied < backedUp && "the changes were applied before the copy was registered");
        // None of them waited for it: export.pdb's rows are held until the
        // commit, and the later changes find the writer on the copy.
        const size_t lastChange = log.find("playlist-move: moved ");
        assert(lastChange != std::string::npos && lastChange < backedUp && "no change waited for the copy");
        assert(m.oneLibraryEdits == 0 && m.engineEdits == 0 && "every edit went to a copy");
        assert(backedUp < committed && "the copy was complete before the stick was committed");
        // Before the reads below: reading the databases leaves their own.
        assert(sidecarsOf(s).empty());
        assert(playlistInThree(s, "Fresh") == (InThree{{"a02.mp3"}, {"a02.mp3"}, {"a02.mp3"}}));
        const std::vector<std::string> q1{"a05.mp3", "a01.mp3", "a02.mp3", "a03.mp3", "a04.mp3"};
        assert(playlistInThree(s, "Q1") == (InThree{q1, q1, q1}));

        requireSaved(testing::undoSave(saved, p, e));
        const Catalogs after = catalogsOf(s);
        assert(after.pdb == before.pdb && after.oneLibrary == before.oneLibrary && after.engine == before.engine
               && "Undo Last Save restored all three from the copy taken alongside");
        std::cout << "case 3o (the undo copy runs alongside the changes, is complete before the commit, and Undo "
                     "restores from it) OK\n";
    }

    // 3p. An undo copy alongside that fails fails the save: the stick's
    //     catalogs are the bytes they were and no record is left behind.
    //     A file where the backups folder goes is what makes it fail.
    if (wanted("3p")) {
        const ThreeStick s = threeStick(pdbFixtures, olFixture, "held_saves_undo_alongside_fails");
        foldOneLibrary(s);
        const Catalogs before = catalogsOf(s);
        const fs::path backups = pathFromUtf8(infrastructure::backup::backupDirForStickRoot(pathToUtf8(s.root)));
        fs::create_directories(backups.parent_path());
        std::ofstream(backups) << "in the way";
        const QString p = s.pioneerQ();
        const QString e = s.libraryQ();
        const SaveLoopResult saved = save(
            {std::make_shared<CreatePlaylistChange>(p, e, "Fresh", All),
             std::make_shared<AddToPlaylistChange>(p, e, "Fresh", s.file(A02), QStringLiteral("a02"), All)},
            p, e);
        std::cerr << "3p error: " << saved.error.toStdString() << "\n";
        assert(saved.error.contains(QStringLiteral("could not back up before saving")));
        const std::string log = logOf(s.root);
        assert(contains(log, "save: could not back up before saving")
               && "the copy alongside failed, at its join, not the copy taken before");
        assert(!contains(log, undoAlongside));
        assert(!contains(log, "committed the engine scratch copy (")
               && !contains(log, "committed the onelibrary scratch copy (") && "nothing committed");
        const Catalogs after = catalogsOf(s);
        assert(after.pdb == before.pdb && after.oneLibrary == before.oneLibrary && after.engine == before.engine
               && "the stick's catalogs untouched");
        assert(fs::is_regular_file(backups) && "no records: the backups folder never came to be");
        assert(sidecarsOf(s).empty());
        std::cout << "case 3p (an undo copy alongside that fails fails the save, the stick untouched) OK\n";
    }

    // 3q. Measured slow to write, both databases are written straight on
    //     the stick: the undo copy alongside is joined before the first of
    //     those writes, so it holds the files as they were, and Undo Last
    //     Save restores them. The copy waits long enough that a write not
    //     waiting for it would land first.
    if (wanted("3q")) {
        const ThreeStick s = threeStick(pdbFixtures, olFixture, "held_saves_undo_alongside_direct");
        foldOneLibrary(s);
        levelImportRecord(s);
        const Catalogs before = catalogsOf(s);
        const QString p = s.pioneerQ();
        const QString e = s.libraryQ();
        SaveContext::StickWriteCosts costs;
        costs.measured.writeBytesPerSec = 0.5 * 1024 * 1024;
        costs.measured.engineEditSeconds = 0.01;
        costs.measured.oneLibraryEditSeconds = 0.01;
        costs.measured.foldSeconds = 0.01;
        SaveContext::setDefaultStickWriteCostsForTesting(costs);
        SaveContext::setUndoCopyDelayForTesting(std::chrono::milliseconds(500));
        const SaveLoopResult saved = save(
            {std::make_shared<AddToPlaylistChange>(p, e, "Q1", s.file(A10), QStringLiteral("a10"), All),
             std::make_shared<RemoveFromPlaylistChange>(p, e, "Q1", s.file(A03), QStringLiteral("a03"), All)},
            p, e);
        SaveContext::setUndoCopyDelayForTesting(std::chrono::milliseconds(0));
        SaveContext::setDefaultStickWriteCostsForTesting(std::nullopt);
        requireSaved(saved);
        const std::string log = logOf(s.root);
        assert(!contains(log, engineCopy) && !contains(log, oneLibraryCopy) && "precondition: both written directly");
        assert(contains(log, undoAlongside) && "precondition: the copy ran alongside");
        const std::vector<std::string> q1{"a01.mp3", "a02.mp3", "a04.mp3", "a05.mp3", "a10.mp3"};
        assert(playlistInThree(s, "Q1") == (InThree{q1, q1, q1}));

        requireSaved(testing::undoSave(saved, p, e));
        const Catalogs after = catalogsOf(s);
        assert(after.engine == before.engine && "m.db as it was: the copy was taken before the direct write");
        assert(after.oneLibrary == before.oneLibrary && "exportLibrary.db as it was");
        assert(after.pdb == before.pdb);
        std::cout << "case 3q (written straight on the stick, the undo copy alongside is complete first: Undo "
                     "restores the files as they were) OK\n";
    }

    // 3r. Measured slow to write but slow to edit OneLibrary: Engine is
    //     written straight on the stick while OneLibrary goes through its
    //     copy, so nothing on the OneLibrary side joins the undo copy and
    //     Engine's own write must wait for it. Undo Last Save restores m.db
    //     as it was.
    if (wanted("3r")) {
        const ThreeStick s = threeStick(pdbFixtures, olFixture, "held_saves_undo_alongside_engine_direct");
        foldOneLibrary(s);
        levelImportRecord(s);
        const Catalogs before = catalogsOf(s);
        const QString p = s.pioneerQ();
        const QString e = s.libraryQ();
        SaveContext::StickWriteCosts costs;
        costs.measured.writeBytesPerSec = 0.5 * 1024 * 1024;
        costs.measured.engineEditSeconds = 0.01;
        costs.measured.oneLibraryEditSeconds = 10.0;
        costs.measured.foldSeconds = 10.0;
        SaveContext::setDefaultStickWriteCostsForTesting(costs);
        SaveContext::setUndoCopyDelayForTesting(std::chrono::milliseconds(500));
        const SaveLoopResult saved = save(
            {std::make_shared<AddToPlaylistChange>(p, e, "Q1", s.file(A10), QStringLiteral("a10"), All),
             std::make_shared<RemoveFromPlaylistChange>(p, e, "Q1", s.file(A03), QStringLiteral("a03"), All)},
            p, e);
        SaveContext::setUndoCopyDelayForTesting(std::chrono::milliseconds(0));
        SaveContext::setDefaultStickWriteCostsForTesting(std::nullopt);
        requireSaved(saved);
        const std::string log = logOf(s.root);
        assert(!contains(log, engineCopy) && "precondition: Engine written directly");
        assert(contains(log, oneLibraryCopy) && "precondition: OneLibrary through its copy");
        assert(contains(log, undoAlongside) && "precondition: the copy ran alongside");
        const std::vector<std::string> q1{"a01.mp3", "a02.mp3", "a04.mp3", "a05.mp3", "a10.mp3"};
        assert(playlistInThree(s, "Q1") == (InThree{q1, q1, q1}));

        requireSaved(testing::undoSave(saved, p, e));
        const Catalogs after = catalogsOf(s);
        assert(after.engine == before.engine && "m.db as it was: the copy was taken before Engine's direct write");
        assert(after.oneLibrary == before.oneLibrary && after.pdb == before.pdb);
        std::cout << "case 3r (Engine straight on the stick, OneLibrary through its copy: Engine's write waits for "
                     "the undo copy, Undo restores m.db as it was) OK\n";
    }

    // 3t. Another program has export.pdb open with no sharing as the undo
    //     copy alongside reads it (#271): that copy ends at once, and it is
    //     taken again on the save's own thread, where the save may wait and
    //     says so. The save lands whole, with its undo. 3u: that program
    //     changed the file as well, after the save had read its rows: the
    //     save stops and leaves that file as the program left it.
    for (const bool changes : {false, true}) {
        if (!wanted(changes ? "3u" : "3t")) {
            continue;
        }
        const ThreeStick s = threeStick(pdbFixtures, olFixture, changes ? "held_saves_undo_alongside_changed"
                                                                        : "held_saves_undo_alongside_held");
        foldOneLibrary(s);
        levelImportRecord(s);
        const Catalogs before = catalogsOf(s);
        const QString p = s.pioneerQ();
        const QString e = s.libraryQ();
        const fs::path pdb = s.pioneer / "rekordbox" / "export.pdb";
        const auto savesThread = std::this_thread::get_id();
        std::atomic<int> refusedAlongside{0};
        infrastructure::fileIsUnreadableForTesting() = [&](const std::string &path) {
            if (!isFile(path, pdb) || std::this_thread::get_id() == savesThread) {
                return false;
            }
            if (refusedAlongside++ == 0 && changes) {
                std::ofstream(pdb, std::ios::binary | std::ios::app) << "theirs";
            }
            return true;
        };
        // The copy waits, so the rows of export.pdb are read before it.
        SaveContext::setUndoCopyDelayForTesting(std::chrono::milliseconds(500));
        const SaveLoopResult saved =
            save({std::make_shared<AddToPlaylistChange>(p, e, "Q1", s.file(A10), QStringLiteral("a10"), All),
                  std::make_shared<RemoveFromPlaylistChange>(p, e, "Q1", s.file(A03), QStringLiteral("a03"), All)},
                 p, e);
        SaveContext::setUndoCopyDelayForTesting(std::chrono::milliseconds(0));
        infrastructure::fileIsUnreadableForTesting() = nullptr;
        const std::string log = logOf(s.root);
        assert(refusedAlongside > 0 && "precondition: the copy alongside met the open file");
        assert(contains(log, "the undo copy met an open file and is taken again"));
        // Owed when a change asked for it, and said so once, before it is
        // there. Both changes ask for exportLibrary.db.
        const std::string owed = "exportLibrary.db has no undo copy of its own yet";
        const std::size_t said = log.find(owed);
        assert(contains(log, "export.pdb has no undo copy of its own yet"));
        assert(said != std::string::npos && log.find(owed, said + 1) == std::string::npos);
        const std::size_t taken = log.find("file(s) taken again, after another program had one of them open");
        assert(changes ? taken == std::string::npos : taken != std::string::npos && said < taken);
        assert(sidecarsOf(s).empty());
        if (changes) {
            std::cerr << "3u error: " << saved.error.toStdString() << "\n";
            assert(saved.error.contains(QStringLiteral("export.pdb was changed by another program")));
            const Catalogs after = catalogsOf(s);
            assert(after.pdb == before.pdb + "theirs" && "export.pdb as the other program left it");
            assert(after.oneLibrary == before.oneLibrary && after.engine == before.engine);
            std::cout << "case 3u (a file changed before the undo copy is taken again is left alone) OK\n";
            continue;
        }
        requireSaved(saved);
        const std::vector<std::string> q1{"a01.mp3", "a02.mp3", "a04.mp3", "a05.mp3", "a10.mp3"};
        assert(playlistInThree(s, "Q1") == (InThree{q1, q1, q1}));
        requireSaved(testing::undoSave(saved, p, e));
        const Catalogs after = catalogsOf(s);
        assert(after.pdb == before.pdb && after.oneLibrary == before.oneLibrary && after.engine == before.engine
               && "Undo Last Save restored all three from the copy taken again");
        std::cout << "case 3t (an undo copy alongside that meets an open file is taken again by the save) OK\n";
    }

    // 3v. A save that waited for a file another program has open does not
    //     count what waited as the stick's speed (#271). The scratch commit
    //     of a large m.db; then, written straight on the stick, the first of
    //     two playlist edits, with the second still timed. The same saves
    //     without a wait count all of it. The file is let go once the save
    //     has tried it twice, so nothing here leans on a clock.
    if (wanted("3v")) {
        const auto padded = [&](const std::string &name) {
            ThreeStick s = threeStick(pdbFixtures, olFixture, name.c_str());
            foldOneLibrary(s);
            sqlite3 *db = nullptr;
            assert(sqlite3_open(pathToUtf8(engineDb(s)).c_str(), &db) == SQLITE_OK);
            assert(sqlite3_exec(db, "CREATE TABLE TestPadding (bytes BLOB); INSERT INTO TestPadding VALUES (zeroblob(3670016));",
                                nullptr, nullptr, nullptr)
                   == SQLITE_OK);
            sqlite3_close(db);
            return s;
        };
        const auto savesThread = std::this_thread::get_id();
        for (const bool waits : {false, true}) {
            const std::string suffix = waits ? "_waited" : "_free";
            // Held until the save has found it so twice; only on the save's
            // own thread, not by the undo copy alongside.
            const auto holdUntilTriedTwice = [&](const ThreeStick &s) {
                return [&, held = engineDb(s), from = infrastructure::openFileWaits()](const std::string &path) {
                    // The same file by `/` or by `\` is the same file on Windows.
                    return waits && isFile(path, held) && std::this_thread::get_id() == savesThread
                        && infrastructure::openFileWaits() - from < 2;
                };
            };
            {
                const ThreeStick s = padded("held_saves_commit" + suffix);
                SaveContext::StickWriteCosts costs;
                costs.measured.writeBytesPerSec = 30.0 * 1024 * 1024;
                costs.measured.engineEditSeconds = 0.5;
                SaveContext::setDefaultStickWriteCostsForTesting(costs);
                SaveContext::WriteMeasurements m;
                const auto before = infrastructure::openFileWaits();
                infrastructure::fileIsOpenForTesting() = holdUntilTriedTwice(s);
                const SaveLoopResult saved =
                    save({std::make_shared<AddToPlaylistChange>(s.pioneerQ(), s.libraryQ(), "Q1", s.file(A10),
                                                                 QStringLiteral("a10"), All)},
                         s.pioneerQ(), s.libraryQ(), &m);
                infrastructure::fileIsOpenForTesting() = nullptr;
                SaveContext::setDefaultStickWriteCostsForTesting(std::nullopt);
                requireSaved(saved);
                const auto waited = infrastructure::openFileWaits() - before;
                const std::string log = logOf(s.root);
                assert(contains(log, "committed the engine scratch copy (") && "precondition: m.db through its copy");
                assert((waited >= 2) == waits && (waits || waited == 0) && "precondition: the commit waited, or did not");
                std::cerr << "3v" << suffix << ": " << m.writeBytes << " byte(s) measured in " << m.writeSeconds << " s\n";
                if (waits) {
                    assert(m.writeBytes == 0 && m.writeSeconds == 0.0 && "a commit that waited is no write sample");
                } else {
                    assert(m.writeBytes >= fs::file_size(engineDb(s)) && m.writeSeconds > 0.0
                           && "a commit that did not wait is one");
                }
            }
            {
                const ThreeStick s = padded("held_saves_edit" + suffix);
                const QString p = s.pioneerQ();
                const QString e = s.libraryQ();
                SaveContext::StickWriteCosts costs;
                costs.measured.writeBytesPerSec = 0.5 * 1024 * 1024;
                costs.measured.engineEditSeconds = 0.01;
                costs.measured.oneLibraryEditSeconds = 0.01;
                costs.measured.foldSeconds = 0.01;
                SaveContext::setDefaultStickWriteCostsForTesting(costs);
                SaveContext::WriteMeasurements m;
                const auto before = infrastructure::openFileWaits();
                infrastructure::fileIsUnreadableForTesting() = holdUntilTriedTwice(s);
                const SaveLoopResult saved = save(
                    {std::make_shared<AddToPlaylistChange>(p, e, "Q1", s.file(A10), QStringLiteral("a10"), All),
                     std::make_shared<RemoveFromPlaylistChange>(p, e, "Q1", s.file(A03), QStringLiteral("a03"), All)},
                    p, e, &m);
                infrastructure::fileIsUnreadableForTesting() = nullptr;
                SaveContext::setDefaultStickWriteCostsForTesting(std::nullopt);
                requireSaved(saved);
                const auto waited = infrastructure::openFileWaits() - before;
                const std::string log = logOf(s.root);
                assert(!contains(log, engineCopy) && !contains(log, oneLibraryCopy) && "precondition: both direct");
                assert((waited >= 2) == waits && (waits || waited == 0) && "precondition: the first edit waited, or did not");
                std::cerr << "3v" << suffix << ": " << m.engineEdits << " Engine and " << m.oneLibraryEdits
                          << " OneLibrary edit(s) measured\n";
                const int counted = waits ? 1 : 2;
                assert(m.engineEdits == counted && "an Engine edit that waited is not measured, the others are");
                assert(m.oneLibraryEdits == counted && "a OneLibrary edit that waited is not measured, the others are");
                const std::vector<std::string> q1{"a01.mp3", "a02.mp3", "a04.mp3", "a05.mp3", "a10.mp3"};
                assert(playlistInThree(s, "Q1") == (InThree{q1, q1, q1}));
            }
        }
        std::cout << "case 3v (what waited for an open file does not count as the stick's speed, the rest does) OK\n";
    }

    // 3w. The undo copy alongside met a file held with no sharing, and the
    //     other program lets go of it as the save waits: with another time
    //     on the same bytes, as FAT may give it at a close, the save goes
    //     on. 3x: with other bytes of the same size the save stops and
    //     leaves the file. So it does when they were there before the save
    //     put its own copy of the file aside: a copy that holds them proves
    //     nothing. Written straight on the stick, so that no scratch copy's
    //     own check stands in for this one; and then through scratch copies.
    // Nor does the save go on when they were gone again by the time it looks:
    // the copy a rollback puts back would still hold them.
    enum class Theirs { Time, Bytes, BytesBeforeTheCopy, ThereAndBack };
    for (const Theirs theirs : {Theirs::Time, Theirs::Bytes, Theirs::BytesBeforeTheCopy, Theirs::ThereAndBack}) {
        const bool goesOn = theirs == Theirs::Time;
        if (!wanted(goesOn ? "3w" : "3x")) {
            continue;
        }
        // Through scratch copies as well, where the copy is taken again after
        // the last change. Not for bytes there before the save's own copy:
        // a scratch copy made of them holds them, and nothing is lost.
        // Runs 4 to 7: held as soon as the save begins, with the undo copy
        // not delayed, as it is in the app. The save then waits for the file
        // before it can put its own copy aside.
        // Runs 8 and 9: m.db over the bytes the save may hash as it begins,
        // as a real one mostly is. Held at once, nothing says what it held,
        // so the save stops, the known limit, and hashes nothing for it. Not
        // before the save had its own copy of then, that copy says it. Run
        // 10: like 9 within the budget, and the save's own copy does not
        // read. The wait looks twice before it calls the file changed, the
        // copy is read once for both.
        for (const int run : {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10}) {
            const bool overBudget = run == 8 || run == 9;
            const bool copyUnreadable = run == 10;
            const bool engineHeld = run % 2 == 1 || run >= 8;
            const bool scratch = run < 8 && run % 4 >= 2;
            const bool atOnce = run >= 4 && run < 9;
            const bool lands = goesOn && run != 8 && run != 10;
            if (run >= 8 && !goesOn) {
                continue;
            }
            const bool beforeTheCopy = theirs == Theirs::BytesBeforeTheCopy || theirs == Theirs::ThereAndBack;
            if (beforeTheCopy && (scratch || atOnce)) {
                continue;
            }
            const std::string name = std::string("held_saves_let_go_") + std::to_string(static_cast<int>(theirs))
                + (engineHeld ? "_mdb" : "_pdb") + (scratch ? "_scratch" : "")
                + (atOnce ? "_at_once" : "") + (overBudget ? "_over_budget" : "")
                + (copyUnreadable ? "_copy_unreadable" : "");
            const ThreeStick s = threeStick(pdbFixtures, olFixture, name);
            foldOneLibrary(s);
            levelImportRecord(s);
            const Catalogs before = catalogsOf(s);
            const QString p = s.pioneerQ();
            const QString e = s.libraryQ();
            const fs::path held = engineHeld ? engineDb(s) : s.pioneer / "rekordbox" / "export.pdb";
            std::string left = engineHeld ? before.engine : before.pdb;
            const auto letGo = [&] {
                const auto time = fs::last_write_time(held);
                if (!goesOn) {
                    left[left.size() / 2] = static_cast<char>(left[left.size() / 2] ^ 0x5a);
                    std::ofstream(held, std::ios::binary | std::ios::trunc) << left;
                }
                // FAT keeps a time to two seconds.
                fs::last_write_time(held, time + std::chrono::seconds(10));
            };
            const auto savesThread = std::this_thread::get_id();
            std::atomic<bool> met{false};
            std::uint64_t waitsAtFirst = 0;
            bool waiting = false;
            bool gone = false;
            bool begun = false;
            int ownCopyHashed = 0;
            const auto isHeld = [&](const std::string &path) {
                if (contains(path, "seabass-save-checkpoint-")) {
                    ++ownCopyHashed;
                    return copyUnreadable;
                }
                if (!isFile(path, held)) {
                    return false;
                }
                if (std::this_thread::get_id() != savesThread) {
                    met = true;
                    return true;
                }
                if (gone || !(atOnce ? begun : met.load())) {
                    return false;
                }
                if (!std::exchange(waiting, true)) {
                    waitsAtFirst = infrastructure::openFileWaits();
                }
                if (infrastructure::openFileWaits() - waitsAtFirst < 3 || !met) {
                    return true;
                }
                gone = true;
                // Flipped once more, the bytes are what they were.
                if (theirs != Theirs::BytesBeforeTheCopy) {
                    letGo();
                }
                return false;
            };
            infrastructure::fileIsUnreadableForTesting() = isHeld;
            infrastructure::fileIsOpenForTesting() = isHeld;
            SaveContext::StickWriteCosts costs;
            costs.measured.writeBytesPerSec = 0.5 * 1024 * 1024;
            costs.measured.engineEditSeconds = 0.01;
            costs.measured.oneLibraryEditSeconds = 0.01;
            costs.measured.foldSeconds = 0.01;
            if (scratch) {
                costs.measured.writeBytesPerSec = 30.0 * 1024 * 1024;
                costs.measured.engineEditSeconds = 0.5;
                costs.measured.oneLibraryEditSeconds = 0.5;
            }
            SaveContext::setDefaultStickWriteCostsForTesting(costs);
            // The copy waits, so the save has put its own copies aside and
            // read the rows of export.pdb before it.
            SaveContext::setUndoCopyDelayForTesting(std::chrono::milliseconds(atOnce ? 0 : 500));
            if (overBudget) {
                SaveContext::setUndoCopyHashBudgetForTesting(fs::file_size(held) - 1);
            }
            const auto asItBegins = [&] {
                begun = true;
                if (beforeTheCopy) {
                    letGo();
                }
            };
            const SaveLoopResult saved =
                save({std::make_shared<ChangedAsTheSaveBegins>(p, e, s.file(A10), asItBegins)}, p, e);
            SaveContext::setUndoCopyHashBudgetForTesting(std::nullopt);
            SaveContext::setUndoCopyDelayForTesting(std::chrono::milliseconds(0));
            SaveContext::setDefaultStickWriteCostsForTesting(std::nullopt);
            infrastructure::fileIsUnreadableForTesting() = nullptr;
            infrastructure::fileIsOpenForTesting() = nullptr;
            const std::string log = logOf(s.root);
            std::cerr << name << ": " << (saved.error.isEmpty() ? "saved" : saved.error.toStdString()) << "\n";
            assert(met && gone && "precondition: both the copy alongside and the save met the held file");
            assert(contains(log, "the undo copy met an open file and is taken again"));
            // Found changed before the first change ran, no route is taken yet.
            assert(((atOnce && !lands)
                    || (contains(log, engineCopy) == scratch && contains(log, oneLibraryCopy) == scratch))
                   && "precondition: both databases straight on the stick, or both through a copy");
            assert(sidecarsOf(s).empty());
            assert((overBudget || contains(log, "file(s), " + std::to_string(before.pdb.size() + before.engine.size()
                                                                             + before.oneLibrary.size())
                                                    + " bytes, in "))
                   && "what was hashed, and how long it took, is in the log");
            if (run >= 8) {
                std::cerr << name << ": the save's own copy was read " << ownCopyHashed << " time(s) to hash it\n";
                assert(ownCopyHashed == (run == 8 ? 0 : 1) && "hashed only where it can tell something, and once");
                assert(lands
                       || saved.error.contains(
                           copyUnreadable ? QStringLiteral("another program changed it while Seabass waited for it")
                                          : QStringLiteral("m.db was changed by another program while Seabass waited "
                                                           "for an open file. Open the stick again to see what is on "
                                                           "it now.")));
            }
            if (lands) {
                requireSaved(saved);
                const std::vector<std::string> q1{"a01.mp3", "a02.mp3", "a03.mp3", "a04.mp3", "a05.mp3", "a10.mp3"};
                assert(playlistInThree(s, "Q1") == (InThree{q1, q1, q1}));
                requireSaved(testing::undoSave(saved, p, e));
            } else {
                assert(saved.error.contains(QStringLiteral("changed")) && "the save stops");
            }
            const Catalogs after = catalogsOf(s);
            assert(after.pdb == (engineHeld ? before.pdb : left) && "export.pdb");
            assert(after.engine == (engineHeld ? left : before.engine) && "m.db");
            assert(after.oneLibrary == before.oneLibrary && "exportLibrary.db");
        }
        std::cout << (goesOn ? "case 3w (another time on the same bytes is no change: the save goes on) OK\n"
                      : theirs == Theirs::Bytes
                          ? "case 3x (other bytes of the same size stop the save and stay) OK\n"
                      : theirs == Theirs::ThereAndBack
                          ? "case 3x (nor does it go on when only the save's own copy holds them) OK\n"
                          : "case 3x (and so they do when the save's own copy holds them) OK\n");
    }

    // 3y. The rows of export.pdb land between two changes while the undo copy
    //     alongside has yet to read the file: they wait for it, or it would
    //     hold what this save wrote, and an Undo would keep that.
    if (wanted("3y")) {
        const ThreeStick s = threeStick(pdbFixtures, olFixture, "held_saves_landing_waits");
        foldOneLibrary(s);
        levelImportRecord(s);
        const Catalogs before = catalogsOf(s);
        const QString p = s.pioneerQ();
        const QString e = s.libraryQ();
        SaveContext::setUndoCopyDelayForTesting(std::chrono::milliseconds(1500));
        const SaveLoopResult saved =
            save({std::make_shared<AddToPlaylistChange>(p, e, "Q1", s.file(A10), QStringLiteral("a10"), All),
                  std::make_shared<LandsTheRowsBefore>(p, e, "Q1", s.file(A03), QStringLiteral("a03"), All)},
                 p, e);
        SaveContext::setUndoCopyDelayForTesting(std::chrono::milliseconds(0));
        requireSaved(saved);
        const std::vector<std::string> q1{"a01.mp3", "a02.mp3", "a04.mp3", "a05.mp3", "a10.mp3"};
        assert(playlistInThree(s, "Q1") == (InThree{q1, q1, q1}));
        requireSaved(testing::undoSave(saved, p, e));
        const Catalogs after = catalogsOf(s);
        assert(after.pdb == before.pdb && "the undo copy holds export.pdb as it was before the save");
        assert(after.oneLibrary == before.oneLibrary && after.engine == before.engine);
        std::cout << "case 3y (rows that land between changes wait for the undo copy) OK\n";
    }

    // 3z. export.pdb held as its rows land, after the undo copy is there, and
    //     changed before it is let go: the wait itself sees that, and the
    //     refusal says changed, not open.
    if (wanted("3z")) {
        const ThreeStick s = threeStick(pdbFixtures, olFixture, "held_saves_changed_at_the_landing");
        foldOneLibrary(s);
        levelImportRecord(s);
        const Catalogs before = catalogsOf(s);
        const QString p = s.pioneerQ();
        const QString e = s.libraryQ();
        const fs::path pdb = s.pioneer / "rekordbox" / "export.pdb";
        std::string theirs = before.pdb;
        theirs[theirs.size() / 2] = static_cast<char>(theirs[theirs.size() / 2] ^ 0x5a);
        const auto savesThread = std::this_thread::get_id();
        bool landing = false;
        bool gone = false;
        std::uint64_t waitsBefore = 0;
        const auto isHeld = [&](const std::string &path) {
            if (!isFile(path, pdb) || std::this_thread::get_id() != savesThread
                || !landing || gone) {
                return false;
            }
            if (infrastructure::openFileWaits() - waitsBefore < 3) {
                return true;
            }
            gone = true;
            const auto time = fs::last_write_time(pdb);
            std::ofstream(pdb, std::ios::binary | std::ios::trunc) << theirs;
            fs::last_write_time(pdb, time + std::chrono::seconds(10));
            return false;
        };
        infrastructure::fileIsUnreadableForTesting() = isHeld;
        infrastructure::fileIsOpenForTesting() = isHeld;
        const SaveLoopResult saved = save({std::make_shared<ThenAtItsEnd>(p, e, s.file(A10), [&] {
                                              landing = true;
                                              waitsBefore = infrastructure::openFileWaits();
                                          })},
                                          p, e);
        infrastructure::fileIsUnreadableForTesting() = nullptr;
        infrastructure::fileIsOpenForTesting() = nullptr;
        std::cerr << "3z error: " << saved.error.toStdString() << "\n";
        assert(gone && "precondition: the landing met the held file");
        assert(saved.error.contains(QStringLiteral("export.pdb changed on the stick after Seabass read it"))
               && saved.error.contains(QStringLiteral("open the stick again to see what is on it now")));
        const Catalogs after = catalogsOf(s);
        assert(after.pdb == theirs && after.oneLibrary == before.oneLibrary && after.engine == before.engine);
        std::cout << "case 3z (export.pdb changed while its landing waited is named as changed) OK\n";
    }

    // 3aa. Cancelled as the save begins: the files are hashed before the
    //      undo copy one by one, and no further one after the Cancel.
    for (const bool midway : {false, true}) {
        if (!wanted("3aa")) {
            continue;
        }
        const ThreeStick s = threeStick(pdbFixtures, olFixture,
                                        midway ? "held_saves_cancel_midway_hashing" : "held_saves_cancel_before_hashing");
        foldOneLibrary(s);
        levelImportRecord(s);
        const Catalogs before = catalogsOf(s);
        const QString p = s.pioneerQ();
        const QString e = s.libraryQ();
        application::CancellationToken token;
        if (!midway) {
            token.cancel();
        }
        // Each file is stamped once before the first is hashed: a file
        // looked at again is the first one hashed.
        const auto savesThread = std::this_thread::get_id();
        std::set<std::string> seen;
        infrastructure::fileIsUnreadableForTesting() = [&](const std::string &path) {
            if (std::this_thread::get_id() == savesThread && !seen.insert(path).second) {
                token.cancel();
            }
            return false;
        };
        SaveContext ctx(token, application::NullProgressReporter::instance(), nullptr, p, e);
        const SaveLoopResult saved = runSaveLoop(
            {std::make_shared<AddToPlaylistChange>(p, e, "Q1", s.file(A10), QStringLiteral("a10"), All)}, ctx);
        infrastructure::fileIsUnreadableForTesting() = nullptr;
        assert(saved.cancelled && saved.error.isEmpty() && saved.appliedIds.isEmpty());
        const std::string log = logOf(s.root);
        assert(contains(log, "save: hashed 1 of 3 file(s)") == midway && "no file is hashed after the Cancel");
        assert((midway || !contains(log, "save: hashed ")) && "and none when it came first");
        const Catalogs after = catalogsOf(s);
        assert(after.pdb == before.pdb && after.oneLibrary == before.oneLibrary && after.engine == before.engine);
        std::cout << "case 3aa (a Cancel as the save begins ends the hashing, " << (midway ? "midway" : "before it")
                  << ") OK\n";
    }

    // 3s. The mirror of 3r: slow to edit Engine, so OneLibrary is written
    //     straight on the stick while Engine goes through its copy, and
    //     OneLibrary's own write must wait for the undo copy. Undo Last
    //     Save restores exportLibrary.db as it was. That wait is no part
    //     of the edit the save measures: the copy waits 1.5 s, far longer
    //     than an edit of the fixture takes.
    if (wanted("3s")) {
        const ThreeStick s = threeStick(pdbFixtures, olFixture, "held_saves_undo_alongside_onelibrary_direct");
        foldOneLibrary(s);
        levelImportRecord(s);
        const Catalogs before = catalogsOf(s);
        const QString p = s.pioneerQ();
        const QString e = s.libraryQ();
        SaveContext::StickWriteCosts costs;
        costs.measured.writeBytesPerSec = 0.5 * 1024 * 1024;
        costs.measured.engineEditSeconds = 10.0;
        costs.measured.oneLibraryEditSeconds = 0.01;
        costs.measured.foldSeconds = 0.01;
        SaveContext::setDefaultStickWriteCostsForTesting(costs);
        SaveContext::setUndoCopyDelayForTesting(std::chrono::milliseconds(1500));
        SaveContext::WriteMeasurements m;
        const SaveLoopResult saved = save(
            {std::make_shared<AddToPlaylistChange>(p, e, "Q1", s.file(A10), QStringLiteral("a10"), All),
             std::make_shared<RemoveFromPlaylistChange>(p, e, "Q1", s.file(A03), QStringLiteral("a03"), All)},
            p, e, &m);
        SaveContext::setUndoCopyDelayForTesting(std::chrono::milliseconds(0));
        SaveContext::setDefaultStickWriteCostsForTesting(std::nullopt);
        requireSaved(saved);
        const std::string log = logOf(s.root);
        assert(contains(log, engineCopy) && "precondition: Engine through its copy");
        assert(!contains(log, oneLibraryCopy) && "precondition: OneLibrary written directly");
        assert(contains(log, undoAlongside) && "precondition: the copy ran alongside");
        std::cerr << "3s: " << m.oneLibraryEdits << " OneLibrary edit(s) in " << m.oneLibraryEditSeconds << " s\n";
        assert(m.oneLibraryEdits == 2 && "both direct OneLibrary edits were timed");
        assert(m.oneLibraryEditSeconds / m.oneLibraryEdits < 0.5
               && "the wait for the undo copy is not counted as OneLibrary's edit time");
        const std::vector<std::string> q1{"a01.mp3", "a02.mp3", "a04.mp3", "a05.mp3", "a10.mp3"};
        assert(playlistInThree(s, "Q1") == (InThree{q1, q1, q1}));

        requireSaved(testing::undoSave(saved, p, e));
        const Catalogs after = catalogsOf(s);
        assert(after.oneLibrary == before.oneLibrary
               && "exportLibrary.db as it was: the copy was taken before its direct write");
        assert(after.engine == before.engine && after.pdb == before.pdb);
        std::cout << "case 3s (OneLibrary straight on the stick, Engine through its copy: OneLibrary's write "
                     "waits for the undo copy, Undo restores exportLibrary.db as it was) OK\n";
    }

    std::cout << "held_playlist_saves_test: all cases passed\n";
    return 0;
}
