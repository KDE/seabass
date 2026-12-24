// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Align Cue Points, one cue at a time (#203): a cue placed on a beat of
// its own grid, the nearest or one or two either side, staged in the
// library's edit session like every other edit. On tests/fixtures/
// cue-offsets (seven click tracks, a click every 0.5 s from 1.000 s),
// through CueAlignmentController as the page drives it.
//
//   points  each listed cue says where it is, its beat, how far off, and
//           the beats around that beat a click can put it on
//   place   placeCue stages the track, unplaceCue takes it back; a beat
//           past two either side, a held row and a cue not listed are
//           refused with nothing staged
//   save    placed cues are where they were placed once saved, in
//           rekordbox's analysis and Engine's row; every other cue is as
//           it was
//   mixed   a track staged by its tick takes a placement on top, and
//           keeps its alignment when the placement is taken back
//   tick    the row's tick is its staging (#225): ticking stages,
//           unticking takes it back with any placement, a placed cue
//           ticks its row, Select All stages every row
//   refresh saved, what was written is off the list at once, before the
//           read that follows, and stays off it after; one the save left
//           alone stays listed
//   marked  a track left alone because the DJ set a cue on it meanwhile
//           is listed again and marked; Select All leaves it out until it
//           is ticked on its own (#425), after a discard and an undo too
//   playlist narrows the list only: Select All, Select None and the save
//           take in what it does not show//
// usage: cue_alignment_placement_test FIXTURE_DIR CASE

#include <QCoreApplication>
#include <QSignalSpy>
#include <QVariantList>
#include <QVariantMap>
#include <sqlite3.h>

#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <string>
#include <vector>

#include "gui/cue_alignment_controller.hpp"
#include "gui/edit/edit_session_registry.hpp"
#include "gui/edit/library_edit_session.hpp"
#include "gui/library_catalog_cache.hpp"
#include "gui/qt_path.hpp"
#include "infrastructure/engine/libdjinterop_engine_reader.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"
#include "infrastructure/rekordbox/rekordbox_cue_writer.hpp"
#include "nothing_else_running.hpp"
#include "progress_wait.hpp"
#include "scratch_path.hpp"

namespace fs = std::filesystem;
namespace testing = seabass::testing;
using seabass::pathFromUtf8;
using seabass::pathToUtf8;
using seabass::domain::CuePoint;
using seabass::domain::Track;
using seabass::gui::CueAlignmentController;
using seabass::gui::CueAlignmentListModel;
using seabass::gui::EditSessionRegistry;
using seabass::gui::LibraryEditSession;

