// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// A track loaded in the player shows its cues where the stick has them once
// a write on its library is over (#394), whichever page wrote them. On a
// copy of tests/fixtures/cue-offsets, whose beats-B-lavc-44100.mp3 is
// DeviceLibrary's 102 and Engine's 107, with a lead-in shift between them.
//
//   formats    written behind it: the cues are those of the row loaded
//              afresh, in all three libraries, names and colours too
//   untouched  the audio hears nothing of it, playing or paused
//   late       an answer for a track that is not loaded any more is dropped
//   writes     several writes, one on another stick, one still going on
//   kept       what cannot be told for certain leaves the cues there are
//   gone       a stick gone by then: the cues stay, and no error is shown
//   save       a save and Undo Last Save, the track open in each library
//   failed     a save that failed: the cues of the stick, as they were
//   another    a save that ends with another track loaded than it began
//
// usage: playback_cues_after_write_test FIXTURE_DIR CASE

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <memory>
#include <string>
#include <vector>

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QFile>
#include <QSignalSpy>
#include <QUrl>
#include <QVariantList>
#include <QVariantMap>
#include <sqlite3.h>

#include "application/path_key.hpp"
#include "gui/async_request.hpp"
#include "gui/cue_alignment_controller.hpp"
#include "gui/cue_variants.hpp"
#include "gui/edit/edit_session_registry.hpp"
#include "gui/edit/library_edit_session.hpp"
#include "gui/library_catalog_cache.hpp"
#include "gui/playback_controller.hpp"
#include "gui/qt_path.hpp"
#include "gui/stick_events.hpp"
#include "infrastructure/engine/libdjinterop_engine_cue_writer.hpp"
#include "infrastructure/local/browsed_backup_root.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/rekordbox_cue_writer.hpp"
#include "nothing_else_running.hpp"
#include "player_heard.hpp"
#include "scratch_path.hpp"
#include "wait_until.hpp"

namespace fs = std::filesystem;
namespace testing = seabass::testing;
using seabass::pathFromUtf8;
using seabass::pathToUtf8;
using seabass::domain::CuePoint;
using seabass::domain::Track;
using seabass::gui::CueAlignmentController;
using seabass::gui::EditSessionRegistry;
using seabass::gui::LibraryCatalogCache;
using seabass::gui::LibraryEditSession;
using seabass::gui::PlaybackController;
using seabass::infrastructure::engine::LibdjinteropEngineCueWriter;
using seabass::infrastructure::rekordbox::RekordboxCueWriter;
using seabass::tests::waitUntil;

