// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// #564: several tracks added to a playlist, taken out of one or moved to
// another at once, on a stick with the same playlists in all three
// libraries (as playlist_edit_changes_test makes it: Q1 with a01..a05, the
// folder F1 with F1A holding b01 and c01). One look at the stick for all of
// them, all staged or none, saved as the same edits one by one are.

#include <QElapsedTimer>
#include <QFile>
#include <QGuiApplication>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMetaObject>
#include <QSignalSpy>
#include <QTest>

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <random>
#include <set>
#include <string>
#include <vector>

#include <djinterop/djinterop.hpp>

#include "application/ports/cancellation_token.hpp"
#include "application/ports/progress_reporter.hpp"
#include "domain/playlist_sync.hpp"
#include "gui/edit/changes/delete_tracks_change.hpp"
#include "gui/edit/changes/playlist_edit_changes.hpp"
#include "gui/edit/edit_session_registry.hpp"
#include "gui/edit/library_edit_session.hpp"
#include "gui/edit/save_context.hpp"
#include "gui/edit/save_loop.hpp"
#include "gui/edit/track_delete_plan.hpp"
#include "gui/library_catalog_cache.hpp"
#include "gui/playlist_edit_controller.hpp"
#include "gui/qt_path.hpp"
#include "gui/track_edit_controller.hpp"
#include "infrastructure/engine/engine_track_rows.hpp"
#include "infrastructure/fs_remove.hpp"
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "infrastructure/onelibrary/onelibrary_key.hpp"
#include "infrastructure/onelibrary/sqlcipher_dyn.hpp"
#include "infrastructure/paths/twin_names.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/pdb_row_writer.hpp"
#include "nothing_else_running.hpp"
#include "scratch_path.hpp"
#include "unread_engine_playlists_fixture.hpp"

// After the project's headers: sqlcipher_dyn.hpp declares names sqlite3.h
// defines as macros.
#include <sqlite3.h>

using namespace seabass;
using namespace seabass::gui;
namespace fs = std::filesystem;

namespace
{

void check(bool ok, const std::string &what)
{
    if (!ok) {
        std::cerr << "FAILED: " << what << std::endl;
        std::exit(1);
    }
}

const std::map<std::string, std::string> Files{
    {"a01", "Tone Artist 01/Tone Album 01/a01.mp3"}, {"a02", "Tone Artist 02/Tone Album 02/a02.mp3"},
    {"a03", "Tone Artist 03/Tone Album 03/a03.mp3"}, {"a04", "Tone Artist 04/Tone Album 04/a04.mp3"},
    {"a05", "Tone Artist 05/Tone Album 01/a05.mp3"}, {"b01", "Nouvel Artiste/Nouvel Album/b01.mp3"},
    {"c01", "Tone Artist 01/Tone Album 01/c01.mp3"}, {"gone", "Nobody/Nothing/gone.mp3"}};

using Names = std::vector<std::string>;

struct Stick
{
    fs::path root;
    QString pioneer;
    QString engine;
    std::map<std::string, std::int64_t> engineId;