namespace
{

fs::path g_fixture;

void check(bool ok, const std::string &what)
{
    if (!ok) {
        std::cerr << "FAIL: " << what << "\n";
        std::exit(1);
    }
    std::cout << "  ok: " << what << "\n";
}

bool closeTo(double a, double b, double within)
{
    return std::abs(a - b) <= within;
}

struct Stick
{
    fs::path root;
    QString pioneer() const { return seabass::gui::pathToQString(root / "PIONEER"); }
    QString engine() const { return seabass::gui::pathToQString(root / "Engine Library"); }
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

void waitIdle(CueAlignmentController &c)
{
    check(seabass::tests::waitUntil([&] { return !c.busy() && c.checked(); }), "the stick is measured");
    check(c.errorMessage().isEmpty(), "no error: " + c.errorMessage().toStdString());
}

int rowOf(CueAlignmentController &c, const QString &key)
{
    for (int i = 0; i < c.tracks()->count(); ++i) {
        if (c.tracks()->get(i).value(QStringLiteral("key")).toString() == key) {
            return i;
        }
    }
    return -1;
}

QVariantMap rowMap(CueAlignmentController &c, const QString &key)
{
    return c.tracks()->get(rowOf(c, key));
}

QVariantList pointsOf(CueAlignmentController &c, const QString &key)
{
    return rowMap(c, key).value(QStringLiteral("cuePoints")).toList();
}

QVariantMap firstPoint(CueAlignmentController &c, const QString &key)
{
    const QVariantList points = pointsOf(c, key);
    check(!points.isEmpty(), key.toStdString() + " lists its cues");
    return points.first().toMap();
}

LibraryEditSession *sessionOf(const Stick &stick)
{
    auto *registry = EditSessionRegistry::instance();
    return registry->sessionFor(registry->libraryIdForPath(stick.pioneer()));
}

void open(CueAlignmentController &c, const Stick &stick)
{
    c.setToleranceMs(100);
    c.scan(stick.pioneer(), stick.engine());
    waitIdle(c);
}

Track trackById(const std::vector<Track> &tracks, const std::string &id)
{
    for (const Track &track : tracks) {
        if (track.sourceId == id) {
            return track;
        }
    }
    check(false, "a track " + id + " on the stick");
    return {};
}

void testPoints()
{
    const Stick stick = copyStick("placement_points");
    CueAlignmentController c;
    open(c, stick);
    const QString key = QStringLiteral("rekordbox:102");
    check(rowOf(c, key) >= 0, "rekordbox:102 is listed");
    const QVariantMap row = rowMap(c, key);
    check(row.value(QStringLiteral("sourceId")).toString() == QStringLiteral("102"), "the row names its source id");
    check(!row.value(QStringLiteral("libraryPath")).toString().isEmpty(), "and its library");
    check(row.value(QStringLiteral("durationMs")).toDouble() > 0, "and its length");
    const QVariantList points = pointsOf(c, key);
    check(points.size() == 1, "one cue listed");
    const QVariantMap p = points[0].toMap();
    check(p.value(QStringLiteral("name")).toString() == QStringLiteral("Hot cue B"), "it is hot cue B");
    check(p.value(QStringLiteral("hot")).toBool() && p.value(QStringLiteral("hotCueNumber")).toInt() == 2,
          "a hot cue, number 2");
    const double off = p.value(QStringLiteral("offMs")).toDouble();
    check(off >= 1.5 && off <= 3, "2 ms late: " + std::to_string(off));
    const double position = p.value(QStringLiteral("positionMs")).toDouble();
    const double beat = p.value(QStringLiteral("beatMs")).toDouble();
    check(closeTo(position - beat, off, 0.01), "offset is position less beat");
    const QVariantList beats = p.value(QStringLiteral("beats")).toList();
    check(beats.size() == 5, "five beats around it");
    check(p.value(QStringLiteral("nearest")).toInt() == 2, "its own beat in the middle");
    check(closeTo(beats[2].toDouble(), beat, 0.001), "the middle one is its beat");
    for (int i = 1; i < beats.size(); ++i) {
        check(closeTo(beats[i].toDouble() - beats[i - 1].toDouble(), 500, 1), "half a second apart");
    }
    check(!p.value(QStringLiteral("placed")).toBool(), "not placed");
    check(p.value(QStringLiteral("targetMs")).toDouble() < 0, "nothing staged for it");
}

void testPlace()
{
    const Stick stick = copyStick("placement_place");
    CueAlignmentController c;
    open(c, stick);
    const QString key = QStringLiteral("rekordbox:102");
    const int row = rowOf(c, key);
    const int point = firstPoint(c, key).value(QStringLiteral("point")).toInt();

    check(!c.placeCue(row, point, 3), "three beats away is refused");
    check(!c.placeCue(row, point, -3), "and three before");
    check(!c.placeCue(row, point + 100, 0), "a cue not listed is refused");
    const int held = rowOf(c, QStringLiteral("engine:103"));
    check(held >= 0, "engine:103 is listed (held)");
    check(!c.placeCue(held, firstPoint(c, QStringLiteral("engine:103")).value("point").toInt(), 0),
          "a held row is refused");
    check(c.stagedCount() == 0, "nothing staged by a refusal");

    check(c.placeCue(row, point, 1), "one beat later is placed");
    check(c.stagedCount() == 1, "the track is staged");
    LibraryEditSession *session = sessionOf(stick);
    check(session && session->pendingCount() == 1, "one change in the session");
    QVariantMap p = firstPoint(c, key);
    const QVariantList beats = p.value(QStringLiteral("beats")).toList();
    check(rowMap(c, key).value(QStringLiteral("staged")).toBool(), "the row says staged");
    check(p.value(QStringLiteral("placed")).toBool() && p.value(QStringLiteral("placedBeats")).toInt() == 1,
          "the cue says placed one beat later");
    check(closeTo(p.value(QStringLiteral("targetMs")).toDouble(), beats[3].toDouble(), 0.001), "on the next beat");

    check(c.placeCue(row, point, -2), "placed again, two beats earlier");
    check(session->pendingCount() == 1, "still one change: re-staged, not added");
    p = firstPoint(c, key);
    check(closeTo(p.value(QStringLiteral("targetMs")).toDouble(), beats[0].toDouble(), 0.001), "two beats earlier");

    c.setToleranceMs(10);
    check(c.toleranceMs() == 100, "the tolerance holds while placed");

    c.unplaceCue(row, point);
    check(c.stagedCount() == 0, "taken back");
    check(session->pendingCount() == 0, "nothing left in the session");
    p = firstPoint(c, key);
    check(!p.value(QStringLiteral("placed")).toBool() && p.value(QStringLiteral("targetMs")).toDouble() < 0,
          "the cue is as listed");
}

void undoAndWait(const Stick &stick)
{
    LibraryEditSession *session = sessionOf(stick);
    QSignalSpy finished(session, &LibraryEditSession::saveFinished);
    session->undoLastSave();
    check(seabass::tests::waitUntil([&] { return !finished.isEmpty(); }), "the undo finished");
    const QVariantMap summary = finished.takeFirst().at(0).toMap();
    check(summary.value(QStringLiteral("error")).toString().isEmpty(),
          "undone without error: " + summary.value(QStringLiteral("error")).toString().toStdString());
}

void saveAndWait(const Stick &stick, int written = 2)
{
    LibraryEditSession *session = sessionOf(stick);
    // As the page's EditSessionHost tells it.
    session->setLibraryPaths(stick.pioneer(), stick.engine());
    QSignalSpy finished(session, &LibraryEditSession::saveFinished);
    session->save();
    check(seabass::tests::waitUntil([&] { return !finished.isEmpty(); }), "the save finished");
    const QVariantMap summary = finished.takeFirst().at(0).toMap();
    check(summary.value(QStringLiteral("error")).toString().isEmpty(),
          "saved without error: " + summary.value(QStringLiteral("error")).toString().toStdString());
    check(summary.value(QStringLiteral("written")).toInt() == written,
          std::to_string(written) + " written, said " + std::to_string(summary.value(QStringLiteral("written")).toInt()));
}

void testSave()
{
    const Stick stick = copyStick("placement_save");
    CueAlignmentController c;
    open(c, stick);
    const QString rkey = QStringLiteral("rekordbox:102");
    const QString ekey = QStringLiteral("engine:107");
    const QVariantMap rp = firstPoint(c, rkey);
    const QVariantMap ep = firstPoint(c, ekey);
    const double rMove = rp.value("beats").toList()[3].toDouble() - rp.value("positionMs").toDouble();
    const double eMove = ep.value("beats").toList()[1].toDouble() - ep.value("positionMs").toDouble();

    const std::vector<Track> rBefore =
        seabass::infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(stick.root / "PIONEER")).readAll();
    seabass::infrastructure::engine::LibdjinteropEngineReader engineReader(pathToUtf8(stick.root / "Engine Library"));
    engineReader.setCorrectMp3CueTiming(false);
    const std::vector<Track> eBefore = engineReader.readAll();