namespace
{

fs::path g_fixture;

const QString Rekordbox = QStringLiteral("rekordbox");
const QString OneLibrary = QStringLiteral("onelibrary");
const QString Engine = QStringLiteral("engine");

void check(bool ok, const std::string &what)
{
    if (!ok) {
        std::cerr << "FAIL: " << what << "\n";
        std::exit(1);
    }
    std::cout << "  ok: " << what << "\n";
}

// Comes about, or the test ends with what did not.
void checkComes(const std::function<bool()> &done, const std::string &what)
{
    const bool came = waitUntil(done, testing::AnswerLimitMs);
    check(came, came ? what : what + " (not within " + std::to_string(testing::AnswerLimit.count()) + " s)");
}

struct Stick
{
    fs::path root;
    QString rootPath() const { return seabass::gui::pathToQString(root); }
    QString pioneer() const { return seabass::gui::pathToQString(root / "PIONEER"); }
    QString engine() const { return seabass::gui::pathToQString(root / "Engine Library"); }
    QString library(const QString &format) const { return format == Engine ? engine() : pioneer(); }
};

Stick copyStick(const std::string &name)
{
    Stick stick;
    stick.root = testing::scratchRoot() / name;
    fs::remove_all(stick.root);
    fs::create_directories(stick.root.parent_path());
    fs::copy(g_fixture / "stick", stick.root, fs::copy_options::recursive);
    return stick;
}

// The library as Browse lists it now, whatever the cache held.
std::vector<Track> browse(const Stick &stick, const QString &format)
{
    LibraryCatalogCache::instance().invalidateEveryCatalogOn(pathToUtf8(stick.root));
    return LibraryCatalogCache::instance().tracksFor(format.toStdString(), stick.library(format).toStdString(),
                                                     LibraryCatalogCache::Detail::Cues);
}

struct Row
{
    QString format;
    QString id;
    QString file;
};

Row rowOf(const Stick &stick, const QString &format, const std::string &fileName)
{
    for (const Track &track : browse(stick, format)) {
        if (pathToUtf8(pathFromUtf8(track.filePath).filename()) == fileName) {
            const Row row{format, QString::fromStdString(track.sourceId), QString::fromStdString(track.filePath)};
            check(QFile::exists(row.file), format.toStdString() + "'s " + fileName + " is there to be played");
            return row;
        }
    }
    check(false, format.toStdString() + " lists " + fileName);
    return {};
}

const std::string Lavc = "beats-B-lavc-44100.mp3";
const std::string Lame = "beats-D-lame-44100.mp3";

// The row's cues as a page hands them to the player.
QVariantList listedCues(const Stick &stick, const Row &row)
{
    for (const Track &track : browse(stick, row.format)) {
        if (track.sourceId == row.id.toStdString()) {
            return seabass::gui::cuesToVariant(track.cues);
        }
    }
    check(false, "the row is listed");
    return {};
}

void load(PlaybackController &player, const Stick &stick, const Row &row, const QVariantList &cues, bool plays = false)
{
    player.load(row.format, stick.library(row.format), row.id, row.file, QStringLiteral("title"),
                QStringLiteral("artist"), QString(), cues, QString(), plays);
}

// What the player holds for the row loaded afresh from Browse.
QVariantList freshCues(const Stick &stick, const Row &row)
{
    PlaybackController fresh;
    load(fresh, stick, row, listedCues(stick, row));
    return fresh.cues();
}

// Cues no library has, so that nothing but a read can put the right ones in.
const QVariantList Stale{QVariantMap{{QStringLiteral("kind"), QStringLiteral("hot")},
                                     {QStringLiteral("hotCueNumber"), 7},
                                     {QStringLiteral("positionMs"), 4321.0},
                                     {QStringLiteral("isLoop"), false},
                                     {QStringLiteral("loopEndMs"), 0.0},
                                     {QStringLiteral("color"), QString()},
                                     {QStringLiteral("comment"), QStringLiteral("stale")}}};

// The same cues in the same order: everything exact but the times, which
// one of the two may have from a lead-in kept in the metadata cache.
bool sameCues(const QVariantList &a, const QVariantList &b)
{
    if (a.size() != b.size()) {
        return false;
    }
    for (qsizetype i = 0; i < a.size(); ++i) {
        const QVariantMap x = a[i].toMap();
        const QVariantMap y = b[i].toMap();
        for (const char *exact : {"kind", "hotCueNumber", "isLoop", "color", "comment"}) {
            if (x.value(QLatin1String(exact)) != y.value(QLatin1String(exact))) {
                return false;
            }
        }
        for (const char *time : {"positionMs", "loopEndMs"}) {
            if (std::abs(x.value(QLatin1String(time)).toDouble() - y.value(QLatin1String(time)).toDouble()) > 0.001) {
                return false;
            }
        }
    }
    return true;
}

void checkBecomes(PlaybackController &player, const QVariantList &expected, const std::string &what)
{
    checkComes([&] { return sameCues(player.cues(), expected); }, what);
}

// Whatever was being read has been, and its answer is in.
void settle()
{
    check(seabass::gui::AsyncWorkers::instance().waitForAll(testing::AnswerLimit),
          "the reads are over within " + std::to_string(testing::AnswerLimit.count()) + " s");
    waitUntil([] { return false; }, 200);
}

// A loop, a memory cue, names and colours: every part of a cue. `atMs`
// tells one writing from the next.
std::vector<CuePoint> dressed(double atMs)
{
    CuePoint drop;
    drop.kind = CuePoint::Kind::Hot;
    drop.hotCueNumber = 1;
    drop.positionMs = atMs;
    drop.color = "#E62828";
    drop.comment = "Drop";
    CuePoint loop = drop;
    loop.hotCueNumber = 2;
    loop.positionMs = atMs + 4000;
    loop.isLoop = true;
    loop.loopEndMs = atMs + 6000;
    loop.comment = "Round";
    CuePoint memory;
    memory.kind = CuePoint::Kind::Memory;
    memory.positionMs = atMs + 1000;
    return {drop, loop, memory};
}

// Written straight to the stick: DeviceLibrary's file is OneLibrary's too.
void writeCues(const Stick &stick, const Row &row, double atMs)
{
    if (row.format == Engine) {
        LibdjinteropEngineCueWriter(stick.engine().toStdString()).writeHotCues(row.id.toStdString(), dressed(atMs));
        return;
    }
    RekordboxCueWriter writer(stick.pioneer().toStdString());
    writer.setWritesCueNames(true);
    const std::string file = pathToUtf8(pathFromUtf8(row.file.toStdString()).filename());
    writer.writeHotCues(rowOf(stick, Rekordbox, file).id.toStdString(), dressed(atMs));
}

// One write on the stick, as the registry tells the player of it.
void writeUnder(PlaybackController &player, const Stick &stick, const std::function<void()> &write)
{
    player.setWritePlaces({stick.rootPath()});
    write();
    player.setWritePlaces({});
}

void testFormats()
{
    const Stick stick = copyStick("cues_after_write_formats");
    double at = 1234;
    for (const QString &format : {Rekordbox, OneLibrary, Engine}) {
        const std::string name = format.toStdString();
        const Row row = rowOf(stick, format, Lavc);
        const QVariantList before = freshCues(stick, row);
        PlaybackController player;
        load(player, stick, row, listedCues(stick, row));
        check(sameCues(player.cues(), before), name + ": loaded as listed");
        int told = 0;
        QObject context;
        QObject::connect(&player, &PlaybackController::cuesChanged, &context, [&] { ++told; });
        writeUnder(player, stick, [&] { writeCues(stick, row, at); });
        at += 100;
        // The read is another thread's: its answer comes with the events.
        check(sameCues(player.cues(), before) && told == 0, name + ": nothing read on this thread");
        const QVariantList after = freshCues(stick, row);
        check(!sameCues(before, after), name + ": the stick has other cues");
        const auto any = [&after](const std::function<bool(const QVariantMap &)> &is) {
            return std::any_of(after.begin(), after.end(), [&is](const QVariant &cue) { return is(cue.toMap()); });
        };
        check(any([](const QVariantMap &c) { return c.value("isLoop").toBool() && c.value("loopEndMs").toDouble() > 0; }),
              name + ": a loop among them");
        check(any([](const QVariantMap &c) { return c.value("kind").toString() == QLatin1String("memory"); }),
              name + ": and a memory cue");
        check(any([](const QVariantMap &c) {
                  return c.value("comment").toString() == QLatin1String("Drop") && !c.value("color").toString().isEmpty();
              }), name + ": and a name and a colour");
        checkBecomes(player, after, name + ": as the row loaded afresh");
        check(told == 1, name + ": told once");
        // Written again with nothing changed: nothing to tell.
        writeUnder(player, stick, [] {});
        settle();
        check(sameCues(player.cues(), after) && told == 1, name + ": the same cues are no news");
    }
}

void testUntouched()
{
    const Stick stick = copyStick("cues_after_write_untouched");
    double at = 1100;
    for (const QString &format : {Rekordbox, OneLibrary, Engine}) {
        const Row row = rowOf(stick, format, Lavc);
        for (const bool plays : {true, false}) {
            const std::string name = format.toStdString() + (plays ? ", playing" : ", paused");
            PlaybackController player;
            load(player, stick, row, listedCues(stick, row), plays);
            testing::settleAt(player, 5000, plays);
            testing::Heard heard(player);
            const int serial = player.trackSerial();
            const QUrl source = heard.media->source();
            int loads = 0;
            QObject context;
            QObject::connect(&player, &PlaybackController::trackAboutToChange, &context, [&] { ++loads; });
            QObject::connect(&player, &PlaybackController::trackChanged, &context, [&] { ++loads; });
            const qint64 before = player.position();
            at += 50;
            writeUnder(player, stick, [&] { writeCues(stick, row, at); });
            checkBecomes(player, freshCues(stick, row), name + ": the new cues");
            if (plays) {
                const qint64 then = player.position();
                check(then >= before, name + ": did not go back");
                checkComes([&] { return player.position() >= then + 300; }, name + ": plays on");
            } else {
                waitUntil([] { return false; }, 200);
                check(player.position() == before, name + ": stays where it was");
            }
            check(player.playing() == plays && heard.media->source() == source && heard.nothing(),
                  name + ": the audio heard nothing");
            check(loads == 0 && player.trackSerial() == serial, name + ": nothing was loaded");
        }
    }
}

void testLate()
{
    const Stick stick = copyStick("cues_after_write_late");
    const Row row = rowOf(stick, Rekordbox, Lavc);
    const Row other = rowOf(stick, Rekordbox, Lame);
    const Row engineSide = rowOf(stick, Engine, Lavc);
    const std::vector<std::pair<std::string, std::function<void(PlaybackController &)>>> changes{
        {"another track loaded", [&](PlaybackController &p) { load(p, stick, other, Stale); }},
        {"the same track loaded again", [&](PlaybackController &p) { load(p, stick, row, Stale); }},
        {"the other library's side shown", [&](PlaybackController &p) {
             check(p.switchSide(Engine, stick.engine(), engineSide.id, engineSide.file, QString(), QString(),
                                QString(), Stale), "switched");
         }},
        {"a plain file played", [&](PlaybackController &p) {
             p.loadFile(Rekordbox, stick.pioneer(), other.file, QString(), QString());
         }},
        {"stopped", [&](PlaybackController &p) { p.stop(); }},
    };
    for (const auto &[what, change] : changes) {
        PlaybackController player;
        load(player, stick, row, listedCues(stick, row));
        testing::settleAt(player, 0, false);
        player.setWritePlaces({stick.rootPath()});
        writeCues(stick, row, 1234);
        player.setWritePlaces({});
        change(player);
        const QVariantList has = player.cues();
        settle();
        check(player.cues() == has, what + ": the late answer is dropped");
    }
}

void testWrites()
{
    const Stick stick = copyStick("cues_after_write_writes");
    const QString here = stick.rootPath();
    const QString elsewhere = seabass::gui::pathToQString(testing::scratchRoot() / "another_stick");
    for (const QString &format : {Rekordbox, Engine}) {
        const std::string name = format.toStdString();
        const Row row = rowOf(stick, format, Lavc);
        PlaybackController player;

        load(player, stick, row, Stale);
        const QVariantList stale = player.cues();
        for (const double at : {1200.0, 1300.0, 1400.0}) {
            writeUnder(player, stick, [&] { writeCues(stick, row, at); });
        }
        checkBecomes(player, freshCues(stick, row), name + ": three writes in a row, the last one's cues");
        settle();
        check(sameCues(player.cues(), freshCues(stick, row)), name + ": and they stay");

        load(player, stick, row, Stale);
        player.setWritePlaces({elsewhere});
        player.setWritePlaces({});
        settle();
        check(player.cues() == stale, name + ": a write on another stick is not this track's");

        player.setWritePlaces({here, elsewhere});
        player.setWritePlaces({elsewhere});
        checkBecomes(player, freshCues(stick, row), name + ": read while another stick is still written");
        player.setWritePlaces({});

        // A write that names no stick may be on this one.
        load(player, stick, row, Stale);
        player.setWritePlaces({QString(), here});
        player.setWritePlaces({QString()});
        settle();
        check(player.cues() == stale, name + ": not read while it may be written");
        player.setWritePlaces({});
        checkBecomes(player, freshCues(stick, row), name + ": read when that write ends too");

        load(player, stick, row, Stale);
        player.setLibraryBusy(true);
        player.setWritePlaces({here});
        player.setWritePlaces({});
        settle();
        check(player.cues() == stale, name + ": not read while a library is busy");
        player.setLibraryBusy(false);
        checkBecomes(player, freshCues(stick, row), name + ": read when it is free");

        // A write that begins ends the read before it.
        load(player, stick, row, Stale);
        player.setWritePlaces({here});
        player.setWritePlaces({});
        player.setWritePlaces({here});
        settle();
        check(player.cues() == stale, name + ": a new write stops the read under way");
        player.setWritePlaces({});
        checkBecomes(player, freshCues(stick, row), name + ": and it is read after that one");
    }
}

void execute(const Stick &stick, const std::string &sql)
{
    sqlite3 *db = nullptr;
    check(sqlite3_open(pathToUtf8(stick.root / "Engine Library" / "Database2" / "m.db").c_str(), &db) == SQLITE_OK,
          "the Engine library opens");
    const int done = sqlite3_exec(db, sql.c_str(), nullptr, nullptr, nullptr);
    check(done == SQLITE_OK && sqlite3_changes(db) == 1, sql);
    sqlite3_close(db);
}

// Loaded with cues no library has, then a write: they stay.
void checkKept(const Stick &stick, const Row &row, const std::string &what, const std::function<void()> &write = [] {})
{
    PlaybackController player;
    load(player, stick, row, Stale);
    const QVariantList has = player.cues();
    const QString error = player.errorMessage();
    writeUnder(player, stick, write);
    settle();
    check(player.cues() == has && player.errorMessage() == error, what);
}

void testKept()
{
    for (const QString &format : {Rekordbox, OneLibrary, Engine}) {
        const Stick stick = copyStick("cues_after_write_kept");
        const std::string name = format.toStdString();
        const Row row = rowOf(stick, format, Lavc);
        const Row other = rowOf(stick, format, Lame);
        checkKept(stick, {format, QStringLiteral("99999"), row.file}, name + ": no such row");
        checkKept(stick, {format, QStringLiteral("no number"), row.file}, name + ": no row's id");
        checkKept(stick, {format, other.id, row.file}, name + ": the id is another track's");

        PlaybackController player;
        player.load(format, QString(), row.id, row.file, QString(), QString(), QString(), Stale, QString(), false);
        const QVariantList has = player.cues();
        writeUnder(player, stick, [] {});
        // One that names no stick is on any library, or on none.
        player.setWritePlaces({QString()});
        player.setWritePlaces({});
        settle();
        check(player.cues() == has, name + ": a track of no library");
        player.loadFile(format, stick.library(format), row.file, QString(), QString());
        writeUnder(player, stick, [] {});
        settle();
        check(player.cues().isEmpty(), name + ": a recording");

        check(seabass::infrastructure::local::writeBrowsedBackupMarker(stick.root, stick.root / "backup.zip", stick.root),
              "marked as a browsed backup");
        checkKept(stick, row, name + ": a browsed backup");
        fs::remove(stick.root / seabass::infrastructure::local::BrowsedBackupMarkerName);

        if (format == Engine) {
            execute(stick, "UPDATE PerformanceData SET quickCues = x'0102' WHERE trackId = " + row.id.toStdString());
            checkKept(stick, row, name + ": damaged cues");
        } else {
            // A folder where the .DAT was: hot cues 1 to 3 are in that file
            // alone, and the .EXT read without it would seem to have none.
            std::vector<fs::path> dats;
            for (const auto &entry : fs::recursive_directory_iterator(stick.root / "PIONEER" / "USBANLZ")) {
                if (entry.path().extension() == ".DAT") {
                    dats.push_back(entry.path());
                }
            }
            for (const fs::path &dat : dats) {
                fs::remove(dat);
                fs::create_directory(dat);
            }
            checkKept(stick, row, name + ": one of the two analysis files unreadable");
            for (const auto &entry : fs::recursive_directory_iterator(stick.root / "PIONEER" / "USBANLZ")) {
                if (entry.path().extension() == ".EXT") {
                    std::ofstream(entry.path(), std::ios::binary | std::ios::trunc) << "not an analysis file";
                }
            }
            checkKept(stick, row, name + ": a damaged analysis file");
        }
    }
    // No rate in the row, and no file to ask: a time would be a guess.
    const Stick stick = copyStick("cues_after_write_guess");
    const Row row = rowOf(stick, Engine, Lavc);
    execute(stick, "UPDATE PerformanceData SET trackData = NULL WHERE trackId = " + row.id.toStdString());
    fs::remove(pathFromUtf8(row.file.toStdString()));
    checkKept(stick, row, "engine: cues at a guessed rate");
}

void testGone()
{
    for (const QString &format : {Rekordbox, OneLibrary, Engine}) {
        const Stick stick = copyStick("cues_after_write_gone");
        const std::string name = format.toStdString();
        const Row row = rowOf(stick, format, Lavc);
        const fs::path library = format == Engine ? stick.root / "Engine Library" : stick.root / "PIONEER";

        // Said to be gone while it is read.
        PlaybackController player;
        load(player, stick, row, Stale);
        const QVariantList has = player.cues();
        writeUnder(player, stick, [] {});
        seabass::gui::StickEvents::instance().announceStickGone(stick.rootPath());
        settle();
        check(player.cues() == has && player.errorMessage().isEmpty(), name + ": gone while read, the cues stay");

        // Gone before anyone says so.
        QElapsedTimer took;
        player.setWritePlaces({stick.rootPath()});
        fs::rename(library, stick.root / "pulled");
        took.start();
        player.setWritePlaces({});
        const qint64 ms = took.elapsed();
        settle();
        check(player.cues() == has && player.errorMessage().isEmpty(), name + ": gone before, the cues stay");
        check(ms < 1000, name + ": and nothing waited for it (" + std::to_string(ms) + " ms)");
    }
}

// The player as Main.qml binds it.
void followSaves(PlaybackController &player)
{
    auto *registry = EditSessionRegistry::instance();
    QObject::connect(registry, &EditSessionRegistry::stateChanged, &player,
                     [&player, registry] { player.setWritePlaces(registry->writePlaces()); });
}

LibraryEditSession *sessionOf(const Stick &stick)
{
    auto *registry = EditSessionRegistry::instance();
    LibraryEditSession *session = registry->sessionFor(registry->libraryIdForPath(stick.pioneer()));
    check(session != nullptr, "a session");
    session->setLibraryPaths(stick.pioneer(), stick.engine());
    return session;
}

// The listed cues of these rows on their beats, staged.
void stage(CueAlignmentController &c, const Stick &stick, const QStringList &keys)
{
    c.setToleranceMs(100);
    c.scan(stick.pioneer(), stick.engine());
    checkComes([&] { return !c.busy() && c.checked(); }, "the stick is measured");
    for (const QString &key : keys) {
        for (int i = 0; i < c.tracks()->count(); ++i) {
            if (c.tracks()->get(i).value(QStringLiteral("key")).toString() == key) {
                c.setTicked(i, true);
            }
        }
    }
    check(c.stagedCount() == keys.size(), "staged: " + keys.join(QLatin1Char(' ')).toStdString());
}

QVariantMap run(LibraryEditSession *session, const std::function<void()> &start)
{
    QSignalSpy finished(session, &LibraryEditSession::saveFinished);
    start();
    checkComes([&] { return !finished.isEmpty(); }, "it finished");
    return finished.takeFirst().at(0).toMap();
}

void testSave()
{
    const Stick stick = copyStick("cues_after_write_save");
    struct Open
    {
        Row row;
        QVariantList before;
        std::unique_ptr<PlaybackController> player = std::make_unique<PlaybackController>();
    };
    // One file, open in each of the libraries that list it.
    std::vector<Open> open;
    for (const QString &format : {Rekordbox, OneLibrary, Engine}) {
        Open &one = open.emplace_back();
        one.row = rowOf(stick, format, Lavc);
        one.before = freshCues(stick, one.row);
        load(*one.player, stick, one.row, listedCues(stick, one.row));
        followSaves(*one.player);
    }
    CueAlignmentController c;
    // DeviceLibrary's row alone, then Engine's alone.
    for (const QString &saved : {Rekordbox, Engine}) {
        const QString key = saved + QLatin1Char(':') + open[saved == Engine ? 2 : 0].row.id;
        stage(c, stick, {key});
        LibraryEditSession *session = sessionOf(stick);
        const QVariantMap summary = run(session, [&] { session->save(); });
        check(summary.value("error").toString().isEmpty() && summary.value("written").toInt() == 1,
              "saved: " + summary.value("error").toString().toStdString());
        settle();
        for (Open &one : open) {
            const std::string name = saved.toStdString() + " saved, open in " + one.row.format.toStdString();
            const QVariantList now = freshCues(stick, one.row);
            check(sameCues(one.before, now) == ((one.row.format == Engine) != (saved == Engine)),
                  name + ": moved on the stick in its own library alone");
            checkBecomes(*one.player, now, name + ": where the stick has them");
        }
        checkComes([&] { return !c.busy(); }, "read again");
        check(session->canUndo(), "it can be undone");
        QVariantMap undone = run(session, [&] { session->undoLastSave(); });
        if (!undone.value("undoQuestion").toString().isEmpty()) {
            undone = run(session, [&] { session->undoLastSaveOverAsked(); });
        }
        check(undone.value("error").toString().isEmpty(), "undone: " + undone.value("error").toString().toStdString());
        for (Open &one : open) {
            const std::string name = saved.toStdString() + " undone, open in " + one.row.format.toStdString();
            check(sameCues(freshCues(stick, one.row), one.before), name + ": back on the stick");
            checkBecomes(*one.player, one.before, name + ": and in the player");
        }
        checkComes([&] { return !c.busy(); }, "read again");
    }
}

void testFailed()
{
    const Stick stick = copyStick("cues_after_write_failed");
    const Row row = rowOf(stick, Rekordbox, Lavc);
    const Row oneLibrary = rowOf(stick, OneLibrary, Lavc);
    const QVariantList before = freshCues(stick, row);
    CueAlignmentController c;
    stage(c, stick, {QStringLiteral("rekordbox:") + row.id});
    // Loaded with stale cues: only a read of the stick after the failure
    // gives the ones that were there.
    PlaybackController player;
    PlaybackController inOneLibrary;
    load(player, stick, row, Stale);
    load(inOneLibrary, stick, oneLibrary, Stale);
    followSaves(player);
    followSaves(inOneLibrary);
    // The analysis file does not read back as written: put back.
    int damaged = 0;
    RekordboxCueWriter::setAfterWriteForTesting([&damaged](const std::string &path) {
        if (damaged++ == 0) {
            std::ofstream(pathFromUtf8(path), std::ios::binary | std::ios::app) << "damage";
        }
    });
    LibraryEditSession *session = sessionOf(stick);
    const QVariantMap summary = run(session, [&] { session->save(); });
    RekordboxCueWriter::setAfterWriteForTesting({});
    check(damaged > 0 && summary.value("written").toInt() == 0 && !summary.value("error").toString().isEmpty(),
          "the save failed: " + summary.value("error").toString().toStdString());
    check(sameCues(freshCues(stick, row), before), "the stick is as it was");
    checkBecomes(player, before, "the cues the stick has, as before the save");
    checkBecomes(inOneLibrary, freshCues(stick, oneLibrary), "OneLibrary's row of that file too");
}

void testAnother()
{
    const Stick stick = copyStick("cues_after_write_another");
    const Row row = rowOf(stick, Rekordbox, Lavc);
    const Row other = rowOf(stick, Rekordbox, Lame);
    CueAlignmentController c;
    stage(c, stick, {QStringLiteral("rekordbox:") + row.id});
    PlaybackController player;
    load(player, stick, row, listedCues(stick, row));
    followSaves(player);
    int loaded = 0;
    QObject context;
    QObject::connect(&player, &PlaybackController::writePlacesChanged, &context, [&] {
        if (!player.writePlaces().isEmpty() && loaded++ == 0) {
            load(player, stick, other, Stale);
        }
    });
    LibraryEditSession *session = sessionOf(stick);
    const QVariantMap summary = run(session, [&] { session->save(); });
    check(summary.value("written").toInt() == 1 && loaded > 0, "saved, another track loaded meanwhile");
    checkBecomes(player, freshCues(stick, other), "that track's own cues");
    settle();
    check(player.currentSourceId() == other.id && sameCues(player.cues(), freshCues(stick, other)), "and they stay");
    check(!sameCues(player.cues(), freshCues(stick, row)), "never the saved track's");
}

}  // namespace