    std::string file(const std::string &name) const { return pathToUtf8(root / "Contents" / Files.at(name)); }
    QVariantList tracks(const Names &names) const
    {
        QVariantList list;
        for (const std::string &name : names) {
            list << QVariantMap{{QStringLiteral("filePath"), QString::fromStdString(file(name))},
                                {QStringLiteral("title"), QString::fromStdString("Tone " + name)}};
        }
        return list;
    }
};

Stick makeStick(const fs::path &pdbFixtures, const fs::path &olFixture)
{
    // Each its own folder, so that nothing kept of one is taken for another's.
    static int made = 0;
    Stick stick;
    stick.root = testing::scratchRoot() / ("seabass_playlist_edit_batch_test_" + std::to_string(++made));
    fs::remove_all(stick.root);
    const fs::path pioneer = stick.root / "PIONEER";
    const fs::path library = stick.root / "Engine Library";
    fs::create_directories(pioneer / "rekordbox");
    fs::copy_file(pdbFixtures / "3-folder.pdb", pioneer / "rekordbox" / "export.pdb");
    for (const char *name : {"exportLibrary.db", "exportLibrary.db-wal"}) {
        fs::copy_file(olFixture / "0-base" / "PIONEER" / "rekordbox" / name, pioneer / "rekordbox" / name);
    }
    stick.pioneer = pathToQString(pioneer);
    stick.engine = pathToQString(library);
    {
        infrastructure::onelibrary::OneLibraryCueWriter w(pathToUtf8(pioneer));
        w.createPlaylist("", "Q1", false);
        for (const char *name : {"a01", "a02", "a03", "a04", "a05"}) {
            w.addToPlaylist("Q1", stick.file(name));
        }
        w.createPlaylist("", "F1", true);
        w.createPlaylist("F1", "F1A", false);
        w.addToPlaylist("F1/F1A", stick.file("b01"));
        w.addToPlaylist("F1/F1A", stick.file("c01"));
    }
    auto db = djinterop::engine::create_database(pathToUtf8(library));
    auto q1 = db.create_root_playlist("Q1");
    auto f1 = db.create_root_playlist("F1");
    auto f1a = f1.create_sub_playlist("F1A");
    for (const char *name : {"a01", "a02", "a03", "a04", "a05", "b01", "c01"}) {
        djinterop::track_snapshot s;
        s.relative_path = "../Contents/" + Files.at(name);
        auto t = db.create_track(s);
        stick.engineId[name] = t.id();
        (name[0] == 'a' ? q1 : f1a).add_track_back(t);
    }
    return stick;
}

std::string joined(const Names &names)
{
    std::string all;
    for (const std::string &name : names) {
        all += (all.empty() ? "" : " ") + name;
    }
    return all;
}

// The playlist's tracks in order, as each library has them. `leaf` is the
// one of that name in the fixture's export.pdb.
void checkHolds(const Stick &stick, const std::string &path, const std::string &leaf, const Names &rekordbox,
                const Names &engine, const std::string &what)
{
    {
        const infrastructure::rekordbox::PdbRowWriter rows(
            pathToUtf8(pathFromQString(stick.pioneer) / "rekordbox" / "export.pdb"));
        Names held;
        for (const auto &node : rows.playlistTree()) {
            if (node.name != leaf) {
                continue;
            }
            for (const std::uint32_t id : rows.playlistTrackIds(node.id)) {
                for (const auto &[name, relative] : Files) {
                    const auto ids = rows.trackIdsWithFilePath("/Contents/" + relative);
                    if (!ids.empty() && ids.front() == id) {
                        held.push_back(name);
                    }
                }
            }
        }
        check(held == rekordbox, what + ": rekordbox's " + path + " holds " + joined(held));
    }
    {
        infrastructure::onelibrary::OneLibraryCueWriter w(stick.pioneer.toStdString());
        std::map<std::int64_t, std::string> nameOf;  // of those it still lists
        for (const auto &[name, relative] : Files) {
            try {
                nameOf[w.contentIdsForFile(stick.file(name)).front()] = name;
            } catch (const infrastructure::onelibrary::OneLibraryRowMissing &) {
            }
        }
        Names held;
        for (const auto &[content, sequence] : w.playlistContent(path)) {
            held.push_back(nameOf.count(content) > 0 ? nameOf.at(content) : "a row that is gone");
        }
        check(held == rekordbox, what + ": OneLibrary's " + path + " holds " + joined(held));
    }
    {
        auto db = djinterop::engine::load_database(stick.engine.toStdString());
        std::optional<djinterop::playlist> list;
        if (path == "Q1") {
            list = db.root_playlist_by_name("Q1");
        } else {
            list = db.root_playlist_by_name("F1")->sub_playlist_by_name("F1A");
        }
        Names held;
        for (const auto &track : list ? list->tracks() : std::vector<djinterop::track>{}) {
            for (const auto &[name, id] : stick.engineId) {
                if (id == track.id()) {
                    held.push_back(name);
                }
            }
        }
        check(held == engine, what + ": Engine's " + path + " holds " + joined(held));
    }
}

// As a track that rekordbox exported and Engine has not been synced to.
void takeOutOfEngine(const Stick &stick, const std::string &name)
{
    std::string error;
    const int rows = infrastructure::engine::removeEngineTrackRows(
        pathToUtf8(pathFromQString(stick.engine) / "Database2" / "m.db"), {stick.engineId.at(name)}, &error);
    check(rows == 1, name + " out of Engine: " + error);
}

LibraryEditSession *sessionOf(const Stick &stick)
{
    auto *registry = EditSessionRegistry::instance();
    return registry->sessionFor(registry->libraryIdForPath(stick.pioneer));
}

// The libraries each staged change writes, in the order staged.
std::string librariesStaged(const Stick &stick)
{
    QStringList all;
    for (const auto &change : sessionOf(stick)->pendingChanges()) {
        all << change->formatsTouched().join(QLatin1Char('+'));
    }
    return all.join(QLatin1Char(' ')).toStdString();
}

void wait(PlaylistEditController &controller, const std::string &what)
{
    check(QTest::qWaitFor([&]() { return !controller.busy(); }, 120000), what + ": the lookup ends");
}

void waitStaged(PlaylistEditController &controller, bool accepted, const std::string &what)
{
    check(accepted, what + ": " + controller.errorMessage().toStdString());
    wait(controller, what);
    check(controller.errorMessage().isEmpty(), what + ": " + controller.errorMessage().toStdString());
}

QStringList added(const Stick &stick, const std::string &playlist, const Names &names)
{
    QStringList ids;
    for (const std::string &name : names) {
        ids << AddToPlaylistChange::idFor(playlist, stick.file(name));
    }
    return ids;
}

QStringList removed(const Stick &stick, const std::string &playlist, const Names &names)
{
    QStringList ids;
    for (const std::string &name : names) {
        ids << RemoveFromPlaylistChange::idFor(playlist, stick.file(name));
    }
    return ids;
}

void checkPending(const Stick &stick, const QStringList &ids, const std::string &what)
{
    check(sessionOf(stick)->pendingIds() == ids,
          what + ": staged is " + sessionOf(stick)->pendingIds().join(QStringLiteral(", ")).toStdString());
}

// What is staged, through the real save loop.
void save(const Stick &stick, const std::string &what)
{
    {
        const application::CancellationToken token;
        SaveContext ctx(token, application::NullProgressReporter::instance(), nullptr, {}, stick.engine);
        const SaveLoopResult result = runSaveLoop(sessionOf(stick)->pendingChanges(), ctx);
        check(result.error.isEmpty(), what + ": the save: " + result.error.toStdString());
    }
    sessionOf(stick)->discard();
}

// The rows a query gives, a line each, the columns between "|".
std::string rowsInEngine(const Stick &stick, const std::string &sql)
{
    const std::string file = pathToUtf8(pathFromQString(stick.engine) / "Database2" / "m.db");
    sqlite3 *db = nullptr;
    check(sqlite3_open_v2(file.c_str(), &db, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK, "open Engine's m.db");
    sqlite3_stmt *statement = nullptr;
    check(sqlite3_prepare_v2(db, sql.c_str(), -1, &statement, nullptr) == SQLITE_OK, sql + ": " + sqlite3_errmsg(db));
    std::string all;
    int stepped = SQLITE_ROW;
    while ((stepped = sqlite3_step(statement)) == SQLITE_ROW) {
        for (int c = 0; c < sqlite3_column_count(statement); ++c) {
            const auto *value = reinterpret_cast<const char *>(sqlite3_column_text(statement, c));
            all += std::string(c == 0 ? "" : "|") + (value ? value : "NULL");
        }
        all += "\n";
    }
    check(stepped == SQLITE_DONE, sql + ": read to the end");
    sqlite3_finalize(statement);
    sqlite3_close(db);
    return all;
}

std::string rowsInOneLibrary(const Stick &stick, const std::string &sql, int columns)
{
    namespace ol = infrastructure::onelibrary;
    const std::string file = ol::OneLibraryCueWriter::dbPathFor(stick.pioneer.toStdString());
    ol::SqlCipherLibrary lib;
    ol::SqlCipherDb db(lib, file, /*readOnly=*/true);
    db.exec(ol::oneLibraryKeyPragma(file));
    ol::SqlCipherStatement read(db, sql);
    std::string all;
    while (read.step()) {
        for (int c = 0; c < columns; ++c) {
            all += std::string(c == 0 ? "" : "|") + (read.columnIsNull(c) ? "NULL" : read.columnText(c));
        }
        all += "\n";
    }
    return all;
}

// Every playlist row and entry of both, without the times. The library's
// uuid is another one on each stick, so it is asked whether it is that.
std::string playlistTables(const Stick &stick)
{
    const std::string own = " = (SELECT uuid FROM Information LIMIT 1)";
    const std::string engine =
        rowsInEngine(stick, "SELECT id, title, parentListId, isPersisted, nextListId, isExplicitlyExported FROM Playlist "
                            "ORDER BY id")
        + rowsInEngine(stick, "SELECT id, listId, trackId, databaseUuid" + own
                                  + ", nextEntityId, membershipReference FROM PlaylistEntity ORDER BY id");
    const std::string oneLibrary =
        rowsInOneLibrary(stick, "SELECT playlist_id, sequenceNo, name, image_id, attribute, playlist_id_parent FROM playlist "
                                "ORDER BY playlist_id", 6)
        + rowsInOneLibrary(stick, "SELECT rowid, playlist_id, content_id, sequenceNo FROM playlist_content ORDER BY rowid", 4);
    check(!engine.empty() && !oneLibrary.empty(), "both have playlists");
    return "Engine\n" + engine + "OneLibrary\n" + oneLibrary;
}

// What is staged and what is kept of it, in full: the words, the
// libraries, the place, and the call each edit is kept as.
std::string stagedInFull(const Stick &stick, PlaylistEditController &edits)
{
    std::string all;
    for (const auto &change : sessionOf(stick)->pendingChanges()) {
        const auto *add = dynamic_cast<const AddToPlaylistChange *>(change.get());
        all += change->description().toStdString() + "|" + change->formatsTouched().join(QLatin1Char('+')).toStdString()
               + "|" + std::to_string(add ? add->toIndex().value_or(-1) : -2) + "|"
               + (change->ordersPlaylist() ? "orders" : "") + "\n";
    }
    QFile file(edits.leftOverEditsFile(stick.pioneer, stick.engine));
    check(file.open(QIODevice::ReadOnly), "the edits are kept");
    for (const QJsonValue &value : QJsonDocument::fromJson(file.readAll()).object().value(QStringLiteral("edits")).toArray()) {
        QJsonObject edit = value.toObject();
        const QString track = edit.value(QStringLiteral("file")).toString();
        edit.insert(QStringLiteral("file"), track.mid(track.indexOf(QStringLiteral("Contents/"))));
        all += QJsonDocument(edit).toJson(QJsonDocument::Compact).toStdString() + "\n";
    }
    return all;
}

// As another program would: the playlist gone from these libraries.
void deletePlaylist(const Stick &stick, const std::vector<std::string> &titles, const QStringList &libraries)
{
    const auto path = domain::PlaylistPath::of(titles);
    auto change = std::make_shared<DeletePlaylistChange>(stick.pioneer, stick.engine, path->shown(), libraries);
    change->onlyOf(path);
    const application::CancellationToken token;
    SaveContext ctx(token, application::NullProgressReporter::instance(), nullptr, {}, stick.engine);
    const SaveLoopResult result = runSaveLoop({change}, ctx);
    check(result.error.isEmpty() && result.skippedIds.isEmpty(),
          "the delete of " + path->shown() + ": " + result.error.toStdString());
}

// What is staged, through the real save loop, with Cancel pressed once
// `cancelAfter` changes have had their turn (0: never). Stays staged.
SaveLoopResult saveLoop(const Stick &stick, int cancelAfter = 0)
{
    int done = 0;
    setChangeAppliedHookForTesting([&](const QString &, SaveContext &ctx) {
        if (++done == cancelAfter) {
            application::CancellationToken press = ctx.cancel();
            press.cancel();
        }
    });
    const application::CancellationToken token;
    SaveContext ctx(token, application::NullProgressReporter::instance(), nullptr, {}, stick.engine);
    const SaveLoopResult result = runSaveLoop(sessionOf(stick)->pendingChanges(), ctx);
    setChangeAppliedHookForTesting({});
    check(result.error.isEmpty(), "the save: " + result.error.toStdString());
    check(result.cancelled == (cancelAfter > 0), "the save is cancelled when it was asked to be");
    return result;
}

// The staged removals that are half of a move, each behind its add and one
// unit with it (PendingChange::unitKeys()).
int movesStaged(const Stick &stick, const std::string &what)
{
    int moves = 0;
    const QStringList ids = sessionOf(stick)->pendingIds();
    for (const auto &change : sessionOf(stick)->pendingChanges()) {
        if (!dynamic_cast<const RemoveFromPlaylistChange *>(change.get())) {
            continue;
        }
        for (const QString &key : change->unitKeys()) {
            if (key == change->id()) {
                continue;
            }
            check(ids.contains(key) && ids.indexOf(key) < ids.indexOf(change->id()),
                  what + ": a removal without its add before it: " + change->id().toStdString());
            ++moves;
        }
    }
    return moves;
}

// The kept edits as the build before wrote them: a removal does not say
// whether it is half of a move.
void keptByTheBuildBefore(const QString &path)
{
    QFile file(path);
    check(file.open(QIODevice::ReadOnly), "the kept edits are there");
    QJsonObject root = QJsonDocument::fromJson(file.readAll()).object();
    file.close();
    QJsonArray edits;
    for (const QJsonValue &value : root.value(QStringLiteral("edits")).toArray()) {
        QJsonObject edit = value.toObject();
        edit.remove(QStringLiteral("moveTo"));
        edits.append(edit);
    }
    root.insert(QStringLiteral("edits"), edits);
    check(file.open(QIODevice::WriteOnly | QIODevice::Truncate), "the kept edits are written again");
    file.write(QJsonDocument(root).toJson());
}

// An add the save cannot make, whatever is on the stick.
class AddLeftAlone : public AddToPlaylistChange
{
public:
    using AddToPlaylistChange::AddToPlaylistChange;
    bool restagedGoesLast() const override { return false; }
    ChangeOutcome apply(SaveContext &) override { return ChangeOutcome::leaveAlone(); }
};

// Which tracks (a01 to a05) each playlist holds.
using Held = std::map<QString, std::set<std::string>>;

// The name Q1 has once the staged changes are made, "" when it is deleted.
QString nameOfQ1(const Stick &stick)
{
    QString name = QStringLiteral("Q1");
    for (const auto &change : sessionOf(stick)->pendingChanges()) {
        if (!name.isEmpty() && change->playlistNamesRemoved().contains(name)) {
            name = change->playlistNamesMade().value(0);
        }
    }
    return name;
}

// What Save would leave, by the staged changes alone, in their order; of
// `landed` only, once a save was cancelled. `why` names the first that
// finds no playlist, or a removal of a move that stands without its add
// before it.
Held afterSave(const Stick &stick, std::string &why, const QStringList *landed = nullptr)
{
    Held held{{QStringLiteral("Q1"), {"a01", "a02", "a03", "a04", "a05"}}, {QStringLiteral("F1/F1A"), {}}};
    const QStringList ids = landed ? *landed : sessionOf(stick)->pendingIds();
    const auto refuse = [&why](const QString &what) {
        if (why.empty()) {
            why = what.toStdString();
        }
    };
    for (const auto &change : sessionOf(stick)->pendingChanges()) {
        const QString id = change->id();
        if (landed && !landed->contains(id)) {
            continue;
        }
        const QString playlist = change->playlistEdited();
        const QStringList made = change->playlistNamesMade();
        const QStringList gone = change->playlistNamesRemoved();
        if (gone.isEmpty() && !made.isEmpty()) {
            held[made.first()];
            continue;
        }
        const auto at = held.find(playlist);
        if (at == held.end()) {
            refuse(id + QStringLiteral(" finds no playlist"));
            continue;
        }
        if (!gone.isEmpty()) {
            const std::set<std::string> tracks = at->second;
            held.erase(at);
            if (!made.isEmpty()) {
                held[made.first()] = tracks;
            }
            continue;
        }
        const std::string name = id.right(7).left(3).toStdString();
        if (dynamic_cast<const AddToPlaylistChange *>(change.get())) {
            at->second.insert(name);
        } else if (dynamic_cast<const RemoveFromPlaylistChange *>(change.get())) {
            at->second.erase(name);
            for (const QString &key : change->unitKeys()) {
                if (key != id && (!ids.contains(key) || ids.indexOf(key) > ids.indexOf(id))) {
                    refuse(id + QStringLiteral(" stands without its add before it"));
                }
            }
        }
    }
    return held;
}

// The same on the stick, where all three libraries must agree.
Held onStick(const Stick &stick, std::string &why)
{
    Held held;
    auto db = djinterop::engine::load_database(stick.engine.toStdString());
    const std::function<void(const std::vector<djinterop::playlist> &, const QString &)> read =
        [&](const std::vector<djinterop::playlist> &lists, const QString &under) {
            for (const djinterop::playlist &list : lists) {
                const QString path = under + QString::fromStdString(list.name());
                std::set<std::string> &in = held[path];
                for (const auto &track : list.tracks()) {
                    for (const auto &[name, id] : stick.engineId) {
                        if (id == track.id() && name[0] == 'a') {
                            in.insert(name);
                        }
                    }
                }
                read(list.children(), path + QLatin1Char('/'));
            }
        };
    read(db.root_playlists(), {});
    held.erase(QStringLiteral("F1"));  // the folder
    infrastructure::onelibrary::OneLibraryCueWriter w(stick.pioneer.toStdString());
    const infrastructure::rekordbox::PdbRowWriter rows(
        pathToUtf8(pathFromQString(stick.pioneer) / "rekordbox" / "export.pdb"));
    for (const auto &[playlist, tracks] : held) {
        std::set<std::string> there;
        if (w.playlistCountAtPath(playlist.toStdString()) == 1) {
            for (const auto &[content, sequence] : w.playlistContent(playlist.toStdString())) {
                for (const char *name : {"a01", "a02", "a03", "a04", "a05"}) {
                    if (w.contentIdsForFile(stick.file(name)).front() == content) {
                        there.insert(name);
                    }
                }
            }
        }
        std::set<std::string> inRekordbox;
        for (const auto &node : rows.playlistTree()) {
            // A name may hold a "/": only F1A lies in a folder.
            if (QString::fromStdString(node.name) != (playlist == QStringLiteral("F1/F1A") ? QStringLiteral("F1A") : playlist)) {
                continue;
            }
            for (const std::uint32_t id : rows.playlistTrackIds(node.id)) {
                for (const char *name : {"a01", "a02", "a03", "a04", "a05"}) {
                    const auto ids = rows.trackIdsWithFilePath("/Contents/" + Files.at(name));
                    if (!ids.empty() && ids.front() == id) {
                        inRekordbox.insert(name);
                    }
                }
            }
        }
        if (there != tracks || inRekordbox != tracks) {
            why = "the libraries differ in " + playlist.toStdString();
        }
    }
    return held;
}

std::string spoken(const Held &held)
{
    std::string all;
    for (const auto &[playlist, tracks] : held) {
        all += (all.empty() ? "" : ", ") + playlist.toStdString() + "=" + joined(Names(tracks.begin(), tracks.end()));
    }
    return all;
}

// The first place at which a cancel would leave a change without what it
// needs, by the staged changes alone, or "".
std::string cancelUnsafe(const Stick &stick)
{
    const auto &changes = sessionOf(stick)->pendingChanges();
    QStringList landedKeys;
    for (std::size_t from = 1; from < changes.size(); ++from) {
        landedKeys += changes[from - 1]->unitKeys();
        const std::vector<bool> lands = changesACancelLetsLand(landedKeys, changes, from);
        QStringList landed;
        for (std::size_t i = 0; i < changes.size(); ++i) {
            if (i < from || lands[i]) {
                landed << changes[i]->id();
            }
        }
        std::string why;
        afterSave(stick, why, &landed);
        if (!why.empty()) {
            return "cancelled after " + std::to_string(from) + " of " + std::to_string(changes.size()) + ": " + why;
        }
    }
    return {};
}

// `count` tracks moved from Q1 into an unsaved playlist, Q1 deleted, and
// the new one renamed: the removals staged again, as that rename does it.
// The milliseconds that batch took.
double removalsStagedAgain(const Stick &stick, int count)
{
    using Batch = std::vector<std::shared_ptr<PendingChange>>;
    LibraryEditSession *session = sessionOf(stick);
    const QStringList everyLibrary{QStringLiteral("rekordbox"), QStringLiteral("onelibrary"), QStringLiteral("engine")};
    const auto file = [&](int i) {
        const std::string n = std::to_string(i);
        return pathToUtf8(stick.root / "Contents" / ("Tone Artist " + n) / "Tone Album" / ("track " + n + ".mp3"));
    };
    const auto removals = [&](const std::string &into) {
        Batch batch;
        for (int i = 0; i < count; ++i) {
            auto out = std::make_shared<RemoveFromPlaylistChange>(stick.pioneer, stick.engine, "Q1", file(i),
                                                                  QStringLiteral("Tone"), everyLibrary);
            out->moveWith(AddToPlaylistChange::idFor(into, file(i)), QString::fromStdString(into));
            batch.push_back(std::move(out));
        }
        return batch;
    };
    Batch staged = removals("Fresh");
    staged.push_back(std::make_shared<DeletePlaylistChange>(stick.pioneer, stick.engine, "Q1", everyLibrary));
    staged.push_back(std::make_shared<CreatePlaylistChange>(stick.pioneer, stick.engine, "Fresher", everyLibrary));
    QStringList order{CreatePlaylistChange::idFor("Fresher")};
    for (int i = 0; i < count; ++i) {
        staged.push_back(std::make_shared<AddToPlaylistChange>(stick.pioneer, stick.engine, "Fresher", file(i),
                                                               QStringLiteral("Tone"), everyLibrary));
        order << staged.back()->id();
    }
    check(session->stageAll(std::move(staged)), "13: staged");
    Batch again = removals("Fresher");
    for (const auto &change : again) {
        order << change->id();
    }
    order << DeletePlaylistChange::idFor("Q1");
    QElapsedTimer clock;
    clock.start();
    const bool accepted = session->stageAll(std::move(again));
    const double took = static_cast<double>(clock.nsecsElapsed()) / 1e6;
    check(accepted, "13: staged again");
    check(session->pendingIds() == order, "13: the moves whole, and the delete behind them");
    session->discard();
    return took;
}

// An Engine library of `count` tracks, all of them in Q1.
Stick makeLargeStick(int count)
{
    Stick stick;
    stick.root = testing::scratchRoot() / ("seabass_playlist_edit_batch_test_large_" + std::to_string(count));
    fs::remove_all(stick.root);
    const fs::path library = stick.root / "Engine Library";
    fs::create_directories(library);
    stick.engine = pathToQString(library);
    auto db = djinterop::engine::create_database(pathToUtf8(library));
    auto q1 = db.create_root_playlist("Q1");
    for (int i = 0; i < count; ++i) {
        djinterop::track_snapshot s;
        s.relative_path = "../Contents/Tone Artist/Tone Album/track " + std::to_string(i) + ".mp3";
        q1.add_track_back(db.create_track(s));
    }
    return stick;
}

// All of Q1 moved into an unsaved playlist, Q1 deleted, and the new one
// renamed. The milliseconds from asking for that rename until it is staged.
double newPlaylistRenamed(const Stick &stick, int count)
{
    const QString fresh = QStringLiteral("Fresh");
    const QString fresher = QStringLiteral("Fresher");
    const QString q1 = QStringLiteral("Q1");
    const std::string what = "13: the rename with " + std::to_string(count);
    QVariantList tracks;
    std::vector<std::string> files;
    for (int i = 0; i < count; ++i) {
        files.push_back(pathToUtf8(stick.root / "Contents" / "Tone Artist" / "Tone Album"
                                   / ("track " + std::to_string(i) + ".mp3")));
        tracks << QVariantMap{{QStringLiteral("filePath"), QString::fromStdString(files.back())},
                              {QStringLiteral("title"), QStringLiteral("Tone")}};
    }
    PlaylistEditController edits;
    waitStaged(edits, edits.createPlaylist({}, stick.engine, fresh), what + ": create");
    waitStaged(edits, edits.addTracksToPlaylist({}, stick.engine, fresh, tracks, q1, {fresh}, {q1}), what + ": move");
    waitStaged(edits, edits.deletePlaylist({}, stick.engine, q1, {q1}), what + ": delete");
    QSignalSpy changed(&edits, &PlaylistEditController::pendingChanged);
    QElapsedTimer clock;
    clock.start();
    waitStaged(edits, edits.renamePlaylist({}, stick.engine, fresh, fresher), what + ": rename");
    const double took = static_cast<double>(clock.nsecsElapsed()) / 1e6;
    check(changed.count() == 1, what + ": the page is told once");

    auto *registry = EditSessionRegistry::instance();
    LibraryEditSession *session = registry->sessionFor(registry->libraryIdForPath(stick.engine));
    QStringList order{CreatePlaylistChange::idFor("Fresher")};
    for (const std::string &file : files) {
        order << AddToPlaylistChange::idFor("Fresher", file);
    }
    for (const std::string &file : files) {
        order << RemoveFromPlaylistChange::idFor("Q1", file);
    }
    order << DeletePlaylistChange::idFor("Q1");
    check(session->pendingIds() == order, what + ": the moves whole, and the delete behind them");
    session->discard();
    return took;
}

// Every track of makeLargeStick(), as the page hands them over.
QVariantList largeTracks(const Stick &stick, int count)
{
    QVariantList tracks;
    for (int i = 0; i < count; ++i) {
        const std::string file = pathToUtf8(stick.root / "Contents" / "Tone Artist" / "Tone Album"
                                            / ("track " + std::to_string(i) + ".mp3"));
        tracks << QVariantMap{{QStringLiteral("filePath"), QString::fromStdString(file)},
                              {QStringLiteral("title"), QStringLiteral("Tone")}};
    }
    return tracks;
}

// The staged removals of these tracks from `playlist` taken back.
bool putBack(PlaylistEditController &edits, const QString &playlist, const QVariantList &tracks)
{
    return QMetaObject::invokeMethod(&edits, "keepTracksInPlaylist", Q_ARG(QString, playlist),
                                     Q_ARG(QVariantList, tracks));
}

// Moves of tracks within `playlist` taken back.
bool keepPlaces(PlaylistEditController &edits, const QString &playlist, const QVariantList &tracks)
{
    return QMetaObject::invokeMethod(&edits, "keepPositionsInPlaylist", Q_ARG(QString, playlist),
                                     Q_ARG(QVariantList, tracks));
}

LibraryEditSession *largeSessionOf(const Stick &stick)
{
    auto *registry = EditSessionRegistry::instance();
    return registry->sessionFor(registry->libraryIdForPath(stick.engine));
}

// All of Q1 moved into an unsaved playlist, and then put back into Q1, or
// kept out of the new one. The milliseconds the second step took, and the
// page reading what is staged after it.
double movesPutBack(const Stick &stick, int count, bool inSource)
{
    const QString fresh = QStringLiteral("Fresh");
    const QString q1 = QStringLiteral("Q1");
    const std::string what = std::string("13: ") + (inSource ? "put back " : "kept out ") + std::to_string(count);
    const QVariantList tracks = largeTracks(stick, count);
    PlaylistEditController edits;
    waitStaged(edits, edits.createPlaylist({}, stick.engine, fresh), what + ": create");
    waitStaged(edits, edits.addTracksToPlaylist({}, stick.engine, fresh, tracks, q1, {fresh}, {q1}), what + ": move");
    QSignalSpy changed(&edits, &PlaylistEditController::pendingChanged);
    QElapsedTimer clock;
    clock.start();
    check(edits.pendingRemovals().value(q1).toStringList().size() == count, what + ": all leave");
    if (inSource) {
        check(putBack(edits, q1, tracks), what + ": in one call");
    } else {
        edits.keepTracksOutOfPlaylist(fresh, tracks);
    }
    check(edits.pendingRemovals().isEmpty(), what + ": none leaves");
    check(edits.pendingAdditions().value(fresh).toStringList().size() == (inSource ? count : 0), what + ": added");
    const double took = static_cast<double>(clock.nsecsElapsed()) / 1e6;
    check(changed.count() == 1, what + ": the page is told once");
    check(largeSessionOf(stick)->pendingCount() == 1 + (inSource ? count : 0), what + ": what is left");
    largeSessionOf(stick)->discard();
    return took;
}
double putBackInSource(const Stick &stick, int count) { return movesPutBack(stick, count, true); }
double keptOutOfTarget(const Stick &stick, int count) { return movesPutBack(stick, count, false); }

// Every track of Q1 moved within it, one by one as the page does it, and
// all of them kept at their places. The milliseconds that took.
double placesKept(const Stick &stick, int count)
{
    const QString q1 = QStringLiteral("Q1");
    const std::string what = "13: places kept of " + std::to_string(count);
    const QVariantList tracks = largeTracks(stick, count);
    PlaylistEditController edits;
    for (const QVariant &track : tracks) {
        check(edits.moveInPlaylist({}, stick.engine, q1, track.toMap().value(QStringLiteral("filePath")).toString(),
                                   QStringLiteral("Tone"), 0, {q1}),
              what + ": move");
    }
    check(QTest::qWaitFor([&]() { return !edits.busy(); }, 600000), what + ": the lookups end");
    check(largeSessionOf(stick)->pendingCount() == count, what + ": all moved: " + edits.errorMessage().toStdString());
    QSignalSpy changed(&edits, &PlaylistEditController::pendingChanged);
    QElapsedTimer clock;
    clock.start();
    check(keepPlaces(edits, q1, tracks), what + ": in one call");
    const double took = static_cast<double>(clock.nsecsElapsed()) / 1e6;
    check(changed.count() == 1, what + ": the page is told once");
    check(largeSessionOf(stick)->pendingCount() == 0 && edits.pendingMoves().isEmpty(), what + ": none is left");
    largeSessionOf(stick)->discard();
    return took;
}

// `steps` steps drawn by `seed`, asked for as the page would; one the
// controller refuses changes nothing. What went wrong and after which
// steps, or "". Each playlist is known by the name it has when the step is
// made: Q1 may be renamed, new ones come and go. Names hold a "/" at times,
// and may read as if they were inside another. `saved`: every other save is
// cancelled after a drawn number of changes.
std::string randomSteps(const Stick &stick, unsigned seed, int steps, bool saved)
{
    std::mt19937 rng(seed);
    const auto draw = [&rng](std::size_t below) { return static_cast<std::size_t>(rng() % below); };
    const QString folder = QStringLiteral("F1/F1A");
    const Names all{"a01", "a02", "a03", "a04", "a05"};
    std::set<std::string> takenOut;  // on purpose, from any playlist
    std::string done;
    auto edits = std::make_unique<PlaylistEditController>();
    const auto wrong = [&](const std::string &what) {
        sessionOf(stick)->discard();
        return what + "\n    steps: " + done;
    };
    const auto titles = [&](const QString &playlist) {
        return playlist == folder ? QStringList{QStringLiteral("F1"), QStringLiteral("F1A")} : QStringList{playlist};
    };
    const auto ended = [&] { return QTest::qWaitFor([&]() { return !edits->busy(); }, 60000); };
    // In no playlist, though it was never taken out: only where Q1 is to be
    // deleted, and it was put nowhere else that stays.
    const auto lost = [&](const Held &held) {
        std::string names;
        for (const std::string &name : all) {
            const bool in = std::any_of(held.begin(), held.end(), [&](const auto &p) { return p.second.count(name) > 0; });
            bool stays = !nameOfQ1(stick).isEmpty();
            for (const auto &[playlist, tracks] : held) {
                stays = stays
                    || sessionOf(stick)->hasChange(AddToPlaylistChange::idFor(playlist.toStdString(), stick.file(name)));
            }
            if (!in && stays && takenOut.count(name) == 0) {
                names += " " + name;
            }
        }
        return names;
    };
    std::string why;
    Held held = afterSave(stick, why);
    for (int step = 0; step < steps; ++step) {
        std::vector<QString> lists;
        for (const auto &[playlist, tracks] : held) {
            lists.push_back(playlist);
        }
        const auto some = [&](const std::set<std::string> &of) {
            Names names;
            for (const std::string &name : of) {
                if (names.empty() || draw(2) == 0) {
                    names.push_back(name);
                }
            }
            return names;
        };
        const std::set<std::string> any(all.begin(), all.end());
        const QString from = lists.empty() ? QString() : lists[draw(lists.size())];
        const QString to = lists.empty() ? QString() : lists[draw(lists.size())];
        const auto kind = draw(24);
        // Each step's names are its own.
        const auto drawnName = [&]() {
            const QString now = nameOfQ1(stick);
            const QStringList kinds{QStringLiteral("New%1"), QStringLiteral("New%1/2"), QStringLiteral("Q1/%1"),
                                    (now.isEmpty() ? QStringLiteral("Q1") : now) + QStringLiteral("/%1")};
            return kinds.at(static_cast<qsizetype>(draw(static_cast<std::size_t>(kinds.size())))).arg(step + 10);
        };
        std::string said;
        if (kind < 7) {
            const Names names = some(held[from]);
            said = "move " + joined(names) + " " + from.toStdString() + ">" + to.toStdString();
            if (!names.empty() && from != to) {
                edits->addTracksToPlaylist(stick.pioneer, stick.engine, to, stick.tracks(names), from, titles(to),
                                           titles(from));
            }
        } else if (kind < 11) {
            const Names names = some(any);
            said = "add " + joined(names) + ">" + to.toStdString();
            edits->addTracksToPlaylist(stick.pioneer, stick.engine, to, stick.tracks(names), {}, titles(to));
        } else if (kind == 11) {
            // Those that leave it already are asked for as well: they leave
            // as they did, and count as taken out on purpose no more.
            std::set<std::string> listed = held[from];
            for (const std::string &name : all) {
                if (edits->isRemovalStaged(from, QString::fromStdString(stick.file(name)))) {
                    listed.insert(name);
                }
            }
            const Names names = some(listed);
            said = "remove " + joined(names) + " " + from.toStdString();
            for (const std::string &name : names) {
                if (held[from].count(name) > 0) {
                    takenOut.insert(name);
                }
            }
            if (!names.empty()) {
                edits->removeTracksFromPlaylist(stick.pioneer, stick.engine, from, stick.tracks(names), titles(from));
            }
        } else if (kind < 15) {
            const QString named = drawnName();
            said = "rename " + from.toStdString() + " " + named.toStdString();
            if (from != folder && !from.isEmpty()) {
                edits->renamePlaylist(stick.pioneer, stick.engine, from, named, titles(from));
            }
        } else if (kind < 17) {
            said = "delete " + from.toStdString();
            if (!from.isEmpty()) {
                edits->deletePlaylist(stick.pioneer, stick.engine, from, titles(from));
            }
        } else if (kind == 17) {
            const QString named = drawnName();
            said = "create " + named.toStdString();
            edits->createPlaylist(stick.pioneer, stick.engine, named);
        } else if (kind == 18 && draw(2) == 0) {
            const Names names = some(any);
            said = "put back " + joined(names) + " " + from.toStdString();
            if (!putBack(*edits, from, stick.tracks(names))) {
                return wrong("several cannot be put back at once");
            }
        } else if (kind == 18) {
            const std::string name = all[draw(all.size())];
            said = "put back " + name + " " + from.toStdString();
            edits->keepInPlaylist(from, QString::fromStdString(stick.file(name)));
        } else if (kind == 19) {
            const Names names = some(any);
            said = "take back " + joined(names) + " " + to.toStdString();
            edits->keepTracksOutOfPlaylist(to, stick.tracks(names));
        } else if (kind < 21) {
            const std::string name = all[draw(all.size())];
            said = "take back " + name + " " + to.toStdString();
            edits->keepOutOfPlaylist(to, QString::fromStdString(stick.file(name)));
        } else if (kind == 21) {
            said = "take back New";
            for (const QString &playlist : lists) {
                if (edits->isNewPlaylistStaged(playlist)) {
                    edits->dropNewPlaylist(playlist);
                }
            }
        } else if (kind == 22) {
            said = "keep all";
            for (const QString &playlist : {folder, QStringLiteral("Q1"), nameOfQ1(stick)}) {
                edits->keepPlaylist(playlist);
            }
        } else {
            // Closed without Save, and what was kept is staged again.
            said = "crash";
            edits.reset();
            sessionOf(stick)->discard();
            edits = std::make_unique<PlaylistEditController>();
            if (!edits->leftOverEdits(stick.pioneer, stick.engine).isEmpty()) {
                QSignalSpy kept(edits.get(), &PlaylistEditController::leftOverEditsKept);
                if (!edits->keepLeftOverEdits(stick.pioneer, stick.engine)
                    || !QTest::qWaitFor([&]() { return kept.count() > 0; }, 60000)) {
                    return wrong("the kept edits are not staged again: " + edits->errorMessage().toStdString());
                }
                // The delete came before an edit of its playlist.
                const std::string refused = kept.first().at(2).toStringList().join(QLatin1Char(' ')).toStdString();
                if (refused.find("is to be deleted when you Save") != std::string::npos) {
                    return wrong("refused after the crash: " + refused);
                }
            }
        }
        done += (done.empty() ? "" : "; ") + said;
        if (!ended()) {
            return wrong("a lookup does not end");
        }
        held = afterSave(stick, why);
        if (!why.empty()) {
            return wrong(why);
        }
        if (const std::string unsafe = cancelUnsafe(stick); !unsafe.empty()) {
            return wrong(unsafe);
        }
        if (const std::string names = lost(held); !names.empty()) {
            return wrong("in no playlist after Save:" + names + " (" + spoken(held) + ")");
        }
    }
    if (saved) {
        const application::CancellationToken token;
        SaveContext ctx(token, application::NullProgressReporter::instance(), nullptr, {}, stick.engine);
        const std::size_t changes = sessionOf(stick)->pendingChanges().size();
        const std::size_t cancelAfter = changes > 0 && draw(2) == 0 ? 1 + draw(changes) : 0;
        if (cancelAfter > 0) {
            done += "; save, cancelled after " + std::to_string(cancelAfter) + " of " + std::to_string(changes);
        }
        std::size_t turns = 0;
        setChangeAppliedHookForTesting([&](const QString &, SaveContext &saving) {
            if (++turns == cancelAfter) {
                application::CancellationToken press = saving.cancel();
                press.cancel();
            }
        });
        const SaveLoopResult result = runSaveLoop(sessionOf(stick)->pendingChanges(), ctx);
        setChangeAppliedHookForTesting({});
        if (!result.error.isEmpty()) {
            return wrong("the save: " + result.error.toStdString());
        }
        if (!result.leftAloneIds.isEmpty()) {
            return wrong("left alone: " + result.leftAloneIds.join(QStringLiteral(", ")).toStdString());
        }
        if (cancelAfter == 0 && result.appliedIds != sessionOf(stick)->pendingIds()) {
            return wrong("not all of it is saved");
        }
        if (cancelAfter > 0) {
            held = afterSave(stick, why, &result.appliedIds);
        }
        const Held there = onStick(stick, why);
        if (!why.empty()) {
            return wrong("after the save: " + why);
        }
        if (there != held) {
            return wrong("the stick holds " + spoken(there) + ", and it was to be " + spoken(held));
        }
    }
    sessionOf(stick)->discard();
    return {};
}

QStringList deleted(const Stick &stick, const Names &names)
{
    QStringList ids;
    for (const std::string &name : names) {
        ids << DeleteTracksChange::idForTrack(stick.file(name));
    }
    return ids;
}

void makeFile(const std::string &file)
{
    fs::create_directories(pathFromUtf8(file).parent_path());
    std::ofstream(pathFromUtf8(file), std::ios::binary) << "not really audio";
}

// The libraries with a row for the track.
QStringList listedIn(const Stick &stick, const std::string &name)
{
    LibraryCatalogCache::instance().invalidateEveryCatalogOn(pathToUtf8(stick.root));
    return planTrackDelete(stick.pioneer, stick.engine, QString::fromStdString(stick.file(name))).having;
}

// What planDeleteTracks() says, with nothing staged by it.
QVariantMap planOf(const Stick &stick, PlaylistEditController &edits, const QVariantList &tracks, const std::string &what)
{
    QSignalSpy planned(&edits, &PlaylistEditController::deleteTracksPlanned);
    const QStringList before = sessionOf(stick)->pendingIds();
    const int looks = edits.lookupsStarted();
    waitStaged(edits, edits.planDeleteTracks(stick.pioneer, stick.engine, tracks, {{QStringLiteral("mark"), 7}}),
               what + ": asked");
    check(edits.lookupsStarted() == looks + 1, what + ": one look at the stick");
    check(planned.count() == 1, what + ": one question");
    check(sessionOf(stick)->pendingIds() == before, what + ": nothing staged by asking");
    const QVariantMap plan = planned.first().at(0).toMap();
    check(plan.value(QStringLiteral("asked")).toMap().value(QStringLiteral("mark")).toInt() == 7, what + ": what was asked comes back");
    return plan;
}

// The titles of the plan's tracks, or its left out ones with why.
std::string titlesIn(const QVariantMap &plan, const QString &list)
{
    std::string all;
    for (const QVariant &entry : plan.value(list).toList()) {
        const QVariantMap track = entry.toMap();
        const QString why = track.value(QStringLiteral("why")).toString();
        all += (all.empty() ? "" : "; ") + track.value(QStringLiteral("title")).toString().toStdString()
               + (why.isEmpty() ? "" : ": " + why.toStdString());
    }
    return all;
}

std::string bytesOf(const fs::path &file)
{
    std::ifstream in(file, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

}  // namespace

int main(int argc, char **argv)
{
    seabass::tests::assumeNothingElseRunning();
    QGuiApplication app(argc, argv);
    if (argc < 3) {
        std::cerr << "usage: playlist_edit_batch_test <pdb_playlist_tree dir> <onelibrary_playlist_tree dir>\n";
        return 2;
    }
    const fs::path pdbFixtures = pathFromUtf8(argv[1]);
    const fs::path olFixture = pathFromUtf8(argv[2]);
    const QString inFolder = QStringLiteral("F1/F1A");
    const QStringList inFolderTitles{QStringLiteral("F1"), QStringLiteral("F1A")};
    const QString q1 = QStringLiteral("Q1");
    const QStringList q1Titles{q1};
    const QStringList everyLibrary{QStringLiteral("rekordbox"), QStringLiteral("onelibrary"), QStringLiteral("engine")};

    // 1. Added, some taken out, some added again: one look each, one change
    //    of what is staged each, and saved in the order shown.
    {
        const Stick stick = makeStick(pdbFixtures, olFixture);
        PlaylistEditController edits;
        const int before = edits.lookupsStarted();
        QSignalSpy changed(&edits, &PlaylistEditController::pendingChanged);
        waitStaged(edits,
                   edits.addTracksToPlaylist(stick.pioneer, stick.engine, inFolder,
                                             stick.tracks({"a03", "a01", "a02", "a01"}), {}, inFolderTitles),
                   "1: add");
        check(edits.lookupsStarted() == before + 1, "1: one look at the stick for all of them");
        check(changed.count() == 1, "1: one change, so one kept copy");
        checkPending(stick, added(stick, "F1/F1A", {"a03", "a01", "a02"}), "1: a file twice is added once");
        waitStaged(edits,
                   edits.removeTracksFromPlaylist(stick.pioneer, stick.engine, inFolder, stick.tracks({"b01"}),
                                                  inFolderTitles),
                   "1: remove");
        waitStaged(edits,
                   edits.addTracksToPlaylist(stick.pioneer, stick.engine, inFolder,
                                             stick.tracks({"a03", "b01", "a04"}), {}, inFolderTitles),
                   "1: add again");
        checkPending(stick,
                     added(stick, "F1/F1A", {"a01", "a02"}) + removed(stick, "F1/F1A", {"b01"})
                         + added(stick, "F1/F1A", {"a03", "b01", "a04"}),
                     "1: the one added again goes last");
        check(edits.pendingAdditions().value(inFolder).toStringList().size() == 5, "1: the page lists five");
        // Out and in again, b01 is shown at the end, not in its old place
        // (tst_CueTablePage has the list itself).
        const auto again = [&edits](const QString &playlist) {
            return edits.property("pendingAddedAgain").toMap().value(playlist).toStringList();
        };
        const auto files = [&stick](const Names &names) {
            QStringList list;
            for (const std::string &name : names) {
                list << QString::fromStdString(stick.file(name));
            }
            return list;
        };
        check(again(inFolder) == files({"b01"}), "1: the page is told which goes from its place to the end");
        save(stick, "1");
        const Names held{"c01", "a01", "a02", "a03", "b01", "a04"};
        checkHolds(stick, "F1/F1A", "F1A", held, held, "1");

        // Moved there and back before Save.
        const Stick other = makeStick(pdbFixtures, olFixture);
        PlaylistEditController moves;
        waitStaged(moves,
                   moves.addTracksToPlaylist(other.pioneer, other.engine, inFolder, other.tracks({"a01", "a02"}), q1,
                                             inFolderTitles, q1Titles),
                   "1: there");
        waitStaged(moves,
                   moves.addTracksToPlaylist(other.pioneer, other.engine, q1, other.tracks({"a01", "a02"}), inFolder,
                                             q1Titles, inFolderTitles),
                   "1: and back");
        const QVariantMap told = moves.property("pendingAddedAgain").toMap();
        check(told.size() == 1 && told.value(q1).toStringList().size() == 2, "1: both shown at the end of Q1");
        save(other, "1: there and back");
        const Names back{"a03", "a04", "a05", "a01", "a02"};
        checkHolds(other, "Q1", "Q1", back, back, "1: there and back");
        checkHolds(other, "F1/F1A", "F1A", {"b01", "c01"}, {"b01", "c01"}, "1: there and back");
    }
    std::cout << "case 1 (add, remove and add again, saved in the order shown) OK" << std::endl;

    // 2. The same edits one by one and at once write the same.
    {
        std::string bytes[2];
        std::string tables[2];
        std::string staged[2];
        for (const bool batch : {false, true}) {
            const Stick stick = makeStick(pdbFixtures, olFixture);
            PlaylistEditController edits;
            edits.setProperty("libraryShown", QStringLiteral("rekordbox"));
            const Names adds{"a05", "a02", "a04", "a01", "a03"};
            const Names outs{"a04", "a02"};
            if (batch) {
                waitStaged(edits,
                           edits.addTracksToPlaylist(stick.pioneer, stick.engine, inFolder, stick.tracks(adds), {},
                                                     inFolderTitles),
                           "2: add");
                waitStaged(edits,
                           edits.removeTracksFromPlaylist(stick.pioneer, stick.engine, q1, stick.tracks(outs), q1Titles),
                           "2: remove");
                check(edits.lookupsStarted() == 2, "2: two looks");
            } else {
                for (const std::string &name : adds) {
                    waitStaged(edits,
                               edits.addToPlaylist(stick.pioneer, stick.engine, inFolder,
                                                   QString::fromStdString(stick.file(name)),
                                                   QString::fromStdString("Tone " + name), -1, {}, inFolderTitles),
                               "2: add one");
                }
                for (const std::string &name : outs) {
                    waitStaged(edits,
                               edits.removeFromPlaylist(stick.pioneer, stick.engine, q1,
                                                        QString::fromStdString(stick.file(name)),
                                                        QString::fromStdString("Tone " + name), q1Titles),
                               "2: remove one");
                }
            }
            checkPending(stick, added(stick, "F1/F1A", adds) + removed(stick, "Q1", outs), "2: staged alike");
            staged[batch ? 1 : 0] = stagedInFull(stick, edits);
            save(stick, "2");
            const Names held{"b01", "c01", "a05", "a02", "a04", "a01", "a03"};
            checkHolds(stick, "F1/F1A", "F1A", held, held, "2");
            checkHolds(stick, "Q1", "Q1", {"a01", "a03", "a05"}, {"a01", "a03", "a05"}, "2");
            tables[batch ? 1 : 0] = playlistTables(stick);
            bytes[batch ? 1 : 0] = bytesOf(pathFromQString(stick.pioneer) / "rekordbox" / "export.pdb");
        }
        check(!bytes[0].empty() && bytes[0] == bytes[1], "2: export.pdb is the same to the byte");
        check(tables[0] == tables[1], "2: one by one:\n" + tables[0] + "at once:\n" + tables[1]);
        check(staged[0] == staged[1], "2: one by one:\n" + staged[0] + "at once:\n" + staged[1]);
    }
    // One add and one removal against what they are to write, by hand:
    // both ways above run through the same code.
    {
        const Stick stick = makeStick(pdbFixtures, olFixture);
        PlaylistEditController edits;
        const auto one = [&stick](const char *name) { return QString::fromStdString(stick.file(name)); };
        waitStaged(edits,
                   edits.addToPlaylist(stick.pioneer, stick.engine, inFolder, one("a05"), QStringLiteral("Tone a05"), -1,
                                       {}, inFolderTitles),
                   "2: one add");
        waitStaged(edits,
                   edits.removeFromPlaylist(stick.pioneer, stick.engine, q1, one("a02"), QStringLiteral("Tone a02"),
                                            q1Titles),
                   "2: one removal");
        const std::string everywhere = "|rekordbox+onelibrary+engine|";
        const std::string staged = stagedInFull(stick, edits);
        check(staged.starts_with("Add \"Tone a05\" to \"F1/F1A\"" + everywhere + "-1|\nRemove \"Tone a02\" from \"Q1\""
                                 + everywhere + "-2|\n"),
              "2: the two staged: " + staged);
        save(stick, "2: by hand");
        checkHolds(stick, "F1/F1A", "F1A", {"b01", "c01", "a05"}, {"b01", "c01", "a05"}, "2: by hand");
        checkHolds(stick, "Q1", "Q1", {"a01", "a03", "a04", "a05"}, {"a01", "a03", "a04", "a05"}, "2: by hand");
        // Engine: the new entry last in the chain, the one before a02's
        // linked to the one after it. The fixture made entries 1 to 7.
        const std::string entries =
            rowsInEngine(stick, "SELECT p.title, e.id, t.path, e.nextEntityId, e.membershipReference, "
                                "e.databaseUuid = (SELECT uuid FROM Information LIMIT 1) FROM PlaylistEntity e "
                                "JOIN Playlist p ON p.id = e.listId JOIN Track t ON t.id = e.trackId ORDER BY e.id");
        const auto path = [](const char *name) { return "../Contents/" + Files.at(name); };
        check(entries == "Q1|1|" + path("a01") + "|3|0|1\nQ1|3|" + path("a03") + "|4|0|1\nQ1|4|" + path("a04")
                             + "|5|0|1\nQ1|5|" + path("a05") + "|0|0|1\nF1A|6|" + path("b01") + "|7|0|1\nF1A|7|"
                             + path("c01") + "|8|0|1\nF1A|8|" + path("a05") + "|0|0|1\n",
              "2: by hand, Engine's entries:\n" + entries);
        // OneLibrary: numbered from 1 without a gap.
        const std::string numbered = rowsInOneLibrary(
            stick, "SELECT p.name, c.sequenceNo, t.path FROM playlist_content c JOIN playlist p "
                   "ON p.playlist_id = c.playlist_id JOIN content t ON t.content_id = c.content_id "
                   "WHERE p.name IN ('Q1', 'F1A') ORDER BY p.name DESC, c.sequenceNo", 3);
        const auto inOneLibrary = [](const char *name) { return "/Contents/" + Files.at(name) + "\n"; };
        check(numbered == "Q1|1|" + inOneLibrary("a01") + "Q1|2|" + inOneLibrary("a03") + "Q1|3|" + inOneLibrary("a04")
                              + "Q1|4|" + inOneLibrary("a05") + "F1A|1|" + inOneLibrary("b01") + "F1A|2|"
                              + inOneLibrary("c01") + "F1A|3|" + inOneLibrary("a05"),
              "2: by hand, OneLibrary's entries:\n" + numbered);
    }
    std::cout << "case 2 (the same as one by one) OK" << std::endl;

    // 3. One that cannot go refuses them all, and the reason says so.
    {
        const Stick stick = makeStick(pdbFixtures, olFixture);
        PlaylistEditController edits;
        QVariantList tracks = stick.tracks({"a01", "a02"});
        tracks << QVariantMap{{QStringLiteral("title"), QStringLiteral("Streamed")}};
        check(!edits.addTracksToPlaylist(stick.pioneer, stick.engine, inFolder, tracks, {}, inFolderTitles),
              "3: refused");
        check(edits.errorMessage().contains(QStringLiteral("\"Streamed\" has no file"))
                  && edits.errorMessage().endsWith(QStringLiteral("So none of the 3 tracks is added.")),
              "3: " + edits.errorMessage().toStdString());
        check(edits.addTracksToPlaylist(stick.pioneer, stick.engine, QStringLiteral("Nope"), stick.tracks({"a01", "a02"}),
                                        {}, {QStringLiteral("Nope")}),
              "3: looked up");
        wait(edits, "3");
        check(edits.errorMessage().contains(QStringLiteral("No library on the stick has a playlist \"Nope\"")),
              "3: " + edits.errorMessage().toStdString());
        // The playlist moved out of is not there: no half of the move.
        check(edits.addTracksToPlaylist(stick.pioneer, stick.engine, inFolder, stick.tracks({"a01", "a02"}),
                                        QStringLiteral("Nope"), inFolderTitles, {QStringLiteral("Nope")}),
              "3: looked up, the move");
        wait(edits, "3: the move");
        check(!edits.errorMessage().isEmpty(), "3: the move is refused");
        check(!edits.addTracksToPlaylist(stick.pioneer, stick.engine, q1, stick.tracks({"a01", "a02"}), q1, q1Titles,
                                         q1Titles),
              "3: from a playlist into itself");
        check(edits.errorMessage()
                  == QStringLiteral("The tracks are in \"Q1\" already, so there is nothing to move. Choose another "
                                    "playlist."),
              "3: " + edits.errorMessage().toStdString());
        check(!edits.addTracksToPlaylist(stick.pioneer, stick.engine, q1, stick.tracks({"a01"}), q1, q1Titles, q1Titles)
                  && edits.errorMessage()
                         == QStringLiteral("The track is in \"Q1\" already, so there is nothing to move. Choose another "
                                           "playlist."),
              "3: one track: " + edits.errorMessage().toStdString());
        checkPending(stick, {}, "3: nothing staged");
        // Nor out of a playlist that is not on the stick yet.
        const QString fresh = QStringLiteral("Fresh");
        waitStaged(edits, edits.createPlaylist(stick.pioneer, stick.engine, fresh), "3: create");
        waitStaged(edits,
                   edits.addTracksToPlaylist(stick.pioneer, stick.engine, fresh, stick.tracks({"a01", "a02"}), {}, {fresh}),
                   "3: into the new one");
        const QStringList before = sessionOf(stick)->pendingIds();
        for (const Names &names : {Names{"a01"}, Names{"a01", "a02"}}) {
            check(!edits.addTracksToPlaylist(stick.pioneer, stick.engine, inFolder, stick.tracks(names), fresh,
                                             inFolderTitles, {fresh}),
                  "3: out of the new one");
            check(edits.errorMessage()
                      == (names.size() == 1
                              ? QStringLiteral("\"Fresh\" is not saved yet. Save first, then move the track.")
                              : QStringLiteral("\"Fresh\" is not saved yet. Save first, then move the tracks.")),
                  "3: " + edits.errorMessage().toStdString());
        }
        checkPending(stick, before, "3: what waits is as it was");
        sessionOf(stick)->discard();
    }
    std::cout << "case 3 (all or none) OK" << std::endl;

    // 4. Moved, where Engine lacks one of them: asked once, and only what
    //    is added is taken out.
    {
        const Stick stick = makeStick(pdbFixtures, olFixture);
        takeOutOfEngine(stick, "a04");
        PlaylistEditController edits;
        QSignalSpy asked(&edits, &PlaylistEditController::additionsNeedLibraries);
        QSignalSpy askedOne(&edits, &PlaylistEditController::additionNeedsLibraries);
        QSignalSpy dropped(&edits, &PlaylistEditController::waitingAdditionsDropped);
        const auto ask = [&](const Names &names) {
            return edits.addTracksToPlaylist(stick.pioneer, stick.engine, inFolder, stick.tracks(names), q1,
                                             inFolderTitles, q1Titles);
        };
        const auto move = [&](const Names &names) {
            const int before = edits.lookupsStarted();
            waitStaged(edits, ask(names), "4: move");
            check(edits.lookupsStarted() == before + 1, "4: one look for both playlists");
            check(asked.count() == 1 && askedOne.isEmpty(), "4: one question");
            checkPending(stick, {}, "4: nothing staged while the page asks");
            return asked.takeFirst().at(0).toMap();
        };
        QVariantMap question = move({"a03", "a04", "a05"});
        const auto number = [&question](const char *what) { return question.value(QLatin1String(what)).toInt(); };
        check(question.value(QStringLiteral("playlist")).toString() == inFolder && number("tracks") == 3
                  && number("lacking") == 1 && number("everywhere") == 2 && number("nowhere") == 0
                  && question.value(QStringLiteral("alike")).toBool(),
              "4: the counts asked with");
        check(question.value(QStringLiteral("missingLibraries")).toStringList().size() == 1
                  && question.value(QStringLiteral("addedLibraries")).toStringList()
                         == QStringList{QStringLiteral("rekordbox"), QStringLiteral("OneLibrary")},
              "4: the libraries asked with");
        waitStaged(edits, ask({"a03", "a04", "a05"}), "4: the same move again");
        check(asked.isEmpty(), "4: not asked twice while the first question waits");
        edits.dropAdditions(number("ask"));
        edits.addAllAnyway(number("ask"));
        checkPending(stick, {}, "4: answered \"Don't add\", and only once");

        // An edit beside it, so that there is something to discard.
        question = move({"a03", "a04"});
        waitStaged(edits,
                   edits.removeTracksFromPlaylist(stick.pioneer, stick.engine, q1, stick.tracks({"a01"}), q1Titles),
                   "4: another edit");
        sessionOf(stick)->discard();
        check(dropped.count() == 1, "4: a discard drops the question");
        edits.addAllAnyway(number("ask"));
        checkPending(stick, {}, "4: and an answer after it does nothing");

        question = move({"a03", "a04", "a05"});
        edits.addAllAnyway(number("ask"));
        checkPending(stick,
                     added(stick, "F1/F1A", {"a03", "a04", "a05"}) + removed(stick, "Q1", {"a03", "a04", "a05"}),
                     "4: all of them, the adds first");
        sessionOf(stick)->discard();

        // One that no library has is never taken out either.
        question = move({"a03", "gone", "a04"});
        check(number("nowhere") == 1 && number("lacking") == 2
                  && !question.value(QStringLiteral("alike")).toBool(),
              "4: one is nowhere");
        edits.addAllAnyway(number("ask"));
        checkPending(stick, added(stick, "F1/F1A", {"a03", "a04"}) + removed(stick, "Q1", {"a03", "a04"}),
                     "4: all but the one that is nowhere");
        sessionOf(stick)->discard();

        question = move({"a03", "a04", "a05"});
        edits.addOnlyThoseEverywhere(number("ask"));
        checkPending(stick, added(stick, "F1/F1A", {"a03", "a05"}) + removed(stick, "Q1", {"a03", "a05"}),
                     "4: only those in every library");
        save(stick, "4");
        const Names held{"b01", "c01", "a03", "a05"};
        checkHolds(stick, "F1/F1A", "F1A", held, held, "4");
        checkHolds(stick, "Q1", "Q1", {"a01", "a02", "a04"}, {"a01", "a02"}, "4: a04 stays where it was");
    }
    std::cout << "case 4 (a move, and the one question) OK" << std::endl;

    // 5. Kept over a crash: the same again, with one look for the adds and
    //    one for the removals.
    for (const std::string now : {"as it was", "a track gone from Engine", "the playlist gone"}) {
        const std::string what = "5, " + now;
        const Stick stick = makeStick(pdbFixtures, olFixture);
        const QStringList adds = added(stick, "F1/F1A", {"a03", "a01", "a02"});
        const QStringList outs = removed(stick, "Q1", {"a04", "a05"});
        {
            PlaylistEditController edits;
            waitStaged(edits,
                       edits.addTracksToPlaylist(stick.pioneer, stick.engine, inFolder,
                                                 stick.tracks({"a03", "a01", "a02"}), {}, inFolderTitles),
                       what + ": add");
            waitStaged(edits,
                       edits.removeTracksFromPlaylist(stick.pioneer, stick.engine, q1, stick.tracks({"a04", "a05"}),
                                                      q1Titles),
                       what + ": remove");
            checkPending(stick, adds + outs, what + ": staged");
        }
        // The controller went first, as in a crash: what it kept stays.
        sessionOf(stick)->discard();
        if (now == "a track gone from Engine") {
            takeOutOfEngine(stick, "a01");
        } else if (now == "the playlist gone") {
            deletePlaylist(stick, {"F1", "F1A"}, everyLibrary);
        }
        PlaylistEditController edits;
        check(edits.leftOverEdits(stick.pioneer, stick.engine).value(QStringLiteral("count")).toInt() == 5,
              what + ": five kept");
        QSignalSpy kept(&edits, &PlaylistEditController::leftOverEditsKept);
        QSignalSpy asked(&edits, &PlaylistEditController::additionNeedsLibraries);
        check(edits.keepLeftOverEdits(stick.pioneer, stick.engine), what + ": kept again");
        check(QTest::qWaitFor([&]() { return kept.count() > 0; }, 120000), what + ": it ends");
        check(edits.lookupsStarted() == 2, what + ": two looks for five edits");
        const int count = kept.first().at(0).toInt();
        const QStringList refusals = kept.first().at(2).toStringList();
        if (now == "as it was") {
            check(count == 5 && refusals.isEmpty() && asked.isEmpty(), what + ": all five");
            checkPending(stick, adds + outs, what + ": the same batch");
        } else if (now == "a track gone from Engine") {
            check(count == 5 && refusals.isEmpty() && asked.count() == 1, what + ": one is asked about");
            checkPending(stick, added(stick, "F1/F1A", {"a03", "a02"}) + outs, what + ": the others are staged");
        } else {
            check(count == 2 && refusals.size() == 3, what + ": the three adds are refused, each counted");
            check(edits.errorMessage().startsWith(QStringLiteral("3 of 5 edits could not be kept"))
                      && edits.errorMessage().count(QStringLiteral("No library on the stick")) == 1,
                  what + ": the reason once: " + edits.errorMessage().toStdString());
            checkPending(stick, outs, what + ": the removals are staged");
        }
        sessionOf(stick)->discard();
    }
    std::cout << "case 5 (kept over a crash) OK" << std::endl;

    // 6. A move kept over a crash is one move still: a track is taken out
    //    only where its add is staged. One and several, beside a track only
    //    taken out (a01), which stays so.
    for (const Names &names : {Names{"a04"}, Names{"a03", "a04", "a05"}}) {
        for (const std::string now : {"as it was", "added again after", "the target gone", "the source gone",
                                      "asked, not added", "asked, added", "kept by the build before"}) {
            const std::string what = "6, " + std::to_string(names.size()) + ", " + now;
            const int moved = static_cast<int>(names.size());
            const Stick stick = makeStick(pdbFixtures, olFixture);
            const QStringList alone = removed(stick, "Q1", {"a01"});
            const QStringList whole = alone + added(stick, "F1/F1A", names) + removed(stick, "Q1", names);
            {
                PlaylistEditController edits;
                waitStaged(edits,
                           edits.removeTracksFromPlaylist(stick.pioneer, stick.engine, q1, stick.tracks({"a01"}),
                                                          q1Titles),
                           what + ": remove");
                const int before = edits.lookupsStarted();
                if (names.size() == 1) {
                    waitStaged(edits,
                               edits.addToPlaylist(stick.pioneer, stick.engine, inFolder,
                                                   QString::fromStdString(stick.file("a04")),
                                                   QStringLiteral("Tone a04"), -1, q1, inFolderTitles, q1Titles),
                               what + ": move");
                } else {
                    waitStaged(edits,
                               edits.addTracksToPlaylist(stick.pioneer, stick.engine, inFolder, stick.tracks(names), q1,
                                                         inFolderTitles, q1Titles),
                               what + ": move");
                }
                check(edits.lookupsStarted() == before + 1, what + ": both halves from one look");
                checkPending(stick, whole, what + ": staged");
                if (now == "added again after") {
                    // The adds go last, and the removals behind them again.
                    waitStaged(edits,
                               edits.addTracksToPlaylist(stick.pioneer, stick.engine, inFolder, stick.tracks(names), {},
                                                         inFolderTitles),
                               what + ": add again");
                    checkPending(stick, whole, what + ": both halves again, the adds first");
                    check(movesStaged(stick, what) == moved, what + ": each one unit");
                }
                if (now == "kept by the build before") {
                    keptByTheBuildBefore(edits.leftOverEditsFile(stick.pioneer, stick.engine));
                }
            }
            sessionOf(stick)->discard();
            if (now == "the target gone") {
                deletePlaylist(stick, {"F1", "F1A"}, everyLibrary);
            } else if (now == "the source gone") {
                deletePlaylist(stick, {"Q1"}, everyLibrary);
            } else if (now.starts_with("asked")) {
                takeOutOfEngine(stick, "a04");
            }
            PlaylistEditController edits;
            QSignalSpy kept(&edits, &PlaylistEditController::leftOverEditsKept);
            QSignalSpy asked(&edits, &PlaylistEditController::additionNeedsLibraries);
            check(edits.keepLeftOverEdits(stick.pioneer, stick.engine), what + ": kept again");
            check(QTest::qWaitFor([&]() { return kept.count() > 0; }, 120000), what + ": it ends");
            const int count = kept.first().at(0).toInt();
            const int total = kept.first().at(1).toInt();
            const int refusals = static_cast<int>(kept.first().at(2).toStringList().size());
            const std::string said = edits.errorMessage().toStdString();
            check(total == 1 + 2 * moved && count + refusals == total, what + ": every edit is counted");
            if (now == "as it was" || now == "added again after") {
                check(refusals == 0 && said.empty(), what + ": all kept: " + said);
                checkPending(stick, whole, what + ": the same move");
            } else if (now == "the target gone") {
                check(count == 1, what + ": both halves are refused: " + said);
                check(edits.errorMessage().contains(QStringLiteral("No library on the stick has a playlist"))
                          && edits.errorMessage().contains(QStringLiteral("to move from \"Q1\" stays there")),
                      what + ": and it says so: " + said);
                checkPending(stick, alone, what + ": nothing of the move is staged");
            } else if (now == "the source gone") {
                // Out of nowhere any more, but the adds are still wanted.
                check(count == moved, what + ": the adds are kept: " + said);
                checkPending(stick, added(stick, "F1/F1A", names), what + ": the adds");
            } else if (now == "kept by the build before") {
                check(count == 1 + moved, what + ": the removals are left out: " + said);
                const QString left = moved == 1
                    ? QStringLiteral("\"Tone a04\" was not taken out of \"Q1\": an older Seabass kept this edit and did "
                                     "not note whether the track was moved from there. Take it out again if it should "
                                     "go.")
                    : QStringLiteral("3 tracks were not taken out of their playlists, the first of them \"Tone a03\" "
                                     "out of \"Q1\": an older Seabass kept these edits and did not note whether the "
                                     "tracks were moved from there. Take them out again if they should go.");
                check(edits.errorMessage().endsWith(QStringLiteral(" could not be kept: ") + left),
                      what + ": and it says so, once: " + said);
                checkPending(stick, alone + added(stick, "F1/F1A", names), what + ": the adds, and the one only taken out");
            } else {
                Names others = names;
                std::erase(others, "a04");
                const QStringList ready = alone + added(stick, "F1/F1A", others) + removed(stick, "Q1", others);
                check(refusals == 0 && asked.count() == 1, what + ": one question: " + said);
                checkPending(stick, ready, what + ": neither half of the one asked about");
                if (now == "asked, added") {
                    edits.addAnyway(inFolder, QString::fromStdString(stick.file("a04")));
                    checkPending(stick, ready + added(stick, "F1/F1A", {"a04"}) + removed(stick, "Q1", {"a04"}),
                                 what + ": both halves");
                } else {
                    edits.dropAddition(inFolder, QString::fromStdString(stick.file("a04")));
                    checkPending(stick, ready, what + ": both halves dropped");
                    save(stick, what);
                    Names left{"a02", "a03", "a04", "a05"};
                    std::erase_if(left, [&](const std::string &name) {
                        return std::find(others.begin(), others.end(), name) != others.end();
                    });
                    Names leftInEngine = left;
                    std::erase(leftInEngine, "a04");
                    checkHolds(stick, "Q1", "Q1", left, leftInEngine, what + ": it stays where it was");
                }
            }
            sessionOf(stick)->discard();
        }
    }
    std::cout << "case 6 (a move kept over a crash) OK" << std::endl;

    // 7. Moved into a playlist that one library lacks: taken out only
    //    where it goes in, and that is said.
    for (const Names &names : {Names{"a04"}, Names{"a03", "a04"}}) {
        const std::string what = "7, " + std::to_string(names.size());
        const auto move = [&](PlaylistEditController &edits, const Stick &stick) {
            waitStaged(edits,
                       names.size() == 1
                           ? edits.addToPlaylist(stick.pioneer, stick.engine, inFolder,
                                                 QString::fromStdString(stick.file("a04")), QStringLiteral("Tone a04"),
                                                 -1, q1, inFolderTitles, q1Titles)
                           : edits.addTracksToPlaylist(stick.pioneer, stick.engine, inFolder, stick.tracks(names), q1,
                                                       inFolderTitles, q1Titles),
                       what + ": move");
        };
        const auto staysIn = [&](const char *library) {
            return QStringLiteral("In %1 nothing is taken out of \"Q1\", because \"F1/F1A\" is not there.")
                .arg(QLatin1String(library));
        };
        const auto times = [&](const std::string &adds, const std::string &outs) {
            std::string all;
            for (const std::string &one : {adds, outs}) {
                for (std::size_t i = 0; i < names.size(); ++i) {
                    all += (all.empty() ? "" : " ") + one;
                }
            }
            return all;
        };
        {
            const Stick stick = makeStick(pdbFixtures, olFixture);
            deletePlaylist(stick, {"F1", "F1A"}, {QStringLiteral("engine")});
            PlaylistEditController edits;
            QSignalSpy told(&edits, &PlaylistEditController::stagedWithNote);
            move(edits, stick);
            checkPending(stick, added(stick, "F1/F1A", names) + removed(stick, "Q1", names), what + ": staged");
            check(librariesStaged(stick) == times("rekordbox+onelibrary", "rekordbox+onelibrary"),
                  what + ": the libraries: " + librariesStaged(stick));
            check(told.count() == 1 && told.first().at(0).toString() == staysIn("Engine DJ"),
                  what + ": told once: " + (told.isEmpty() ? "" : told.first().at(0).toString().toStdString()));
            // The count beside the playlist is the shown library's.
            edits.setProperty("libraryShown", QStringLiteral("engine"));
            check(edits.trackCountChange(q1) == 0, what + ": none leaves Engine's Q1");
            edits.setProperty("libraryShown", QStringLiteral("rekordbox"));
            check(edits.trackCountChange(q1) == -static_cast<int>(names.size()), what + ": they leave rekordbox's");
            save(stick, what);
            Names left{"a01", "a02", "a03", "a04", "a05"};
            std::erase_if(left, [&](const std::string &name) {
                return std::find(names.begin(), names.end(), name) != names.end();
            });
            Names in{"b01", "c01"};
            in.insert(in.end(), names.begin(), names.end());
            checkHolds(stick, "Q1", "Q1", left, {"a01", "a02", "a03", "a04", "a05"}, what);
            checkHolds(stick, "F1/F1A", "F1A", in, {}, what);
        }
        {
            // Asked about for another reason, the question says it.
            const Stick stick = makeStick(pdbFixtures, olFixture);
            deletePlaylist(stick, {"F1", "F1A"}, {QStringLiteral("onelibrary")});
            takeOutOfEngine(stick, "a04");
            PlaylistEditController edits;
            QSignalSpy told(&edits, &PlaylistEditController::stagedWithNote);
            QSignalSpy asked(&edits, &PlaylistEditController::additionsNeedLibraries);
            move(edits, stick);
            checkPending(stick, {}, what + ": asked first");
            const QString file = QString::fromStdString(stick.file("a04"));
            QString question;
            if (names.size() == 1) {
                QMetaObject::invokeMethod(&edits, "stayingNote", Q_RETURN_ARG(QString, question), Q_ARG(QString, inFolder),
                                          Q_ARG(QString, file));
                edits.addAnyway(inFolder, file);
            } else {
                check(asked.count() == 1, what + ": one question");
                const QVariantMap asks = asked.first().at(0).toMap();
                question = asks.value(QStringLiteral("stays")).toString();
                edits.addAllAnyway(asks.value(QStringLiteral("ask")).toInt());
            }
            check(question == staysIn("OneLibrary"), what + ": the question says it: " + question.toStdString());
            check(told.isEmpty(), what + ": and it is not told again");
            const std::string wanted = names.size() == 1 ? "rekordbox+engine rekordbox"
                                                         : "rekordbox+engine rekordbox+engine rekordbox+engine rekordbox";
            check(librariesStaged(stick) == wanted, what + ": out where it goes in: " + librariesStaged(stick));
            sessionOf(stick)->discard();
        }
        {
            // No library has both: an add, and nothing taken out.
            const Stick stick = makeStick(pdbFixtures, olFixture);
            deletePlaylist(stick, {"F1", "F1A"}, {QStringLiteral("engine")});
            deletePlaylist(stick, {"Q1"}, {QStringLiteral("rekordbox"), QStringLiteral("onelibrary")});
            PlaylistEditController edits;
            QSignalSpy told(&edits, &PlaylistEditController::stagedWithNote);
            move(edits, stick);
            checkPending(stick, added(stick, "F1/F1A", names), what + ": only added");
            check(told.count() == 1 && told.first().at(0).toString() == staysIn("Engine DJ"), what + ": and told");
            sessionOf(stick)->discard();
        }
    }
    std::cout << "case 7 (a move out only of the libraries it goes into) OK" << std::endl;

    // 8. The add of a move taken back, its removal goes with it, however it
    //    is taken back: the track would be in neither playlist else.
    {
        const auto move = [&](PlaylistEditController &edits, const Stick &stick, const QString &into, const Names &names) {
            waitStaged(edits,
                       edits.addTracksToPlaylist(stick.pioneer, stick.engine, into, stick.tracks(names), q1,
                                                 into == inFolder ? inFolderTitles : QStringList{into}, q1Titles),
                       "8: move");
        };
        const auto file = [](const Stick &stick, const char *name) { return QString::fromStdString(stick.file(name)); };
        const auto movedInto = [](PlaylistEditController &edits, const QString &playlist, const QString &track) {
            bool moved = false;
            check(QMetaObject::invokeMethod(&edits, "isMovedInto", Q_RETURN_ARG(bool, moved), Q_ARG(QString, playlist),
                                            Q_ARG(QString, track)),
                  "8: the page can ask whether it is a move");
            return moved;
        };
        {
            const Stick stick = makeStick(pdbFixtures, olFixture);
            PlaylistEditController edits;
            QSignalSpy changed(&edits, &PlaylistEditController::pendingChanged);
            move(edits, stick, inFolder, {"a03", "a04"});
            const auto changes = changed.count();
            edits.keepOutOfPlaylist(inFolder, file(stick, "a04"));
            checkPending(stick, added(stick, "F1/F1A", {"a03"}) + removed(stick, "Q1", {"a03"}),
                         "8: that track's move, whole");
            check(changed.count() == changes + 1, "8: in one step");
            save(stick, "8");
            checkHolds(stick, "Q1", "Q1", {"a01", "a02", "a04", "a05"}, {"a01", "a02", "a04", "a05"}, "8");
            checkHolds(stick, "F1/F1A", "F1A", {"b01", "c01", "a03"}, {"b01", "c01", "a03"}, "8");
        }
        {
            // Kept in the source, it is in both: an add by itself from then.
            const Stick stick = makeStick(pdbFixtures, olFixture);
            PlaylistEditController edits;
            move(edits, stick, inFolder, {"a03", "a04"});
            edits.keepInPlaylist(q1, file(stick, "a04"));
            checkPending(stick, added(stick, "F1/F1A", {"a03", "a04"}) + removed(stick, "Q1", {"a03"}), "8: kept in both");
            check(movedInto(edits, inFolder, file(stick, "a03")) && !movedInto(edits, inFolder, file(stick, "a04")),
                  "8: only one is a move still");
            edits.keepOutOfPlaylist(inFolder, file(stick, "a04"));
            checkPending(stick, added(stick, "F1/F1A", {"a03"}) + removed(stick, "Q1", {"a03"}), "8: the add alone");
            // One taken out for its own sake stays taken out.
            waitStaged(edits,
                       edits.addToPlaylist(stick.pioneer, stick.engine, inFolder, file(stick, "a05"),
                                           QStringLiteral("Tone a05"), -1, {}, inFolderTitles),
                       "8: add");
            waitStaged(edits,
                       edits.removeFromPlaylist(stick.pioneer, stick.engine, q1, file(stick, "a05"),
                                                QStringLiteral("Tone a05"), q1Titles),
                       "8: and remove");
            check(!movedInto(edits, inFolder, file(stick, "a05")), "8: two edits are no move");
            edits.keepOutOfPlaylist(inFolder, file(stick, "a05"));
            checkPending(stick, added(stick, "F1/F1A", {"a03"}) + removed(stick, "Q1", {"a03", "a05"}),
                         "8: the removal is an edit of its own");
            sessionOf(stick)->discard();
        }
        {
            // There and back: the way back taken back leaves the way there.
            const Stick stick = makeStick(pdbFixtures, olFixture);
            PlaylistEditController edits;
            move(edits, stick, inFolder, {"a01"});
            waitStaged(edits,
                       edits.addTracksToPlaylist(stick.pioneer, stick.engine, q1, stick.tracks({"a01"}), inFolder,
                                                 q1Titles, inFolderTitles),
                       "8: and back");
            edits.keepOutOfPlaylist(q1, file(stick, "a01"));
            checkPending(stick, added(stick, "F1/F1A", {"a01"}) + removed(stick, "Q1", {"a01"}), "8: the way there");
            sessionOf(stick)->discard();
        }
        {
            // Limited to some libraries, and kept over a crash.
            const Stick stick = makeStick(pdbFixtures, olFixture);
            deletePlaylist(stick, {"F1", "F1A"}, {QStringLiteral("engine")});
            {
                PlaylistEditController edits;
                move(edits, stick, inFolder, {"a04"});
            }
            sessionOf(stick)->discard();
            PlaylistEditController edits;
            QSignalSpy kept(&edits, &PlaylistEditController::leftOverEditsKept);
            QSignalSpy told(&edits, &PlaylistEditController::stagedWithNote);
            check(edits.keepLeftOverEdits(stick.pioneer, stick.engine), "8: kept again");
            check(QTest::qWaitFor([&]() { return kept.count() > 0; }, 120000), "8: it ends");
            check(told.count() == 1
                      && told.first().at(0).toString()
                             == QStringLiteral("In Engine DJ nothing is taken out of \"Q1\", because \"F1/F1A\" is not "
                                               "there."),
                  "8: where it is not taken out is said again");
            check(librariesStaged(stick) == "rekordbox+onelibrary rekordbox+onelibrary",
                  "8: both halves again: " + librariesStaged(stick));
            edits.keepOutOfPlaylist(inFolder, file(stick, "a04"));
            checkPending(stick, {}, "8: none is left");
        }
        {
            // Into a playlist not made yet, renamed, then not made at all.
            const Stick stick = makeStick(pdbFixtures, olFixture);
            PlaylistEditController edits;
            waitStaged(edits, edits.createPlaylist(stick.pioneer, stick.engine, QStringLiteral("Fresh")), "8: create");
            move(edits, stick, QStringLiteral("Fresh"), {"a03", "a04"});
            waitStaged(edits,
                       edits.renamePlaylist(stick.pioneer, stick.engine, QStringLiteral("Fresh"), QStringLiteral("Fresher")),
                       "8: rename");
            check(movedInto(edits, QStringLiteral("Fresher"), file(stick, "a03")), "8: a move under the new name");
            check(movesStaged(stick, "8: renamed") == 2, "8: one unit with the adds of the new name");
            edits.dropNewPlaylist(QStringLiteral("Fresher"));
            checkPending(stick, {}, "8: the tracks stay in Q1");
        }
        for (const bool withTracks : {false, true}) {
            // The playlist they go to deleted: the tracks stay where they
            // are. One only added there is as it was.
            const std::string what = withTracks ? "8: deleted with its tracks" : "8: deleted";
            const Stick stick = makeStick(pdbFixtures, olFixture);
            PlaylistEditController edits;
            QSignalSpy told(&edits, SIGNAL(movesTakenBack(QString)));
            move(edits, stick, inFolder, {"a03", "a04"});
            waitStaged(edits,
                       edits.addTracksToPlaylist(stick.pioneer, stick.engine, inFolder, stick.tracks({"a05"}), {},
                                                 inFolderTitles),
                       what + ": add");
            // Its folder is refused while tracks wait in it.
            check(!edits.planFolderDelete(stick.pioneer, stick.engine, {QStringLiteral("F1")})
                      && edits.errorMessage().contains(QStringLiteral("edits waiting to be saved inside it")),
                  what + ": the folder: " + edits.errorMessage().toStdString());
            check(movesStaged(stick, what) == 2, what + ": two moves");
            waitStaged(edits,
                       withTracks
                           ? edits.deletePlaylistWithTracks(stick.pioneer, stick.engine, inFolder, -1, inFolderTitles)
                           : edits.deletePlaylist(stick.pioneer, stick.engine, inFolder, inFolderTitles),
                       what);
            QStringList left = sessionOf(stick)->pendingIds();
            left.removeAll(DeleteTracksChange::idForPlaylist("F1/F1A"));
            check(left == added(stick, "F1/F1A", {"a05"}) + QStringList{DeletePlaylistChange::idFor("F1/F1A")},
                  what + ": neither half of the moves: " + left.join(QStringLiteral(", ")).toStdString());
            check(told.count() == 1
                      && told.first().at(0).toString()
                             == QStringLiteral("What was to move to \"F1/F1A\" stays where it is."),
                  what + ": and it says so");
            if (!withTracks) {
                save(stick, what);
                const Names all{"a01", "a02", "a03", "a04", "a05"};
                checkHolds(stick, "Q1", "Q1", all, all, what);
            }
            sessionOf(stick)->discard();
        }
        // Removed from the playlist they are to go to: that takes the move
        // back, and only what the stick has there is taken out of it. b01 is
        // both on the stick and added again.
        for (const bool one : {false, true}) {
            const std::string what = one ? "8: removed one by one" : "8: removed";
            const Names names{"a03", "a04", "a01", "b01", "c01"};
            const Stick stick = makeStick(pdbFixtures, olFixture);
            PlaylistEditController edits;
            QSignalSpy told(&edits, SIGNAL(movesTakenBack(QString)));
            move(edits, stick, inFolder, {"a03", "a04", "a05"});
            waitStaged(edits,
                       edits.addTracksToPlaylist(stick.pioneer, stick.engine, inFolder, stick.tracks({"a01", "b01"}), {},
                                                 inFolderTitles),
                       what + ": add");
            QSignalSpy changed(&edits, &PlaylistEditController::pendingChanged);
            if (one) {
                for (const std::string &name : names) {
                    waitStaged(edits,
                               edits.removeFromPlaylist(stick.pioneer, stick.engine, inFolder,
                                                        QString::fromStdString(stick.file(name)),
                                                        QStringLiteral("Tone"), inFolderTitles),
                               what);
                }
            } else {
                waitStaged(edits,
                           edits.removeTracksFromPlaylist(stick.pioneer, stick.engine, inFolder, stick.tracks(names),
                                                          inFolderTitles),
                           what);
                check(changed.count() <= 2, what + ": the page is not told track by track");
            }
            checkPending(stick,
                         added(stick, "F1/F1A", {"a05"}) + removed(stick, "Q1", {"a05"})
                             + removed(stick, "F1/F1A", {"b01", "c01"}),
                         what + ": what is left");
            check(told.count() == (one ? 2 : 1)
                      && told.first().at(0).toString()
                             == (one ? QStringLiteral("What was to move to \"F1/F1A\" stays where it is.")
                                     : QStringLiteral("2 tracks that were to move to \"F1/F1A\" stay where they are.")),
                  what + ": and it says so");
            save(stick, what);
            const Names stays{"a01", "a02", "a03", "a04"};
            checkHolds(stick, "Q1", "Q1", stays, stays, what);
            checkHolds(stick, "F1/F1A", "F1A", {"a05"}, {"a05"}, what);
        }
        {
            // A playlist not made yet has nothing else to take out; and
            // several adds taken back at once are told once.
            const Stick stick = makeStick(pdbFixtures, olFixture);
            const QString fresh = QStringLiteral("Fresh");
            PlaylistEditController edits;
            waitStaged(edits, edits.createPlaylist(stick.pioneer, stick.engine, fresh), "8: create");
            move(edits, stick, fresh, {"a03", "a04", "a05"});
            waitStaged(edits,
                       edits.removeTracksFromPlaylist(stick.pioneer, stick.engine, fresh, stick.tracks({"a03"}), {fresh}),
                       "8: removed from a new playlist");
            checkPending(stick,
                         QStringList{CreatePlaylistChange::idFor("Fresh")} + added(stick, "Fresh", {"a04", "a05"})
                             + removed(stick, "Q1", {"a04", "a05"}),
                         "8: that one stays in Q1");
            QSignalSpy changed(&edits, &PlaylistEditController::pendingChanged);
            QSignalSpy told(&edits, &PlaylistEditController::movesTakenBack);
            check(QMetaObject::invokeMethod(&edits, "keepTracksOutOfPlaylist", Q_ARG(QString, fresh),
                                            Q_ARG(QVariantList, stick.tracks({"a04", "a05"}))),
                  "8: the page can take several back");
            check(changed.count() == 1, "8: several taken back, told once");
            check(told.count() == 1
                      && told.first().at(0).toString()
                             == QStringLiteral("2 tracks that were to move to \"Fresh\" stay where they are."),
                  "8: and that they are not moved");
            checkPending(stick, {CreatePlaylistChange::idFor("Fresh")}, "8: all of them stay");
            sessionOf(stick)->discard();
        }
        for (const bool one : {false, true}) {
            // Removed from the playlist it is to leave anyway: the removal
            // stays the move's, so the take-back puts it back.
            const std::string what = one ? "8: leaving, removed alone" : "8: leaving, removed with another";
            const Stick stick = makeStick(pdbFixtures, olFixture);
            PlaylistEditController edits;
            const auto removeFromQ1 = [&](const Names &names) {
                if (!one) {
                    waitStaged(edits,
                               edits.removeTracksFromPlaylist(stick.pioneer, stick.engine, q1, stick.tracks(names), q1Titles),
                               what);
                    return;
                }
                for (const std::string &name : names) {
                    waitStaged(edits,
                               edits.removeFromPlaylist(stick.pioneer, stick.engine, q1,
                                                        QString::fromStdString(stick.file(name)),
                                                        QStringLiteral("Tone"), q1Titles),
                               what);
                }
            };
            move(edits, stick, inFolder, {"a03"});
            removeFromQ1({"a03", "a01"});
            checkPending(stick, added(stick, "F1/F1A", {"a03"}) + removed(stick, "Q1", {"a03", "a01"}), what);
            check(movesStaged(stick, what) == 1, what + ": a move still");
            edits.keepTracksOutOfPlaylist(inFolder, stick.tracks({"a03"}));
            checkPending(stick, removed(stick, "Q1", {"a01"}), what + ": it stays in Q1");
            // Added to Q1 again since, that is what a removal takes back.
            move(edits, stick, inFolder, {"a03"});
            waitStaged(edits,
                       edits.addTracksToPlaylist(stick.pioneer, stick.engine, q1, stick.tracks({"a03"}), {}, q1Titles),
                       what + ": added again");
            removeFromQ1({"a03", "a02"});
            checkPending(stick, removed(stick, "Q1", {"a01"}) + added(stick, "F1/F1A", {"a03"})
                                    + removed(stick, "Q1", {"a03", "a02"}),
                         what + ": as it was moved");
            check(movesStaged(stick, what + ": added again") == 1, what + ": a move again");
            edits.keepTracksOutOfPlaylist(inFolder, stick.tracks({"a03"}));
            save(stick, what);
            const Names left{"a03", "a04", "a05"};
            checkHolds(stick, "Q1", "Q1", left, left, what);
            checkHolds(stick, "F1/F1A", "F1A", {"b01", "c01"}, {"b01", "c01"}, what);
        }
        {
            // The same with the add left alone at Save.
            const Stick stick = makeStick(pdbFixtures, olFixture);
            PlaylistEditController edits;
            move(edits, stick, inFolder, {"a03"});
            waitStaged(edits,
                       edits.removeTracksFromPlaylist(stick.pioneer, stick.engine, q1, stick.tracks({"a03", "a01"}),
                                                      q1Titles),
                       "8: leaving, and removed");
            check(sessionOf(stick)->stage(std::make_unique<AddLeftAlone>(stick.pioneer, stick.engine, "F1/F1A",
                                                                         stick.file("a03"), QStringLiteral("Tone a03"),
                                                                         everyLibrary)),
                  "8: the add in its place");
            checkPending(stick, added(stick, "F1/F1A", {"a03"}) + removed(stick, "Q1", {"a03", "a01"}), "8: staged");
            save(stick, "8: the add left alone");
            const Names left{"a02", "a03", "a04", "a05"};
            checkHolds(stick, "Q1", "Q1", left, left, "8: the add left alone");
        }
        {
            // The libraries of a move are not widened by a removal of it.
            const Stick stick = makeStick(pdbFixtures, olFixture);
            deletePlaylist(stick, {"F1", "F1A"}, {QStringLiteral("engine")});
            PlaylistEditController edits;
            move(edits, stick, inFolder, {"a04"});
            waitStaged(edits,
                       edits.removeTracksFromPlaylist(stick.pioneer, stick.engine, q1, stick.tracks({"a04"}), q1Titles),
                       "8: leaving some libraries");
            check(librariesStaged(stick) == "rekordbox+onelibrary rekordbox+onelibrary",
                  "8: only where it goes in: " + librariesStaged(stick));
            sessionOf(stick)->discard();
        }
        for (const QString &shown : {QStringLiteral("rekordbox"), QStringLiteral("engine")}) {
            // Another library's playlist has the track that is staged into
            // the one shown: with others or alone, the same is taken back.
            const std::string what = "8: a track of Engine's list, " + shown.toStdString() + " shown";
            const Stick stick = makeStick(pdbFixtures, olFixture);
            check(sessionOf(stick)->stage(std::make_unique<AddToPlaylistChange>(
                      stick.pioneer, stick.engine, "F1/F1A", stick.file("a03"), QStringLiteral("Tone a03"),
                      QStringList{QStringLiteral("engine")})),
                  what);
            save(stick, what);
            PlaylistEditController edits;
            edits.setProperty("libraryShown", shown);
            move(edits, stick, inFolder, {"a03"});
            waitStaged(edits,
                       edits.removeTracksFromPlaylist(stick.pioneer, stick.engine, inFolder, stick.tracks({"a03", "b01"}),
                                                      inFolderTitles),
                       what);
            const Names out = shown == QStringLiteral("engine") ? Names{"a03", "b01"} : Names{"b01"};
            checkPending(stick, removed(stick, "F1/F1A", out), what + ": what is taken out");
            save(stick, what);
            const Names all{"a01", "a02", "a03", "a04", "a05"};
            checkHolds(stick, "Q1", "Q1", all, all, what);
            checkHolds(stick, "F1/F1A", "F1A", {"c01"},
                       shown == QStringLiteral("engine") ? Names{"c01"} : Names{"c01", "a03"}, what);
        }
        for (const bool made : {false, true}) {
            // Asked twice before the stick was read: the second finds the
            // adds gone, and has nothing more to take out.
            const std::string what = made ? "8: asked twice, a new playlist" : "8: asked twice";
            const Stick stick = makeStick(pdbFixtures, olFixture);
            const QString into = made ? QStringLiteral("Fresh") : inFolder;
            const QStringList intoTitles = made ? QStringList{into} : inFolderTitles;
            PlaylistEditController edits;
            if (made) {
                waitStaged(edits, edits.createPlaylist(stick.pioneer, stick.engine, into), what + ": create");
            }
            move(edits, stick, into, {"a03", "a04"});
            const QVariantList tracks = stick.tracks(made ? Names{"a03", "a04"} : Names{"a03", "a04", "b01"});
            check(edits.removeTracksFromPlaylist(stick.pioneer, stick.engine, into, tracks, intoTitles), what);
            waitStaged(edits, edits.removeTracksFromPlaylist(stick.pioneer, stick.engine, into, tracks, intoTitles), what);
            checkPending(stick,
                         made ? QStringList{CreatePlaylistChange::idFor("Fresh")} : removed(stick, "F1/F1A", {"b01"}),
                         what + ": once is enough");
            sessionOf(stick)->discard();
        }
        {
            // Several put back, or kept at their places, told once.
            const Stick stick = makeStick(pdbFixtures, olFixture);
            PlaylistEditController edits;
            move(edits, stick, inFolder, {"a03", "a04"});
            waitStaged(edits,
                       edits.removeTracksFromPlaylist(stick.pioneer, stick.engine, q1, stick.tracks({"a05", "a01"}),
                                                      q1Titles),
                       "8: remove");
            QSignalSpy changed(&edits, &PlaylistEditController::pendingChanged);
            check(putBack(edits, q1, stick.tracks({"a03", "a05", "a02"})), "8: several can be put back");
            check(changed.count() == 1, "8: put back, told once");
            checkPending(stick, added(stick, "F1/F1A", {"a03", "a04"}) + removed(stick, "Q1", {"a04", "a01"}),
                         "8: those are in Q1 still");
            check(putBack(edits, q1, stick.tracks({"a02"})) && changed.count() == 1, "8: nothing to put back");
            sessionOf(stick)->discard();
        }
        {
            const Stick stick = makeStick(pdbFixtures, olFixture);
            PlaylistEditController edits;
            for (const char *name : {"a01", "a02", "a03"}) {
                waitStaged(edits,
                           edits.moveInPlaylist(stick.pioneer, stick.engine, q1, file(stick, name), QStringLiteral("Tone"),
                                                4, q1Titles),
                           "8: move within Q1");
            }
            QSignalSpy changed(&edits, &PlaylistEditController::pendingChanged);
            check(keepPlaces(edits, q1, stick.tracks({"a01", "a03"})), "8: several can be kept at their places");
            check(changed.count() == 1 && sessionOf(stick)->pendingCount() == 1 && edits.isMoveStaged(q1, file(stick, "a02")),
                  "8: kept at their places, told once");
            sessionOf(stick)->discard();
        }
        {
            // The playlist they go to moved into a new folder: that taken
            // back, the playlist is still there, and so is the move.
            const Stick stick = makeStick(pdbFixtures, olFixture);
            PlaylistEditController edits;
            move(edits, stick, inFolder, {"a03"});
            const QStringList before = sessionOf(stick)->pendingIds();
            waitStaged(edits, edits.createFolder(stick.pioneer, stick.engine, QStringLiteral("Box")), "8: a new folder");
            waitStaged(edits,
                       edits.movePlaylist(stick.pioneer, stick.engine, inFolderTitles, {QStringLiteral("Box")}, {}),
                       "8: the playlist into it");
            check(edits.dropNewFolder(QStringLiteral("Box")), "8: " + edits.errorMessage().toStdString());
            checkPending(stick, before, "8: the move, whole");
            check(movesStaged(stick, "8: the folder taken back") == 1, "8: and one unit");
            sessionOf(stick)->discard();
        }
        {
            // Step after step: no removal of a move is ever without its add.
            const Stick stick = makeStick(pdbFixtures, olFixture);
            PlaylistEditController edits;
            const QString fresh = QStringLiteral("Fresh");
            const auto staged = [&](int moves, const std::string &step) {
                const int now = movesStaged(stick, "8, " + step);
                check(now == moves, "8, " + step + ": " + std::to_string(now) + " moves");
            };
            const auto add = [&](const QString &into, const Names &names) {
                waitStaged(edits,
                           edits.addTracksToPlaylist(stick.pioneer, stick.engine, into, stick.tracks(names), {},
                                                     into == inFolder ? inFolderTitles : QStringList{into}),
                           "8: add");
            };
            waitStaged(edits, edits.createPlaylist(stick.pioneer, stick.engine, fresh), "8: create");
            move(edits, stick, fresh, {"a01"});
            staged(1, "into a new playlist");
            move(edits, stick, inFolder, {"a02", "a03"});
            staged(3, "two more");
            add(inFolder, {"a02"});
            staged(3, "one added again");
            edits.keepOutOfPlaylist(inFolder, file(stick, "a03"));
            staged(2, "one taken back");
            waitStaged(edits,
                       edits.removeTracksFromPlaylist(stick.pioneer, stick.engine, q1, stick.tracks({"a05"}), q1Titles),
                       "8: one only taken out");
            staged(2, "one only taken out");
            move(edits, stick, inFolder, {"a03", "a04"});
            staged(4, "moved again");
            // Back in Q1 after it was moved, then added once more where it
            // was moved to: it is in both, so nothing takes it out.
            add(q1, {"a04"});
            add(inFolder, {"a04"});
            staged(3, "added on both sides");
            waitStaged(edits, edits.renamePlaylist(stick.pioneer, stick.engine, fresh, QStringLiteral("Fresher")),
                       "8: rename");
            staged(3, "renamed");
            edits.dropNewPlaylist(QStringLiteral("Fresher"));
            staged(2, "the new playlist taken back");
            waitStaged(edits, edits.deletePlaylist(stick.pioneer, stick.engine, inFolder, inFolderTitles), "8: delete");
            staged(0, "the other deleted");
            save(stick, "8, the steps");
            const Names left{"a01", "a02", "a03", "a04"};
            checkHolds(stick, "Q1", "Q1", left, left, "8, the steps");
        }
    }
    std::cout << "case 8 (a move is taken back whole) OK" << std::endl;

    // 9. At Save a track leaves the one playlist only in the libraries
    //    where it is in the other by then.
    {
        const auto move = [&](PlaylistEditController &edits, const Stick &stick, const Names &names) {
            waitStaged(edits,
                       edits.addTracksToPlaylist(stick.pioneer, stick.engine, inFolder, stick.tracks(names), q1,
                                                 inFolderTitles, q1Titles),
                       "9: move");
        };
        const auto saidOfRemovals = [](const SaveLoopResult &result) {
            QStringList said;
            for (const QString &note : result.notes) {
                if (note.contains(QStringLiteral("taken out of"))) {
                    said << note;
                }
            }
            return said;
        };
        const Names all{"a01", "a02", "a03", "a04", "a05"};
        {
            // Gone from Engine since it was staged: the adds are left alone
            // there, in the two others they are made.
            const Stick stick = makeStick(pdbFixtures, olFixture);
            PlaylistEditController edits;
            move(edits, stick, {"a03", "a04"});
            deletePlaylist(stick, {"F1", "F1A"}, {QStringLiteral("engine")});
            const SaveLoopResult result = saveLoop(stick);
            sessionOf(stick)->discard();
            checkHolds(stick, "Q1", "Q1", {"a01", "a02", "a05"}, all, "9: one library of three");
            checkHolds(stick, "F1/F1A", "F1A", {"b01", "c01", "a03", "a04"}, {}, "9: one library of three");
            const QStringList said = saidOfRemovals(result);
            check(said
                      == QStringList{QStringLiteral(
                          "2 tracks were not taken out of \"Q1\" in Engine DJ, because they were not added to \"F1/F1A\" "
                          "there. To move them, add them to \"F1/F1A\" there first.")},
                  "9: said once: " + said.join(QStringLiteral(" | ")).toStdString());
        }
        {
            // Gone from all of them: left alone whole.
            const Stick stick = makeStick(pdbFixtures, olFixture);
            PlaylistEditController edits;
            move(edits, stick, {"a03"});
            deletePlaylist(stick, {"F1", "F1A"}, everyLibrary);
            const SaveLoopResult result = saveLoop(stick);
            sessionOf(stick)->discard();
            checkHolds(stick, "Q1", "Q1", all, all, "9: no library");
            check(result.leftAloneIds == removed(stick, "Q1", {"a03"}), "9: the removal is left alone");
            const QStringList said = saidOfRemovals(result);
            check(said
                      == QStringList{QStringLiteral(
                          "\"Tone a03\" was not taken out of \"Q1\" in rekordbox, OneLibrary and Engine DJ, because it "
                          "was not added to \"F1/F1A\" there. To move it, add it to \"F1/F1A\" there first.")},
                  "9: and it says so: " + said.join(QStringLiteral(" | ")).toStdString());
        }
        {
            // The same, and the playlist it is in is deleted: nothing is
            // left to move from there.
            const Stick stick = makeStick(pdbFixtures, olFixture);
            PlaylistEditController edits;
            move(edits, stick, {"a03"});
            waitStaged(edits, edits.deletePlaylist(stick.pioneer, stick.engine, q1, q1Titles), "9: the source deleted");
            deletePlaylist(stick, {"F1", "F1A"}, everyLibrary);
            const SaveLoopResult result = saveLoop(stick);
            sessionOf(stick)->discard();
            const QStringList said = saidOfRemovals(result);
            check(said
                      == QStringList{QStringLiteral(
                          "\"Tone a03\" was not taken out of \"Q1\" in rekordbox, OneLibrary and Engine DJ, because it "
                          "was not added to \"F1/F1A\" there.")},
                  "9: no way to move it out of there: " + said.join(QStringLiteral(" | ")).toStdString());
        }
        {
            // Cancelled between the add left alone and the removal, and the
            // removal then saved by itself: the track stays each time.
            const Stick stick = makeStick(pdbFixtures, olFixture);
            PlaylistEditController edits;
            move(edits, stick, {"a03"});
            deletePlaylist(stick, {"F1", "F1A"}, everyLibrary);
            saveLoop(stick, 1);
            checkHolds(stick, "Q1", "Q1", all, all, "9: cancelled");
            sessionOf(stick)->unstage(added(stick, "F1/F1A", {"a03"}).first());
            checkPending(stick, removed(stick, "Q1", {"a03"}), "9: the removal by itself");
            const SaveLoopResult result = saveLoop(stick);
            sessionOf(stick)->discard();
            checkHolds(stick, "Q1", "Q1", all, all, "9: the removal by itself");
            check(result.leftAloneIds == removed(stick, "Q1", {"a03"}), "9: left alone");
        }
        {
            // In it already: there is nothing to add, and it is moved.
            const Stick stick = makeStick(pdbFixtures, olFixture);
            PlaylistEditController edits;
            for (const bool first : {true, false}) {
                waitStaged(edits,
                           edits.addTracksToPlaylist(stick.pioneer, stick.engine, inFolder, stick.tracks({"a03"}),
                                                     first ? QString() : q1, inFolderTitles,
                                                     first ? QStringList() : q1Titles),
                           "9: in it already");
                check(saidOfRemovals(saveLoop(stick)).isEmpty(), "9: nothing to say");
                sessionOf(stick)->discard();
            }
            const Names left{"a01", "a02", "a04", "a05"};
            const Names in{"b01", "c01", "a03"};
            checkHolds(stick, "Q1", "Q1", left, left, "9: in it already");
            checkHolds(stick, "F1/F1A", "F1A", in, in, "9: in it already");
        }
        // Cancelled while one of them was added again since: the move begun
        // is finished, the other not begun.
        for (const int after : {1, 2}) {
            const std::string what = "9: cancelled after " + std::to_string(after);
            const Stick stick = makeStick(pdbFixtures, olFixture);
            PlaylistEditController edits;
            move(edits, stick, {"a03", "a04"});
            waitStaged(edits,
                       edits.addTracksToPlaylist(stick.pioneer, stick.engine, inFolder, stick.tracks({"a03"}), {},
                                                 inFolderTitles),
                       what + ": add again");
            const SaveLoopResult result = saveLoop(stick, after);
            sessionOf(stick)->discard();
            check(result.appliedIds == added(stick, "F1/F1A", {"a04"}) + removed(stick, "Q1", {"a04"}),
                  what + ": landed is " + result.appliedIds.join(QStringLiteral(", ")).toStdString());
            const Names left{"a01", "a02", "a03", "a05"};
            const Names in{"b01", "c01", "a04"};
            checkHolds(stick, "Q1", "Q1", left, left, what);
            checkHolds(stick, "F1/F1A", "F1A", in, in, what);
        }
    }
    std::cout << "case 9 (at Save, out only where it is in) OK" << std::endl;

    // 10. The playlist a track was moved out of is deleted, and the move
    //     staged again after: the delete stays behind it. Through a crash
    //     too, where the kept edits are staged in that order.
    for (const bool crash : {false, true}) {
        for (const std::string route : {"the new playlist renamed", "added again", "renamed, deleted, added again"}) {
            const std::string what = "10, " + route + (crash ? ", kept over a crash" : "");
            const Stick stick = makeStick(pdbFixtures, olFixture);
            const QString into = route == "the new playlist renamed" ? QStringLiteral("Fresh") : inFolder;
            const QStringList intoTitles = into == inFolder ? inFolderTitles : QStringList{into};
            const QString source = route == "renamed, deleted, added again" ? QStringLiteral("Q2") : q1;
            QStringList order;
            {
                PlaylistEditController edits;
                if (into != inFolder) {
                    waitStaged(edits, edits.createPlaylist(stick.pioneer, stick.engine, into), what + ": create");
                }
                waitStaged(edits,
                           edits.addTracksToPlaylist(stick.pioneer, stick.engine, into, stick.tracks({"a03"}), q1,
                                                     intoTitles, q1Titles),
                           what + ": move");
                if (source != q1) {
                    waitStaged(edits, edits.renamePlaylist(stick.pioneer, stick.engine, q1, source, q1Titles),
                               what + ": rename the source");
                    order << RenamePlaylistChange::idFor("Q1");
                }
                waitStaged(edits, edits.deletePlaylist(stick.pioneer, stick.engine, source, {source}), what + ": delete");
                order << DeletePlaylistChange::idFor(source.toStdString());
                if (into != inFolder) {
                    waitStaged(edits,
                               edits.renamePlaylist(stick.pioneer, stick.engine, into, QStringLiteral("Fresher")),
                               what + ": rename");
                    order = QStringList{CreatePlaylistChange::idFor("Fresher")} + added(stick, "Fresher", {"a03"})
                        + removed(stick, "Q1", {"a03"}) + order;
                } else {
                    waitStaged(edits,
                               edits.addToPlaylist(stick.pioneer, stick.engine, into,
                                                   QString::fromStdString(stick.file("a03")), QStringLiteral("Tone a03"),
                                                   0, {}, intoTitles),
                               what + ": add again");
                    order = added(stick, "F1/F1A", {"a03"}) + removed(stick, "Q1", {"a03"}) + order;
                }
                checkPending(stick, order, what + ": the delete last");
            }
            PlaylistEditController edits;
            if (crash) {
                sessionOf(stick)->discard();
                QSignalSpy kept(&edits, &PlaylistEditController::leftOverEditsKept);
                check(edits.keepLeftOverEdits(stick.pioneer, stick.engine), what + ": kept again");
                check(QTest::qWaitFor([&]() { return kept.count() > 0; }, 120000), what + ": it ends");
                check(kept.first().at(2).toStringList().isEmpty(),
                      what + ": none refused: " + edits.errorMessage().toStdString());
                checkPending(stick, order, what + ": the move whole, and the delete behind it");
            }
            saveLoop(stick);
            sessionOf(stick)->discard();
            std::string why;
            const Held held = onStick(stick, why);
            check(why.empty(), what + ": " + why);
            const Held wanted = into == inFolder ? Held{{inFolder, {"a03"}}}
                                                 : Held{{inFolder, {}}, {QStringLiteral("Fresher"), {"a03"}}};
            check(held == wanted, what + ": the stick holds " + spoken(held));
        }
    }
    // A rename that goes behind takes both halves of the next move along:
    // cancelled anywhere, the save lands whole moves only.
    for (int after = 1; after <= 5; ++after) {
        const std::string what = "10: a rename between two moves, cancelled after " + std::to_string(after);
        const Stick stick = makeStick(pdbFixtures, olFixture);
        const QString other = QStringLiteral("Other");
        const QString later = QStringLiteral("Q2");
        PlaylistEditController edits;
        waitStaged(edits, edits.createPlaylist(stick.pioneer, stick.engine, other), what + ": create");
        waitStaged(edits,
                   edits.addTracksToPlaylist(stick.pioneer, stick.engine, inFolder, stick.tracks({"a03"}), q1,
                                             inFolderTitles, q1Titles),
                   what + ": move");
        waitStaged(edits, edits.renamePlaylist(stick.pioneer, stick.engine, q1, later, q1Titles), what + ": rename");
        waitStaged(edits,
                   edits.addTracksToPlaylist(stick.pioneer, stick.engine, other, stick.tracks({"a04"}), later, {other},
                                             {later}),
                   what + ": the next move");
        waitStaged(edits,
                   edits.addTracksToPlaylist(stick.pioneer, stick.engine, inFolder, stick.tracks({"a03"}), {},
                                             inFolderTitles),
                   what + ": the first again");
        checkPending(stick,
                     QStringList{CreatePlaylistChange::idFor("Other")} + added(stick, "F1/F1A", {"a03"})
                         + removed(stick, "Q1", {"a03"}) + QStringList{RenamePlaylistChange::idFor("Q1")}
                         + added(stick, "Other", {"a04"}) + removed(stick, "Q2", {"a04"}),
                     what + ": staged");
        const SaveLoopResult result = saveLoop(stick, after);
        std::string why;
        const Held wanted = afterSave(stick, why, &result.appliedIds);
        const Held held = onStick(stick, why);
        sessionOf(stick)->discard();
        check(why.empty(), what + ": " + why);
        check(held == wanted, what + ": the stick holds " + spoken(held) + ", and it was to be " + spoken(wanted));
    }
    // The new playlist's name reads as if it were inside the one renamed.
    for (const QString &named : {QStringLiteral("Q1/2"), QStringLiteral("Old/2")}) {
        const std::string what = "10: named " + named.toStdString();
        const Stick stick = makeStick(pdbFixtures, olFixture);
        const QString fresh = QStringLiteral("Fresh");
        PlaylistEditController edits;
        waitStaged(edits, edits.createPlaylist(stick.pioneer, stick.engine, fresh), what + ": create");
        waitStaged(edits,
                   edits.addTracksToPlaylist(stick.pioneer, stick.engine, fresh, stick.tracks({"a03"}), q1, {fresh}, q1Titles),
                   what + ": move");
        waitStaged(edits, edits.renamePlaylist(stick.pioneer, stick.engine, q1, QStringLiteral("Old"), q1Titles),
                   what + ": rename the source");
        waitStaged(edits, edits.renamePlaylist(stick.pioneer, stick.engine, fresh, named), what + ": rename the new one");
        checkPending(stick,
                     QStringList{CreatePlaylistChange::idFor(named.toStdString())} + added(stick, named.toStdString(), {"a03"})
                         + removed(stick, "Q1", {"a03"}) + QStringList{RenamePlaylistChange::idFor("Q1")},
                     what + ": staged");
        saveLoop(stick);
        sessionOf(stick)->discard();
        std::string why;
        const Held held = onStick(stick, why);
        check(why.empty(), what + ": " + why);
        check(held == Held{{inFolder, {}}, {QStringLiteral("Old"), {"a01", "a02", "a04", "a05"}}, {named, {"a03"}}},
              what + ": the stick holds " + spoken(held));
    }
    std::cout << "case 10 (a playlist's delete stays behind its edits) OK" << std::endl;

    // 11. A save cancelled after the add was left alone: the removal does
    //     not wait on by itself, and the page is told.
    {
        const Stick stick = makeStick(pdbFixtures, olFixture);
        PlaylistEditController edits;
        waitStaged(edits,
                   edits.addTracksToPlaylist(stick.pioneer, stick.engine, inFolder, stick.tracks({"a03"}), q1,
                                             inFolderTitles, q1Titles),
                   "11: move");
        LibraryEditSession *session = sessionOf(stick);
        check(session->stage(std::make_unique<AddLeftAlone>(stick.pioneer, stick.engine, "F1/F1A", stick.file("a03"),
                                                            QStringLiteral("Tone a03"), everyLibrary)),
              "11: the add in its place");
        checkPending(stick, added(stick, "F1/F1A", {"a03"}) + removed(stick, "Q1", {"a03"}), "11: staged");
        QSignalSpy told(&edits, &PlaylistEditController::movesTakenBack);
        QSignalSpy finished(session, &LibraryEditSession::saveFinished);
        setChangeAppliedHookForTesting([](const QString &, SaveContext &ctx) {
            application::CancellationToken press = ctx.cancel();
            press.cancel();
        });
        session->save();
        check(QTest::qWaitFor([&]() { return finished.count() > 0; }, 120000), "11: the save ends");
        setChangeAppliedHookForTesting({});
        const QString error = finished.first().at(0).toMap().value(QStringLiteral("error")).toString();
        check(error.isEmpty(), "11: " + error.toStdString());
        checkPending(stick, {}, "11: nothing waits");
        check(told.count() == 1
                  && told.first().at(0).toString()
                         == QStringLiteral("\"Tone a03\" stays in \"Q1\": the save was cancelled before it was taken out. "
                                           "Move it again if it should go."),
              "11: and it is said");
        const Names all{"a01", "a02", "a03", "a04", "a05"};
        checkHolds(stick, "Q1", "Q1", all, all, "11");
    }
    std::cout << "case 11 (a save cancelled between the halves) OK" << std::endl;

    // 12. Steps drawn at random, the same each run. A red run names its
    //     seeds; SEABASS_BATCH_SEEDS=3,17 runs those alone, with the same
    //     save. Only the time limit may end it before the last seed, and
    //     the test's last line says so.
    std::string seedsRun;
    {
        constexpr qint64 LimitMs = 120000;
        std::vector<unsigned> seeds;
        const QStringList asked =
            qEnvironmentVariable("SEABASS_BATCH_SEEDS").split(QLatin1Char(','), Qt::SkipEmptyParts);
        for (const QString &seed : asked) {
            bool number = false;
            seeds.push_back(seed.toUInt(&number));
            check(number, "12: SEABASS_BATCH_SEEDS is numbers with a comma between them");
        }
        for (unsigned seed = 1; asked.isEmpty() && seed <= 60; ++seed) {
            seeds.push_back(seed);
        }
        QElapsedTimer clock;
        clock.start();
        QStringList failing;
        std::size_t ran = 0;
        std::optional<Stick> stick;
        for (const unsigned seed : seeds) {
            // At least a third of them, however slow the machine is.
            if (asked.isEmpty() && ran >= seeds.size() / 3 && clock.elapsed() > LimitMs) {
                break;
            }
            const bool saved = !asked.isEmpty() || seed % 3 == 0;
            if (!stick || saved) {
                stick = makeStick(pdbFixtures, olFixture);
            }
            const std::string wrong = randomSteps(*stick, seed, 14, saved);
            ++ran;
            if (!wrong.empty()) {
                failing << QString::number(seed);
                std::cerr << "12: seed " << seed << ": " << wrong << std::endl;
            }
            if (saved || !wrong.empty()) {
                stick.reset();
            }
        }
        const bool outOfTime = clock.elapsed() > LimitMs;
        seedsRun = "case 12 ran " + std::to_string(ran) + " of " + std::to_string(seeds.size()) + " seeds in "
            + std::to_string(clock.elapsed()) + " ms";
        if (ran < seeds.size()) {
            seedsRun += ", stopped by its time limit";
        }
        std::cout << seedsRun << std::endl;
        check(ran == seeds.size() || outOfTime, "12: it stopped early, and not for the time it took");
        check(failing.isEmpty(),
              "12: failing seeds, to run again: SEABASS_BATCH_SEEDS=" + failing.join(QLatin1Char(',')).toStdString());
    }
    std::cout << "case 12 (steps at random) OK" << std::endl;

    // 13. A large batch staged again does not hold up the window. The best
    //     of three each, taken in turns; four times the tracks take about
    //     four times as long, and sixteen times where each looks at all the
    //     others. Under a second nobody waits, and a busy machine alone can
    //     make up such a factor.
    {
        const auto measure = [](const std::string &what, const Stick &fewOn, const Stick &manyOn,
                                double (*took)(const Stick &, int), int manyTracks = 2000, int runs = 3) {
            double few = took(fewOn, 500);
            double many = took(manyOn, manyTracks);
            for (int run = 1; run < runs; ++run) {
                few = std::min(few, took(fewOn, 500));
                many = std::min(many, took(manyOn, manyTracks));
            }
            const std::string count = std::to_string(manyTracks);
            std::cout << "case 13: " << what << ": 500 in " << few << " ms, " << count << " in " << many << " ms" << std::endl;
            check(many < 10000, "13: " + what + ": " + count + " took more than 10 s");
            check(many < 1000 || many < 2 * manyTracks / 500 * few,
                  "13: " + what + ": it grows faster than the number of tracks");
        };
        const Stick stick = makeStick(pdbFixtures, olFixture);
        measure("moves staged again", stick, stick, removalsStagedAgain);
        // What the person waits for, the look at the stick with it.
        measure("a new playlist renamed", makeLargeStick(500), makeLargeStick(2000), newPlaylistRenamed);
        // Several taken back at once.
        const Stick few = makeLargeStick(500);
        const Stick many = makeLargeStick(1500);
        measure("moves put back", few, many, putBackInSource, 1500);
        measure("moves kept out of the new playlist", few, many, keptOutOfTarget, 1500);
        // Once each: every move before it is a look at the stick.
        measure("places kept", few, many, placesKept, 1500, 1);
    }
    std::cout << "case 13 (a large batch staged again) OK" << std::endl;

    const Names allOfQ1{"a01", "a02", "a03", "a04", "a05"};
    // 14. Several deleted from the stick: asked once with all of it, one
    //     delete staged for each, any of them kept, the rest saved.
    {
        const Stick stick = makeStick(pdbFixtures, olFixture);
        PlaylistEditController edits;
        const QVariantMap plan = planOf(stick, edits, stick.tracks({"a02", "b01", "a04"}), "14");
        check(titlesIn(plan, QStringLiteral("tracks")) == "Tone a02; Tone b01; Tone a04",
              "14: these go: " + titlesIn(plan, QStringLiteral("tracks")));
        check(plan.value(QStringLiteral("leftOut")).toList().isEmpty() && plan.value(QStringLiteral("doubles")).toInt() == 0
                  && plan.value(QStringLiteral("twins")).toInt() == 0,
              "14: none left out");
        check(plan.value(QStringLiteral("libraries")).toStringList()
                  == QStringList({QStringLiteral("DeviceLibrary"), QStringLiteral("OneLibrary"), QStringLiteral("Engine DJ")}),
              "14: out of " + plan.value(QStringLiteral("libraries")).toStringList().join(QLatin1Char(' ')).toStdString());
        check(plan.value(QStringLiteral("playlists")).toStringList() == QStringList({q1, inFolder}),
              "14: each playlist once: " + plan.value(QStringLiteral("playlists")).toStringList().join(QLatin1Char(' ')).toStdString());

        const QVariantList going = plan.value(QStringLiteral("tracks")).toList();
        QSignalSpy changed(&edits, &PlaylistEditController::pendingChanged);
        const int looks = edits.lookupsStarted();
        waitStaged(edits, edits.deleteTracks(stick.pioneer, stick.engine, going), "14: delete");
        check(edits.lookupsStarted() == looks + 1 && changed.count() == 1, "14: one look, and the page is told once");
        checkPending(stick, deleted(stick, {"a02", "b01", "a04"}), "14: one for each");
        for (const char *name : {"a02", "b01", "a04"}) {
            check(edits.isTrackChosenForDelete(QString::fromStdString(stick.file(name))), std::string("14: chosen: ") + name);
        }
        check(!edits.isTrackChosenForDelete(QString::fromStdString(stick.file("a01"))), "14: no other");
        edits.keepTracks(stick.tracks({"a02", "b01", "a01"}));
        check(changed.count() == 2, "14: kept, and the page is told once");
        checkPending(stick, deleted(stick, {"a04"}), "14: two kept");
        waitStaged(edits, edits.deleteTracks(stick.pioneer, stick.engine, {going.at(1)}), "14: one of them again");
        checkPending(stick, deleted(stick, {"a04", "b01"}), "14: two go");
        save(stick, "14");
        checkHolds(stick, "Q1", "Q1", {"a01", "a02", "a03", "a05"}, {"a01", "a02", "a03", "a05"}, "14");
        checkHolds(stick, inFolder.toStdString(), "F1A", {"c01"}, {"c01"}, "14");
        for (const char *name : {"a01", "a02", "a03", "a05", "c01"}) {
            check(listedIn(stick, name) == everyLibrary, std::string("14: stays in every library: ") + name);
        }
        check(listedIn(stick, "a04").isEmpty() && listedIn(stick, "b01").isEmpty(), "14: out of every library");
    }
    std::cout << "case 14 (several deleted from the stick) OK" << std::endl;

    // 15. What cannot go is left out of the question, said why; asked for
    //     all the same, none is staged.
    {
        const Stick stick = makeStick(pdbFixtures, olFixture);
        PlaylistEditController edits;
        const QString leftOut = QStringLiteral("leftOut");
        const QString tracks = QStringLiteral("tracks");
        QVariantMap plan = planOf(stick, edits, stick.tracks({"gone", "a01"}), "15");
        check(titlesIn(plan, tracks) == "Tone a01"
                  && titlesIn(plan, leftOut) == "Tone gone: no library on the stick lists it",
              "15: one is left out: " + titlesIn(plan, leftOut));
        check(edits.deleteTracks(stick.pioneer, stick.engine, stick.tracks({"a01", "gone"})), "15: asked for with it");
        wait(edits, "15");
        checkPending(stick, {}, "15: none is staged");
        check(edits.errorMessage().contains(QStringLiteral("no library on the stick lists it"))
                  && edits.errorMessage().contains(QStringLiteral("So none of the 2 tracks is deleted.")),
              "15: said: " + edits.errorMessage().toStdString());

        // One the stick may have another file of, by what a Mac answers.
        const fs::path doubted = pathFromUtf8(stick.file("a02")).filename();
        makeFile(stick.file("a02"));
        infrastructure::doubtAboutNameForTesting = [doubted](const fs::path &asked) {
            return asked.filename() == doubted ? infrastructure::nameTroubleCode(infrastructure::NameTrouble::Twins)
                                               : std::error_code();
        };
        plan = planOf(stick, edits, stick.tracks({"a01", "a02", "a03"}), "15, a doubt");
        check(titlesIn(plan, tracks) == "Tone a01; Tone a03"
                  && titlesIn(plan, leftOut) == "Tone a02: the stick may have another file of almost the same name",
              "15: the one in doubt is left out: " + titlesIn(plan, leftOut));
        check(edits.deleteTracks(stick.pioneer, stick.engine, stick.tracks({"a01", "a02", "a03"})), "15: asked for with it");
        wait(edits, "15, a doubt");
        checkPending(stick, {}, "15: in doubt, none is staged");
        QSignalSpy planned(&edits, &PlaylistEditController::deleteTracksPlanned);
        check(edits.planDeleteTracks(stick.pioneer, stick.engine, stick.tracks({"a02", "gone"})), "15: none can go");
        wait(edits, "15, none");
        check(planned.isEmpty() && edits.errorMessage().contains(QStringLiteral("So none of the 2 tracks is deleted.")),
              "15: nothing to ask: " + edits.errorMessage().toStdString());
        infrastructure::doubtAboutNameForTesting = nullptr;

        // Chosen already.
        waitStaged(edits, edits.deleteTracks(stick.pioneer, stick.engine, stick.tracks({"a01"})), "15: one");
        plan = planOf(stick, edits, stick.tracks({"a01", "a02"}), "15, one chosen");
        check(titlesIn(plan, tracks) == "Tone a02" && titlesIn(plan, leftOut) == "Tone a01: to be deleted already",
              "15: chosen already: " + titlesIn(plan, leftOut));
        check(!edits.deleteTracks(stick.pioneer, stick.engine, stick.tracks({"a01", "a02"}))
                  && edits.errorMessage().contains(QStringLiteral("So none of the 2 tracks is deleted.")),
              "15: refused: " + edits.errorMessage().toStdString());
        checkPending(stick, deleted(stick, {"a01"}), "15: only the first");
        save(stick, "15");
        checkHolds(stick, "Q1", "Q1", {"a02", "a03", "a04", "a05"}, {"a02", "a03", "a04", "a05"}, "15");
    }
    std::cout << "case 15 (what cannot be deleted is left out, or none is) OK" << std::endl;

    // 16. Tracks staged to be moved and to be added: the question names the
    //     playlists of the batch, and they are gone after it all the same.
    {
        const Stick stick = makeStick(pdbFixtures, olFixture);
        PlaylistEditController edits;
        waitStaged(edits,
                   edits.addTracksToPlaylist(stick.pioneer, stick.engine, inFolder, stick.tracks({"a03", "a04"}), q1,
                                             inFolderTitles, q1Titles),
                   "16: move");
        const QVariantMap moved = planOf(stick, edits, stick.tracks({"a03", "a04"}), "16");
        check(moved.value(QStringLiteral("playlists")).toStringList() == QStringList{inFolder},
              "16: where they move to: " + moved.value(QStringLiteral("playlists")).toStringList().join(QLatin1Char(' ')).toStdString());
        waitStaged(edits, edits.deleteTracks(stick.pioneer, stick.engine, moved.value(QStringLiteral("tracks")).toList()),
                   "16: delete");
        checkPending(stick,
                     added(stick, "F1/F1A", {"a03", "a04"}) + removed(stick, "Q1", {"a03", "a04"})
                         + deleted(stick, {"a03", "a04"}),
                     "16: staged beside the move");
        save(stick, "16");
        checkHolds(stick, "Q1", "Q1", {"a01", "a02", "a05"}, {"a01", "a02", "a05"}, "16");
        checkHolds(stick, inFolder.toStdString(), "F1A", {"b01", "c01"}, {"b01", "c01"}, "16");
        check(listedIn(stick, "a03").isEmpty() && listedIn(stick, "a04").isEmpty(), "16: out of every library");
    }
    std::cout << "case 16 (deleted while staged to be moved) OK" << std::endl;

    // 17. The same song under two paths: only the file chosen goes. The
    //     same file chosen twice goes once.
    {
        const Stick stick = makeStick(pdbFixtures, olFixture);
        const auto plant = [&](const std::string &relative) {
            auto db = djinterop::engine::load_database(stick.engine.toStdString());
            djinterop::track_snapshot s;
            s.relative_path = "../Contents/" + relative;
            s.title = "The Same Song";
            auto track = db.create_track(s);
            db.root_playlist_by_name("Q1")->add_track_back(track);
            return track.id();
        };
        const std::int64_t first = plant("Album/song.mp3");
        const std::int64_t second = plant("Best Of/song.mp3");
        makeFile(pathToUtf8(stick.root / "Contents" / "Album" / "song.mp3"));
        makeFile(pathToUtf8(stick.root / "Contents" / "Best Of" / "song.mp3"));
        const auto row = [&](const std::string &relative) {
            return QVariantMap{{QStringLiteral("filePath"), QString::fromStdString(pathToUtf8(stick.root / "Contents" / relative))},
                               {QStringLiteral("title"), QStringLiteral("The Same Song")}};
        };
        const auto left = [&](std::int64_t id) {
            return rowsInEngine(stick, "SELECT count(*) FROM Track WHERE id = " + std::to_string(id)) == "1\n"
                && rowsInEngine(stick, "SELECT count(*) FROM PlaylistEntity WHERE trackId = " + std::to_string(id)) == "1\n";
        };
        check(left(first) && left(second), "17: both are there");
        PlaylistEditController edits;
        const QVariantMap plan =
            planOf(stick, edits, {row("Album/song.mp3"), row("Album/SONG.mp3"), stick.tracks({"a01"}).front()}, "17");
        check(titlesIn(plan, QStringLiteral("tracks")) == "The Same Song; Tone a01"
                  && plan.value(QStringLiteral("doubles")).toInt() == 1,
              "17: one file, counted once: " + titlesIn(plan, QStringLiteral("tracks")));
        waitStaged(edits, edits.deleteTracks(stick.pioneer, stick.engine, plan.value(QStringLiteral("tracks")).toList()),
                   "17: delete");
        check(sessionOf(stick)->pendingCount() == 2, "17: two staged");
        save(stick, "17");
        check(!left(first), "17: the one chosen is gone");
        check(left(second), "17: the other path of the song stays, in its playlist");
        check(listedIn(stick, "a01").isEmpty(), "17: and a01 is gone");
        checkHolds(stick, "Q1", "Q1", {"a02", "a03", "a04", "a05"}, {"a02", "a03", "a04", "a05"}, "17");
    }
    std::cout << "case 17 (the same song under two paths) OK" << std::endl;

    // 18. Kept over a crash: one look for all of them, and one that is gone
    //     by then is refused by itself.
    for (const bool gone : {false, true}) {
        const std::string what = gone ? "18, one gone since" : "18";
        const Stick stick = makeStick(pdbFixtures, olFixture);
        {
            PlaylistEditController edits;
            waitStaged(edits, edits.deleteTracks(stick.pioneer, stick.engine, stick.tracks({"a01", "b01", "a05"})),
                       what + ": delete");
        }
        sessionOf(stick)->discard();
        if (gone) {
            const TrackDeletePlan plan =
                planTrackDelete(stick.pioneer, stick.engine, QString::fromStdString(stick.file("b01")));
            const application::CancellationToken token;
            SaveContext ctx(token, application::NullProgressReporter::instance(), nullptr, {}, stick.engine);
            const std::shared_ptr<PendingChange> change =
                DeleteTracksChange::forTrack(stick.pioneer, stick.engine, plan.entry, plan.playlists);
            const SaveLoopResult result = runSaveLoop({change}, ctx);
            check(result.error.isEmpty() && listedIn(stick, "b01").isEmpty(), what + ": b01 is gone");
        }
        PlaylistEditController edits;
        QSignalSpy kept(&edits, &PlaylistEditController::leftOverEditsKept);
        check(edits.keepLeftOverEdits(stick.pioneer, stick.engine), what + ": kept again");
        check(QTest::qWaitFor([&]() { return kept.count() > 0; }, 120000), what + ": it ends");
        check(edits.lookupsStarted() == 1, what + ": one look for three deletes");
        check(kept.first().at(0).toInt() == (gone ? 2 : 3) && kept.first().at(2).toStringList().size() == (gone ? 1 : 0),
              what + ": how many are kept");
        checkPending(stick, deleted(stick, gone ? Names{"a01", "a05"} : Names{"a01", "b01", "a05"}), what + ": staged");
        sessionOf(stick)->discard();
    }
    std::cout << "case 18 (deletes kept over a crash) OK" << std::endl;

    // 19. A save cancelled once the first is deleted: they are one write of
    //     each library, so all three are gone and none waits.
    {
        const Stick stick = makeStick(pdbFixtures, olFixture);
        PlaylistEditController edits;
        waitStaged(edits, edits.deleteTracks(stick.pioneer, stick.engine, stick.tracks({"a01", "a03", "a05"})), "19: delete");
        LibraryEditSession *session = sessionOf(stick);
        QSignalSpy finished(session, &LibraryEditSession::saveFinished);
        setChangeAppliedHookForTesting([](const QString &, SaveContext &ctx) {
            application::CancellationToken press = ctx.cancel();
            press.cancel();
        });
        session->save();
        check(QTest::qWaitFor([&]() { return finished.count() > 0; }, 120000), "19: the save ends");
        setChangeAppliedHookForTesting({});
        const QString error = finished.first().at(0).toMap().value(QStringLiteral("error")).toString();
        check(error.isEmpty(), "19: " + error.toStdString());
        checkPending(stick, {}, "19: nothing waits");
        for (const char *name : {"a01", "a03", "a05"}) {
            check(listedIn(stick, name).isEmpty(), std::string("19: out of every library: ") + name);
        }
        checkHolds(stick, "Q1", "Q1", {"a02", "a04"}, {"a02", "a04"}, "19");
    }
    std::cout << "case 19 (a save cancelled between deletes) OK" << std::endl;

    // 20. 500 tracks: the question, and then the staging, take one read of
    //     the libraries and no more than two seconds beside it.
    {
        const Stick stick = makeLargeStick(2000);
        auto *registry = EditSessionRegistry::instance();
        LibraryEditSession *session = registry->sessionFor(registry->libraryIdForPath(stick.engine));
        PlaylistEditController edits;
        const auto cold = [&]() {
            LibraryCatalogCache::instance().invalidateEveryCatalogOn(pathToUtf8(stick.root));
        };
        const auto timed = [&](const std::function<bool()> &ask, const std::string &what) {
            QElapsedTimer clock;
            clock.start();
            waitStaged(edits, ask(), what);
            return clock.elapsed();
        };
        const QVariantList tracks = largeTracks(stick, 500);
        QSignalSpy planned(&edits, &PlaylistEditController::deleteTracksPlanned);
        cold();
        const qint64 one = timed([&]() { return edits.planDeleteTracks({}, stick.engine, {tracks.front()}); }, "20: one");
        cold();
        const qint64 asking = timed([&]() { return edits.planDeleteTracks({}, stick.engine, tracks); }, "20: 500 asked");
        check(planned.count() == 2, "20: two questions");
        const QVariantList going = planned.last().at(0).toMap().value(QStringLiteral("tracks")).toList();
        check(going.size() == 500, "20: all of them can go");
        cold();
        const qint64 staging = timed([&]() { return edits.deleteTracks({}, stick.engine, going); }, "20: 500 staged");
        check(session->pendingCount() == 500, "20: all of them staged");
        QElapsedTimer clock;
        clock.start();
        edits.keepTracks(tracks.mid(100));
        const qint64 keeping = clock.elapsed();
        check(session->pendingCount() == 100, "20: 400 kept");
        std::cout << "case 20: the question for 1 in " << one << " ms, for 500 in " << asking << " ms, staged in " << staging
                  << " ms, 400 kept in " << keeping << " ms" << std::endl;
        check(asking < one + 2000, "20: the question takes more than two seconds beside the read");
        check(staging < one + 2000, "20: the staging takes more than two seconds beside the read");
        check(keeping < 2000, "20: keeping 400 takes more than two seconds");
        // How long Save takes for 100 is printed, for whoever reads this.
        clock.start();
        {
            const application::CancellationToken token;
            SaveContext ctx(token, application::NullProgressReporter::instance(), nullptr, {}, stick.engine);
            const SaveLoopResult result = runSaveLoop(session->pendingChanges(), ctx);
            check(result.error.isEmpty() && result.skippedIds.isEmpty(), "20: the save: " + result.error.toStdString());
        }
        session->discard();
        std::cout << "case 20: 100 of 2000 tracks deleted at Save in " << clock.elapsed() << " ms" << std::endl;
        check(rowsInEngine(stick, "SELECT count(*) FROM Track") == "1900\n", "20: 100 are gone, no other");
    }
    std::cout << "case 20 (500 tracks) OK" << std::endl;

    // 21. One genre for 500 selected tracks: asked, staged and taken back
    //     without holding the window up.
    {
        const Stick stick = makeLargeStick(2000);
        LibraryEditSession *session = largeSessionOf(stick);
        TrackEditController edits;
        edits.readIndex({}, stick.engine);
        const QVariantList tracks = largeTracks(stick, 500);
        QStringList files;
        for (const QVariant &track : tracks) {
            files << track.toMap().value(QStringLiteral("filePath")).toString();
        }
        const QString genre = QStringLiteral("Tone");
        check(QTest::qWaitFor([&]() { return edits.genreBatchPlan(files, genre).value(QStringLiteral("known")).toBool(); }, 60000),
              "21: the stick is read");
        QElapsedTimer clock;
        clock.start();
        const QVariantMap plan = edits.genreBatchPlan(files, genre);
        const qint64 asking = clock.restart();
        check(plan.value(QStringLiteral("change")).toInt() == 500, "21: all of them change: "
              + plan.value(QStringLiteral("summary")).toString().toStdString());
        const int count = edits.setGenreForTracks({}, stick.engine, tracks, genre, QStringLiteral("track:"));
        const qint64 staging = clock.restart();
        check(count == 500 && session->pendingCount() == 500, "21: all of them are staged");
        check(edits.unstageTrackGenres(files), "21: taken back");
        const qint64 back = clock.elapsed();
        check(session->pendingCount() == 0, "21: none is left");
        std::cout << "case 21: 500 genres asked in " << asking << " ms, staged in " << staging << " ms, taken back in " << back
                  << " ms" << std::endl;
        check(asking < 1000 && staging < 2000 && back < 2000, "21: it takes too long");
    }
    std::cout << "case 21 (the genre of 500 tracks) OK" << std::endl;

    // 22. Several moved within their playlist: one look, one step, in this
    //     order; the same after a crash; and saved in every library.
    for (const bool crash : {false, true}) {
        const std::string what = crash ? "22, after a crash" : "22";
        const Stick stick = makeStick(pdbFixtures, olFixture);
        const auto moves = [&](const std::vector<std::pair<std::string, int>> &places) {
            QVariantList list;
            for (const auto &[name, place] : places) {
                list << QVariantMap{{QStringLiteral("filePath"), QString::fromStdString(stick.file(name))},
                                    {QStringLiteral("title"), QString::fromStdString("Tone " + name)},
                                    {QStringLiteral("toIndex"), place}};
            }
            return list;
        };
        const auto id = [&](const std::string &name) { return MoveInPlaylistChange::idFor("Q1", stick.file(name)); };
        const QString list = QStringLiteral("Q1");
        auto edits = std::make_unique<PlaylistEditController>();
        waitStaged(*edits, edits->moveTracksInPlaylist(stick.pioneer, stick.engine, list, moves({{"a01", 4}, {"a02", 4}}), {list}),
                   what + ": to the end");
        checkPending(stick, {id("a01"), id("a02")}, what + ": both");
        // Again: a05 and a01 to the top, a02 is said to need no move. Its
        // own from before goes, a01's is replaced.
        QSignalSpy told(edits.get(), &PlaylistEditController::pendingChanged);
        waitStaged(*edits,
                   edits->moveTracksInPlaylist(stick.pioneer, stick.engine, list,
                                               moves({{"a05", 0}, {"a03", 1}, {"a01", 2}, {"a02", -1}}), {list}),
                   what + ": to the top");
        const QStringList wanted{id("a05"), id("a03"), id("a01")};
        checkPending(stick, wanted, what + ": staged again");
        check(told.count() == 1 && edits->lookupsStarted() == 2, what + ": one look and told once each time");
        check(edits->pendingMoves().value(list).toList().size() == 3, what + ": shown so");
        if (crash) {
            edits.reset();
            sessionOf(stick)->discard();
            edits = std::make_unique<PlaylistEditController>();
            QSignalSpy kept(edits.get(), &PlaylistEditController::leftOverEditsKept);
            check(edits->keepLeftOverEdits(stick.pioneer, stick.engine), what + ": kept again");
            check(QTest::qWaitFor([&]() { return kept.count() > 0; }, 120000), what + ": it ends");
            check(kept.first().at(0).toInt() == 3 && edits->lookupsStarted() == 1, what + ": one look for all");
            checkPending(stick, wanted, what + ": in the same order");
        }
        save(stick, what);
        const Names order{"a05", "a03", "a01", "a02", "a04"};
        checkHolds(stick, "Q1", "Q1", order, order, what);
    }
    // One of them goes with its file: none is moved, and it says which.
    {
        const Stick stick = makeStick(pdbFixtures, olFixture);
        PlaylistEditController edits;
        waitStaged(edits, edits.deleteTracks(stick.pioneer, stick.engine, stick.tracks({"a03"})), "22: a delete");
        const QStringList before = sessionOf(stick)->pendingIds();
        QVariantList tracks = stick.tracks({"a01", "a03"});
        for (QVariant &track : tracks) {
            QVariantMap move = track.toMap();
            move.insert(QStringLiteral("toIndex"), 4);
            track = move;
        }
        check(!edits.moveTracksInPlaylist(stick.pioneer, stick.engine, QStringLiteral("Q1"), tracks, {QStringLiteral("Q1")}),
              "22: refused");
        check(edits.errorMessage().contains(QStringLiteral("Tone a03"))
                  && edits.errorMessage().endsWith(QStringLiteral("So none of the 2 tracks is moved.")),
              "22: it says so: " + edits.errorMessage().toStdString());
        checkPending(stick, before, "22: nothing more is staged");
        sessionOf(stick)->discard();
    }
    // 100 of 1000: staged at once. How long Save takes is printed, for
    // whoever reads this: each move writes the playlist.
    {
        const Stick stick = makeLargeStick(1000);
        PlaylistEditController edits;
        QVariantList tracks = largeTracks(stick, 200).mid(100);
        for (QVariant &track : tracks) {
            QVariantMap move = track.toMap();
            move.insert(QStringLiteral("toIndex"), 999);
            track = move;
        }
        QElapsedTimer clock;
        clock.start();
        waitStaged(edits, edits.moveTracksInPlaylist({}, stick.engine, QStringLiteral("Q1"), tracks, {QStringLiteral("Q1")}),
                   "22: 100 of 1000");
        const qint64 staging = clock.restart();
        LibraryEditSession *session = largeSessionOf(stick);
        check(session->pendingCount() == 100, "22: all of them staged");
        {
            const application::CancellationToken token;
            SaveContext ctx(token, application::NullProgressReporter::instance(), nullptr, {}, stick.engine);
            const SaveLoopResult result = runSaveLoop(session->pendingChanges(), ctx);
            check(result.error.isEmpty() && result.skippedIds.isEmpty(), "22: the save: " + result.error.toStdString());
        }
        std::cout << "case 22: 100 of 1000 moved: staged in " << staging << " ms, saved in " << clock.elapsed() << " ms"
                  << std::endl;
        session->discard();
        check(staging < 5000, "22: the staging takes too long");
    }
    std::cout << "case 22 (several moved within a playlist) OK" << std::endl;

    // 24. Places staged beside a track that is to leave above them: Save
    //     counts it, as the list does, also when it is kept after all.
    {
        struct Edited
        {
            std::string what;
            std::vector<std::pair<std::string, int>> moves;
            std::optional<std::pair<std::string, int>> added;
            Names shown;  // a01 is to leave
        };
        const std::vector<Edited> all{
            {"24: several", {{"a04", 2}, {"a05", 3}}, {}, {"a01", "a02", "a04", "a05", "a03"}},
            {"24: one", {{"a05", 2}}, {}, {"a01", "a02", "a05", "a03", "a04"}},
            {"24: past it alone", {{"a02", 0}}, {}, {"a02", "a01", "a03", "a04", "a05"}},
            {"24: added at a place", {}, std::pair<std::string, int>{"b01", 2}, {"a01", "a02", "b01", "a03", "a04", "a05"}},
            {"24: the one that leaves moved too", {{"a01", 3}, {"a05", 3}}, {}, {"a02", "a03", "a04", "a05", "a01"}}};
        const QString list = QStringLiteral("Q1");
        for (const Edited &edited : all) {
            for (const bool back : {false, true}) {
                const std::string what = edited.what + (back ? ", kept after all" : "");
                const Stick stick = makeStick(pdbFixtures, olFixture);
                PlaylistEditController edits;
                waitStaged(edits,
                           edits.removeTracksFromPlaylist(stick.pioneer, stick.engine, list, stick.tracks({"a01"}), {list}),
                           what + ": remove");
                for (const auto &[name, place] : edited.moves) {
                    waitStaged(edits,
                               edits.moveInPlaylist(stick.pioneer, stick.engine, list, QString::fromStdString(stick.file(name)),
                                                    QStringLiteral("Tone"), place, {list}),
                               what + ": move");
                }
                if (edited.added) {
                    waitStaged(edits,
                               edits.addToPlaylist(stick.pioneer, stick.engine, list,
                                                   QString::fromStdString(stick.file(edited.added->first)),
                                                   QStringLiteral("Tone"), edited.added->second, {}, {list}),
                               what + ": add");
                }
                Names saved = edited.shown;
                if (back) {
                    edits.keepTracksInPlaylist(list, stick.tracks({"a01"}));
                } else {
                    std::erase(saved, "a01");
                }
                const SaveLoopResult result = saveLoop(stick);
                sessionOf(stick)->discard();
                check(result.skippedIds.isEmpty(), what + ": skipped is " + result.skippedIds.join(QStringLiteral(", ")).toStdString());
                checkHolds(stick, "Q1", "Q1", saved, saved, what);
            }
        }
        // Added again behind a move: until its turn it counts where it was.
        const Stick stick = makeStick(pdbFixtures, olFixture);
        PlaylistEditController edits;
        const auto one = [&](const char *name) { return QString::fromStdString(stick.file(name)); };
        waitStaged(edits, edits.removeFromPlaylist(stick.pioneer, stick.engine, list, one("a01"), QStringLiteral("Tone"), {list}),
                   "24: remove");
        waitStaged(edits, edits.moveInPlaylist(stick.pioneer, stick.engine, list, one("a05"), QStringLiteral("Tone"), 2, {list}),
                   "24: move");
        waitStaged(edits, edits.addToPlaylist(stick.pioneer, stick.engine, list, one("a01"), QStringLiteral("Tone"), -1, {}, {list}),
                   "24: add again");
        const QVariantList places = edits.pendingMoves().value(list).toList();
        check(places.size() == 2 && places.last().toMap().value(QStringLiteral("filePath")).toString() == one("a01")
                  && places.last().toMap().value(QStringLiteral("toIndex")).toInt() == -1,
              "24: the list is told its turn");
        save(stick, "24: added again");
        const Names again{"a02", "a05", "a03", "a04", "a01"};
        checkHolds(stick, "Q1", "Q1", again, again, "24: added again");
    }
    std::cout << "case 24 (places beside a track that leaves) OK" << std::endl;

    // 25. Moved or added elsewhere, their playlist deleted with its tracks,
    //     and the other playlist gone from every library before Save: they
    //     stay on the stick, and the summary says so (#587). Where the
    //     other one is still there, they are in it.
    for (const std::string how : {"one moved", "two moved", "one added", "still there"}) {
        const std::string what = "25, " + how;
        const Stick stick = makeStick(pdbFixtures, olFixture);
        const Names kept = how == "two moved" ? Names{"a03", "a04"} : Names{"a03"};
        const bool gone = how != "still there";
        PlaylistEditController edits;
        waitStaged(edits,
                   edits.addTracksToPlaylist(stick.pioneer, stick.engine, inFolder, stick.tracks(kept),
                                             how == "one added" ? QString() : q1, inFolderTitles,
                                             how == "one added" ? QStringList() : q1Titles),
                   what + ": staged");
        waitStaged(edits, edits.deletePlaylistWithTracks(stick.pioneer, stick.engine, q1, -1, q1Titles), what + ": delete");
        check(sessionOf(stick)->pendingIds().contains(DeleteTracksChange::idForPlaylist("Q1")), what + ": with its tracks");
        if (gone) {
            deletePlaylist(stick, {"F1", "F1A"}, everyLibrary);
        }
        const SaveLoopResult result = saveLoop(stick);
        sessionOf(stick)->discard();
        const std::string notes = result.notes.join(QLatin1Char(' ')).toStdString();
        std::cout << "  " << what << " says: " << notes << std::endl;
        for (const std::string name : {"a01", "a02", "a03", "a04", "a05"}) {
            const bool stays = std::find(kept.begin(), kept.end(), name) != kept.end();
            const QStringList in = listedIn(stick, name);
            check(stays ? in.size() == 3 : in.isEmpty(), what + ": " + name + " is in " + in.join(QStringLiteral(", ")).toStdString());
        }
        if (!gone) {
            Names all{"b01", "c01"};
            all.insert(all.end(), kept.begin(), kept.end());
            checkHolds(stick, "F1/F1A", "F1A", all, all, what);
        }
        const std::string said = kept.size() == 1 ? "\"Tone A03\" was not deleted with \"Q1\"" : "2 tracks were not deleted with \"Q1\"";
        check((notes.find(said) != std::string::npos) == gone, what + ": the summary");
        check((notes.find("to go to \"F1/F1A\", which is no longer on the stick") != std::string::npos) == gone, what + ": and why");
        // Once of each track, not by the add and the removal as well.
        check(notes.find("was not added to") == std::string::npos && notes.find("not taken out of") == std::string::npos,
              what + ": said once");
    }
    // The other playlist deleted in the same save: the track goes, as the
    // page shows it, whichever of the two comes first, also where that one
    // goes with its tracks too. Nothing says that it stays.
    for (const std::string how : {"added behind the delete", "added before it", "both with their tracks"}) {
        const std::string what = "25, " + how;
        const Stick stick = makeStick(pdbFixtures, olFixture);
        const auto entry = planTrackDelete(stick.pioneer, stick.engine, QString::fromStdString(stick.file("a03"))).entry;
        const auto deleteOf = [&](const std::string &playlist, const std::vector<std::string> &titles) {
            auto change = std::make_shared<DeletePlaylistChange>(stick.pioneer, stick.engine, playlist, everyLibrary);
            change->onlyOf(domain::PlaylistPath::of(titles));
            return change;
        };
        const auto tracksOf = [&](const std::string &playlist) {
            return std::shared_ptr<PendingChange>(DeleteTracksChange::forPlaylist(stick.pioneer, stick.engine, playlist, {entry}));
        };
        const std::shared_ptr<PendingChange> add = std::make_shared<AddToPlaylistChange>(
            stick.pioneer, stick.engine, "F1/F1A", stick.file("a03"), QStringLiteral("Tone A03"), everyLibrary);
        std::vector<std::shared_ptr<PendingChange>> changes{deleteOf("F1/F1A", {"F1", "F1A"})};
        changes.insert(how == "added before it" ? changes.begin() : changes.end(), add);
        changes.push_back(deleteOf("Q1", {"Q1"}));
        changes.push_back(tracksOf("Q1"));
        if (how == "both with their tracks") {
            changes.push_back(tracksOf("F1/F1A"));
        }
        const application::CancellationToken token;
        SaveContext ctx(token, application::NullProgressReporter::instance(), nullptr, {}, stick.engine);
        const SaveLoopResult result = runSaveLoop(changes, ctx);
        const std::string notes = result.notes.join(QLatin1Char(' ')).toStdString();
        std::cout << "  " << what << " says: " << notes << std::endl;
        check(result.error.isEmpty(), what + ": " + result.error.toStdString());
        check(listedIn(stick, "a03").isEmpty(), what + ": it is gone");
        check(listedIn(stick, "a01").size() == 3, what + ": one not named stays");
        check(notes.find("was not deleted") == std::string::npos && notes.find("was not added to") == std::string::npos,
              what + ": nothing says that it stays");
    }
    std::cout << "case 25 (moved away from a playlist deleted with its tracks) OK" << std::endl;

    // 26. A playlist's delete with its tracks was agreed to, and one of them
    //     is another by the time it is staged, as many as before (#652):
    //     refused with its name, asked by the dialog or kept over a crash.
    //     One fewer is no reason to ask again.
    for (const std::string how : {"asked", "kept", "kept, one fewer", "kept, as it was"}) {
        const std::string what = "26, " + how;
        const Stick stick = makeStick(pdbFixtures, olFixture);
        const auto write = [&](std::vector<std::shared_ptr<PendingChange>> changes) {
            const application::CancellationToken token;
            SaveContext ctx(token, application::NullProgressReporter::instance(), nullptr, {}, stick.engine);
            const SaveLoopResult result = runSaveLoop(changes, ctx);
            check(result.error.isEmpty(), what + ": the stick changes: " + result.error.toStdString());
        };
        const auto takeOut = [&](const std::string &name, const QString &title) {
            return std::make_shared<RemoveFromPlaylistChange>(stick.pioneer, stick.engine, "Q1", stick.file(name), title,
                                                              everyLibrary);
        };
        // In every library, and in no playlist.
        write({takeOut("a05", QStringLiteral("Tone A05"))});

        PlaylistEditController edits;
        QSignalSpy planned(&edits, &PlaylistEditController::deleteWithTracksPlanned);
        waitStaged(edits, edits.planDeleteWithTracks(stick.pioneer, stick.engine, q1, q1Titles), what + ": planned");
        check(planned.count() == 1, what + ": one question");
        const QVariantMap plan = planned.first().at(0).toMap();
        const int going = plan.value(QStringLiteral("going")).toInt();
        const QStringList files = plan.value(QStringLiteral("files")).toStringList();
        check(going == 4 && files.size() == 4, what + ": four tracks go");
        check(!files.contains(QString::fromStdString(stick.file("a01"))), what + ": named from the stick's root");

        const auto swap = [&] {
            std::vector<std::shared_ptr<PendingChange>> changes;
            if (how != "kept, as it was") {
                changes.push_back(takeOut("a04", QStringLiteral("Tone A04")));
            }
            if (how == "asked" || how == "kept") {
                changes.push_back(std::make_shared<AddToPlaylistChange>(stick.pioneer, stick.engine, "Q1", stick.file("a05"),
                                                                        QStringLiteral("Tone A05"), everyLibrary));
            }
            write(std::move(changes));
        };
        const QString words = QStringLiteral(
            "\"Q1\" would take \"Tone A05\" with it now, which you did not agree to: the stick has changed since. Nothing is "
            "staged. Choose Delete playlist and its tracks again to see what would go.");
        if (how == "asked") {
            swap();
            check(edits.deletePlaylistWithTracks(stick.pioneer, stick.engine, q1, going, q1Titles, files), what + ": looked up");
            wait(edits, what);
            check(edits.errorMessage() == words, what + ": " + edits.errorMessage().toStdString());
            checkPending(stick, {}, what + ": nothing staged");
            continue;
        }
        {
            PlaylistEditController before;
            waitStaged(before, before.deletePlaylistWithTracks(stick.pioneer, stick.engine, q1, going, q1Titles, files),
                       what + ": staged");
            check(sessionOf(stick)->pendingIds().size() == 2, what + ": the playlist and its tracks");
        }
        sessionOf(stick)->discard();
        swap();
        PlaylistEditController after;
        QSignalSpy kept(&after, &PlaylistEditController::leftOverEditsKept);
        check(after.keepLeftOverEdits(stick.pioneer, stick.engine), what + ": kept again");
        check(QTest::qWaitFor([&]() { return kept.count() > 0; }, 120000), what + ": it ends");
        const QStringList refusals = kept.first().at(2).toStringList();
        if (how == "kept") {
            check(kept.first().at(0).toInt() == 0 && refusals == QStringList{words},
                  what + ": refused: " + refusals.join(QLatin1Char(' ')).toStdString());
            checkPending(stick, {}, what + ": nothing staged");
        } else {
            check(kept.first().at(0).toInt() == 1 && refusals.isEmpty(),
                  what + ": " + refusals.join(QLatin1Char(' ')).toStdString());
            check(sessionOf(stick)->pendingIds().size() == 2, what + ": staged again");
        }
        sessionOf(stick)->discard();
    }
    std::cout << "case 26 (a delete with its tracks takes only those agreed to) OK" << std::endl;

    // 27. The songs in Engine's playlists do not read (#647): the questions
    //     before tracks are deleted say so, and a playlist with its tracks is
    //     not asked about at all, as which songs it holds is not known. Once
    //     they read, all three are asked and say nothing of it.
    {
        const Stick stick = makeStick(pdbFixtures, olFixture);
        PlaylistEditController edits;
        const auto questions = [&](const std::string &what, bool reads) {
            std::vector<QVariantMap> plans{planOf(stick, edits, stick.tracks({"a01", "a02"}), what)};
            QSignalSpy one(&edits, &PlaylistEditController::deleteTrackPlanned);
            waitStaged(edits, edits.planDeleteTrack(stick.pioneer, stick.engine, QString::fromStdString(stick.file("a01")),
                                                    QStringLiteral("Tone a01")),
                       what + ": one track");
            check(one.count() == 1, what + ": one track is asked about");
            plans.push_back(one.first().at(0).toMap());
            QSignalSpy withTracks(&edits, &PlaylistEditController::deleteWithTracksPlanned);
            const bool looks = edits.planDeleteWithTracks(stick.pioneer, stick.engine, QStringLiteral("Q1"), {QStringLiteral("Q1")});
            if (reads) {
                waitStaged(edits, looks, what + ": a playlist and its tracks");
                check(withTracks.count() == 1, what + ": and is asked about");
                plans.push_back(withTracks.first().at(0).toMap());
                return plans;
            }
            check(looks, what + ": a playlist and its tracks: looked for");
            wait(edits, what + ": a playlist and its tracks");
            check(withTracks.isEmpty() && sessionOf(stick)->pendingIds().isEmpty()
                      && edits.errorMessage().contains(QStringLiteral("could not read the playlists of Engine DJ on this stick, "
                                                                      "so nothing is staged")),
                  what + ": a playlist and its tracks: refused: " + edits.errorMessage().toStdString());
            return plans;
        };
        testing::UnreadEnginePlaylists damage(pathToUtf8(pathFromQString(stick.engine) / "Database2" / "m.db"));
        const std::vector<QVariantMap> unread = questions("27, unread", false);
        for (std::size_t i = 0; i < unread.size(); ++i) {
            const QString said = unread[i].value(QStringLiteral("engineUnread")).toString();
            check(said.contains(QStringLiteral("playlists of this stick's Engine Library could not be read"))
                      && said.contains(QStringLiteral("are not named here"))
                      && !said.contains(QStringLiteral("Nothing was changed")),
                  "27: question " + std::to_string(i) + " says so: " + said.toStdString());
        }
        damage.putBack();
        for (const QVariantMap &plan : questions("27, read again", true)) {
            check(plan.contains(QStringLiteral("engineUnread")) && plan.value(QStringLiteral("engineUnread")).toString().isEmpty(),
                  "27: read again, nothing to say");
        }
    }
    std::cout << "case 27 (Engine's playlists unread before a delete) OK" << std::endl;

    std::cout << "playlist_edit_batch_test OK, " << seedsRun << std::endl;
    return 0;
}