    check(c.placeCue(rowOf(c, rkey), rp.value("point").toInt(), 1), "rekordbox's hot cue B one beat later");
    check(c.placeCue(rowOf(c, ekey), ep.value("point").toInt(), -1), "Engine's pad 1 one beat earlier");
    saveAndWait(stick);

    const std::vector<Track> rAfter =
        seabass::infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(stick.root / "PIONEER")).readAll();
    seabass::infrastructure::engine::LibdjinteropEngineReader engineAfterReader(pathToUtf8(stick.root / "Engine Library"));
    engineAfterReader.setCorrectMp3CueTiming(false);
    const std::vector<Track> eAfter = engineAfterReader.readAll();

    const auto compareCues = [](const Track &before, const Track &after, bool hot, int number, double move,
                                const std::string &what) {
        check(before.cues.size() == after.cues.size(), what + ": no cue lost or gained");
        int moved = 0;
        for (std::size_t i = 0; i < before.cues.size(); ++i) {
            const CuePoint &was = before.cues[i];
            const CuePoint &is = after.cues[i];
            const double delta = is.positionMs - was.positionMs;
            if (std::abs(delta) > 0.6) {
                ++moved;
                check((was.kind == CuePoint::Kind::Hot) == hot && was.hotCueNumber == number,
                      what + ": only the placed cue moved");
                check(closeTo(delta, move, 1.5), what + ": moved by " + std::to_string(delta) + ", placed "
                                                  + std::to_string(move));
            }
            check(is.color == was.color, what + ": colour kept");
        }
        check(moved == 1, what + ": one cue moved");
    };
    compareCues(trackById(rBefore, "102"), trackById(rAfter, "102"), true, 2, rMove, "rekordbox 102");
    compareCues(trackById(eBefore, "107"), trackById(eAfter, "107"), true, 1, eMove, "engine 107");
}