int main(int argc, char **argv)
{
    seabass::tests::assumeNothingElseRunning();
    const std::vector<std::pair<std::string, void (*)()>> cases{
        {"formats", testFormats}, {"untouched", testUntouched}, {"late", testLate},
        {"writes", testWrites}, {"kept", testKept}, {"gone", testGone},
        {"save", testSave}, {"failed", testFailed}, {"another", testAnother}};
    if (argc < 3) {
        std::cerr << "usage: playback_cues_after_write_test FIXTURE_DIR CASE\n";
        return 2;
    }
    qputenv("SEABASS_IGNORE_REMOVABLE_MEDIA", "1");
    std::cout << std::unitbuf;
    g_fixture = pathFromUtf8(argv[1]);
    const std::string which = argv[2];
    const fs::path scratch = testing::scratchRoot() / ("playback_cues_after_write_" + which);
    fs::remove_all(scratch);
    fs::create_directories(scratch);
    testing::sandboxSeabassHome(scratch / "home");
    testing::sandboxSettings(scratch / "config");
    QCoreApplication app(argc, argv);
    for (const auto &[name, run] : cases) {
        if (name == which) {
            run();
            std::cout << "PASS " << which << "\n";
            return 0;
        }
    }
    std::cerr << "unknown case " << which << "\n";
    return 2;
}