void testMixed()
{
    const Stick stick = copyStick("placement_mixed");
    CueAlignmentController c;
    open(c, stick);
    const QString key = QStringLiteral("rekordbox:102");
    const int row = rowOf(c, key);
    c.setTicked(row, true);
    check(c.stagedCount() == 1, "ticking staged it");
    QVariantMap p = firstPoint(c, key);
    const QVariantList beats = p.value("beats").toList();
    check(closeTo(p.value("targetMs").toDouble(), beats[2].toDouble(), 0.001), "staged onto its own beat");
    check(!p.value("placed").toBool(), "by its tick, not placed");

    check(c.placeCue(row, p.value("point").toInt(), 1), "placed one beat later on top");
    LibraryEditSession *session = sessionOf(stick);
    check(session->pendingCount() == 1, "one change");
    p = firstPoint(c, key);
    check(closeTo(p.value("targetMs").toDouble(), beats[3].toDouble(), 0.001), "the placement wins");

    c.unplaceCue(row, p.value("point").toInt());
    check(c.stagedCount() == 1 && session->pendingCount() == 1, "still staged by its tick");
    p = firstPoint(c, key);
    check(closeTo(p.value("targetMs").toDouble(), beats[2].toDouble(), 0.001), "back onto its own beat");

    c.unstage();
    check(c.stagedCount() == 0 && session->pendingCount() == 0, "Unstage takes it all back");
}

// #225: the row's tick is its staging. Ticking stages its listed cues
// onto their beats, unticking takes them back with any placement, a
// placed cue ticks its row, and ticking all stages every row that can be.
void testTick()
{
    const Stick stick = copyStick("placement_tick");
    CueAlignmentController c;
    open(c, stick);
    const QString key = QStringLiteral("rekordbox:102");
    const int row = rowOf(c, key);
    LibraryEditSession *session = nullptr;

    c.setTicked(row, true);
    session = sessionOf(stick);
    check(session != nullptr, "a session");
    check(c.stagedCount() == 1 && session->pendingCount() == 1, "ticking stages the row");
    check(rowMap(c, key).value("ticked").toBool() && rowMap(c, key).value("staged").toBool(), "ticked and staged");
    QVariantMap p = firstPoint(c, key);
    check(closeTo(p.value("targetMs").toDouble(), p.value("beatMs").toDouble(), 0.001), "onto its own beat");

    c.setTicked(row, false);
    check(c.stagedCount() == 0 && session->pendingCount() == 0, "unticking takes it back");
    check(!rowMap(c, key).value("ticked").toBool(), "and unticks it");

    check(c.placeCue(row, p.value("point").toInt(), 1), "a cue placed");
    check(rowMap(c, key).value("ticked").toBool(), "ticks its row");
    check(c.tickedCount() == 1 && c.stagedCount() == 1, "counted once");
    c.setTicked(row, false);
    check(c.stagedCount() == 0 && session->pendingCount() == 0, "unticking takes the placement back too");
    p = firstPoint(c, key);
    check(!p.value("placed").toBool() && p.value("targetMs").toDouble() < 0, "the cue is as listed");

    c.tickAll(true);
    check(c.stagedCount() == c.tickableCount() && c.tickableCount() == 3, "every row that can be is staged");
    check(session->pendingCount() == 3, "one change a row");
    check(c.tickedCount() == 3, "and ticked");
    c.unstage();
    check(c.stagedCount() == 0 && c.tickedCount() == 0 && session->pendingCount() == 0, "Select None takes all back");
}

// Saved, the list is read again: what was aligned is no longer on it, and
// what is left is as it was.
void testRefresh()
{
    const Stick stick = copyStick("placement_refresh");
    CueAlignmentController c;
    open(c, stick);
    const int listed = c.tracks()->count();
    c.tickAll(true);
    QStringList aligned;
    int points = 0;
    for (int i = 0; i < listed; ++i) {
        const QVariantMap row = c.tracks()->get(i);
        if (row.value(QStringLiteral("staged")).toBool()) {
            aligned << row.value(QStringLiteral("key")).toString();
            points += row.value(QStringLiteral("offCount")).toInt();
        }
    }
    check(aligned.size() == 3, "three rows staged");
    saveAndWait(stick, points);
    // Before the read after the save is in: its place then is not where
    // the cue is now.
    check(c.busy(), "the stick is being read again");
    for (const QString &key : std::as_const(aligned)) {
        check(rowOf(c, key) < 0, key.toStdString() + " is off the list at once");
    }
    c.cancelScan();
    check(c.tracks()->count() == listed - aligned.size(), "and stays off it when that read is cancelled");
    c.scan(stick.pioneer(), stick.engine());
    waitIdle(c);
    for (const QString &key : std::as_const(aligned)) {
        check(rowOf(c, key) < 0, key.toStdString() + " is off the list");
    }
    check(c.tracks()->count() == listed - aligned.size(), "the others stay");
    check(c.stagedCount() == 0 && c.tickedCount() == 0, "nothing staged or ticked");
}

void testMarked()
{
    const Stick stick = copyStick("placement_marked");
    CueAlignmentController c;
    open(c, stick);
    const QString key = QStringLiteral("rekordbox:102");
    const auto marked = [&c](const QString &which) {
        return rowMap(c, which).value(QStringLiteral("changedSinceChosen")).toBool();
    };
    check(c.tickableCount() == 3 && !marked(key), "three rows to tick, none marked");
    c.setTicked(rowOf(c, key), true);
    check(c.stagedCount() == 1, "one is staged");

    // The DJ sets a hot cue on that track, two beats before the one it
    // has, with the stick out.
    const double onBeat = firstPoint(c, key).value(QStringLiteral("beats")).toList()[0].toDouble();
    const std::string pioneer = pathToUtf8(stick.root / "PIONEER");
    const Track before = trackById(seabass::infrastructure::rekordbox::KaitaiRekordboxReader(pioneer).readAll(), "102");
    std::vector<CuePoint> cues = before.cues;
    CuePoint added;
    added.kind = CuePoint::Kind::Hot;
    added.hotCueNumber = 6;
    added.positionMs = std::round(onBeat);
    for (const CuePoint &cue : cues) {
        check(cue.kind != CuePoint::Kind::Hot || cue.hotCueNumber != added.hotCueNumber, "a pad the track does not use");
    }
    cues.push_back(added);
    seabass::infrastructure::rekordbox::RekordboxCueWriter(pioneer).writeCuesToAnalysisFile(before.analysisFile, cues);
    seabass::gui::LibraryCatalogCache::instance().invalidateEveryCatalogOn(pathToUtf8(stick.root));

    saveAndWait(stick, 0);
    waitIdle(c);
    check(rowOf(c, key) >= 0, "the track left alone is listed again");
    check(marked(key), "and marked as changed since it was chosen");
    check(!rowMap(c, key).value(QStringLiteral("ticked")).toBool() && c.stagedCount() == 0, "not ticked");
    check(c.tickableCount() == 2, "Select All has two left to tick");

    c.tickAll(true);
    check(c.stagedCount() == 2 && !rowMap(c, key).value(QStringLiteral("staged")).toBool(), "and leaves the marked one");
    check(marked(key), "which keeps its mark");

    // Discarded, the mark is still there, and Select All leaves it again.
    sessionOf(stick)->discard();
    check(c.stagedCount() == 0 && marked(key) && c.tickableCount() == 2, "a discard leaves the mark");
    c.tickAll(true);
    check(c.stagedCount() == 2 && marked(key), "and Select All the marked one after it");

    // The others saved and that undone: the stick is as it was before that
    // save, with the DJ's hot cue on it.
    int points = 0;
    for (int i = 0; i < c.tracks()->count(); ++i) {
        const QVariantMap row = c.tracks()->get(i);
        points += row.value(QStringLiteral("staged")).toBool() ? row.value(QStringLiteral("offCount")).toInt() : 0;
    }
    saveAndWait(stick, points);
    waitIdle(c);
    check(rowOf(c, key) >= 0 && marked(key), "still marked after a save of the others");
    undoAndWait(stick);
    waitIdle(c);
    check(rowOf(c, key) >= 0 && marked(key), "an undo leaves the mark");
    check(c.tickableCount() == 2 && c.stagedCount() == 0, "Select All has the two others again");
    c.tickAll(true);
    check(c.stagedCount() == 2 && !rowMap(c, key).value(QStringLiteral("staged")).toBool(),
          "and leaves the marked one after the undo");

    c.setTicked(rowOf(c, key), true);
    check(c.stagedCount() == 3 && !marked(key) && c.tickableCount() == 3, "ticked on its own, it is chosen again");
    sessionOf(stick)->discard();
    check(c.stagedCount() == 0 && c.tickableCount() == 3, "discarded, all three are there to tick");
}

// The playlist chosen narrows what is shown, not what is ticked or saved.
void testPlaylist()
{
    const Stick stick = copyStick("placement_playlist");
    // The fixture's one playlist holds every track: one listed track taken
    // out of it in Engine, so that it holds only part of the list.
    sqlite3 *db = nullptr;
    check(sqlite3_open(pathToUtf8(stick.root / "Engine Library" / "Database2" / "m.db").c_str(), &db) == SQLITE_OK,
          "the Engine library opens");
    const int done = sqlite3_exec(db, "DELETE FROM PlaylistEntity WHERE trackId = 107", nullptr, nullptr, nullptr);
    check(done == SQLITE_OK && sqlite3_changes(db) == 1, "a track out of the playlist");
    sqlite3_close(db);
    CueAlignmentController c;
    open(c, stick);
    const int all = c.tracks()->count();
    for (const QString &name : c.playlistNames()) {
        std::cout << "  playlist: " << name.toStdString() << " " << c.playlistTrackCounts().value(name).toInt() << "\n";
    }
    check(!c.playlistNames().isEmpty(), "the listed tracks' playlists are offered");
    QString some;
    for (const QString &name : c.playlistNames()) {
        const int count = c.playlistTrackCounts().value(name).toInt();
        if (count > 0 && count < all) {
            some = name;
        }
    }
    check(!some.isEmpty(), "one of them holds only part of the list");
    c.setPlaylistName(some);
    check(c.tracks()->count() == c.playlistTrackCounts().value(some).toInt() && c.tracks()->count() == all - 1
              && rowOf(c, QStringLiteral("engine:107")) < 0,
          "its tracks are listed, the one out of it is not");
    c.tickAll(true);
    const int ticked = c.stagedCount();
    check(ticked > 1 && ticked == c.tickableCount() && ticked == c.tickedCount(), "Select All ticks every track");
    check(c.hiddenTickedCount() == 1, "the one not shown with them, and says so");
    check(sessionOf(stick)->pendingCount() == ticked, "all of them to be saved");
    c.setPlaylistName({});
    check(c.tracks()->count() == all && c.hiddenTickedCount() == 0, "All tracks lists every one again");
    check(c.tracks()->get(rowOf(c, QStringLiteral("engine:107"))).value("ticked").toBool(),
          "the one not shown has its tick");
    check(c.tickedCount() == ticked, "and no tick is lost");
    c.setPlaylistName(some);
    c.tickAll(false);
    check(c.stagedCount() == 0 && c.hiddenTickedCount() == 0 && sessionOf(stick)->pendingCount() == 0,
          "Select None unticks those not shown too");
    c.tickAll(true);
    int written = 0;
    const auto conn = QObject::connect(sessionOf(stick), &LibraryEditSession::changeApplied,
                                       [&](const QString &id) { written += id == QStringLiteral("align-cues:engine:107"); });
    saveAndWait(stick, ticked);
    QObject::disconnect(conn);
    check(written == 1, "Align writes the one not shown as well");
    waitIdle(c);
}

}  // namespace

int main(int argc, char **argv)
{
    seabass::tests::assumeNothingElseRunning();
    if (argc < 3) {
        std::cerr << "usage: cue_alignment_placement_test FIXTURE_DIR points|place|save|mixed|tick|refresh|marked|playlist\n";
        return 2;
    }
    qputenv("SEABASS_IGNORE_REMOVABLE_MEDIA", "1");
    std::cout << std::unitbuf;
    g_fixture = pathFromUtf8(argv[1]);
    const std::string which = argv[2];
    const fs::path scratch = testing::scratchRoot() / ("cue_alignment_placement_" + which);
    fs::remove_all(scratch);
    fs::create_directories(scratch);
    testing::sandboxSeabassHome(scratch / "home");
    testing::sandboxSettings(scratch / "config");
    QCoreApplication app(argc, argv);
    if (which == "points") {
        testPoints();
    } else if (which == "place") {
        testPlace();
    } else if (which == "save") {
        testSave();
    } else if (which == "mixed") {
        testMixed();
    } else if (which == "tick") {
        testTick();
    } else if (which == "refresh") {
        testRefresh();
    } else if (which == "marked") {
        testMarked();
    } else if (which == "playlist") {
        testPlaylist();
    } else {
        std::cerr << "unknown case " << which << "\n";
        return 2;
    }
    std::cout << "PASS " << which << "\n";
    return 0;
}
