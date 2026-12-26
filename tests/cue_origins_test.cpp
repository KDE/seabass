// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Where the DJ first put every cue (#192): the record a cue-moving path
// writes before it moves a cue (domain/cue_origins.hpp), its file on the
// stick (infrastructure/local/cue_origins_file.hpp), and the writes of
// the paths that move cues, through the save loop, on a scratch copy of
// tests/fixtures/cue-offsets.
//
//   first-wins       two moves, then a restore: the first place, with its
//                    colour, name, loop length and kind
//   player-edit      a cue the DJ moved on a player between two moves: that
//                    place is the new first one, and a restore before the
//                    second move leaves the DJ's place alone
//   unmoved          a write that moves nothing records nothing
//   before-by-dat    where the hot cues stood before a restore onto a set
//                    whose .EXT was gone, told from the .DAT against the
//                    .DAT list the backup kept (#377): rekordbox's own
//                    offset between the files cancels
//   file             the file's round trip, a damaged file refused, the
//                    store's hook called before the write
//   align-rekordbox  Align Cue Points on a DeviceLibrary row writes the
//                    record before the cues: two moves, a player edit, the
//                    restore from what the stick holds
//   align-engine     the same on an Engine row, on Engine's own timeline
//   continue-only    a move onto a place Seabass knows from elsewhere
//                    (Restore original analysis) continues the lines that
//                    left the cues where they are and starts none
//   align-onelibrary the same as align-rekordbox on a OneLibrary row with
//                    analysis files of its own, its lines "onelibrary:<its
//                    analysis file>"
//   read-back        a record that does not read back as written is put
//                    back as it was (or taken away again), and keep() throws
//   align-refused    a folder where the record goes: Align leaves the track
//                    alone, cues untouched, and the summary says so
//   align-damaged    a damaged record: moved aside, a new one started, the
//                    cue moved, and the summary says so
//   shard            three records in one file: one damaged is set aside
//                    alone; a file damaged whole is set aside whole; an I/O
//                    error is not damage; set-aside names run out at 100
//   align-unreadable an I/O error reading the record: the track is left
//                    alone, nothing set aside
//   put-back-rekordbox  every cue of a DeviceLibrary row aligned, then put
//                    back one line at a time through PutBackCuesChange: the
//                    cue back at its first place, the line continued by
//                    "put-back" and standing Back, the others still Away;
//                    then the rest, and Undo Last Save
//   put-back-engine  the same on an Engine row, on Engine's own timeline
//   put-back-moved-since a cue moved on a player after the page read it:
//                    the row is left alone, cues and record byte for byte,
//                    and the line stands MovedSince
//   time-align DIR   (by hand, not a ctest) Align every DeviceLibrary row
//                    with cues of the stick copy at DIR in one save, timed
//
// One ctest per case: the case is the first argument.

// syncs may do nothing: the count printed is of writes asked for

#include <QCoreApplication>
#include <QProcess>
#include <QProcessEnvironment>
#include <QString>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

#include "application/ports/cancellation_token.hpp"
#include "application/ports/progress_reporter.hpp"
#include "domain/cue_origins.hpp"
#include "domain/duplicate_cleanup.hpp"
#include "domain/library_consistency.hpp"
#include "domain/local_restore.hpp"
#include "domain/metadata_restore.hpp"
#include "domain/sync_planning.hpp"
#include "domain/track.hpp"
#include "gui/edit/changes/add_cue_change.hpp"
#include "gui/edit/changes/change_helpers.hpp"
#include "gui/edit/format_write_session.hpp"
#include "gui/edit/changes/align_cues_change.hpp"
#include "gui/edit/changes/cleanup_group_change.hpp"
#include "gui/edit/changes/copy_cues_change.hpp"
#include "gui/edit/changes/merge_cues_change.hpp"
#include "gui/edit/changes/repair_issue_change.hpp"
#include "gui/edit/changes/restore_metadata_change.hpp"
#include "gui/edit/changes/sync_plan_change.hpp"
#include "gui/edit/changes/cue_origins_save.hpp"
#include "gui/edit/changes/put_back_cues_change.hpp"
#include "gui/edit/changes/remove_junk_cue_change.hpp"
#include "gui/edit/changes/restore_backups_change.hpp"
#include "gui/edit/save_context.hpp"
#include "gui/edit/save_loop.hpp"
#include "gui/library_catalog_cache.hpp"
#include "gui/qt_path.hpp"
#include "infrastructure/backup/interrupted_save.hpp"
#include "infrastructure/backup/stick_locks.hpp"
#include "infrastructure/engine/libdjinterop_engine_cue_writer.hpp"
#include "infrastructure/engine/libdjinterop_engine_reader.hpp"
#include "infrastructure/local/cue_origins_file.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "infrastructure/onelibrary/onelibrary_reader.hpp"
#include "infrastructure/rekordbox/anlz_cue_codec.hpp"
#include "infrastructure/rekordbox/anlz_file.hpp"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"
#include "infrastructure/rekordbox/pdb_lookup.hpp"
#include "infrastructure/rekordbox/pdb_row_writer.hpp"
#include "infrastructure/rekordbox/anlz_source_for_root.hpp"
#include "infrastructure/rekordbox/rekordbox_cue_writer.hpp"
#include "dressed_cues.hpp"
#include "hang_limit.hpp"
#include "onelibrary_rows_fixture.hpp"
#include "scratch_path.hpp"

// After the project headers: sqlcipher_dyn.hpp names SQLITE_OK itself.
#include <sqlite3.h>

using namespace seabass;
using namespace seabass::gui;
using domain::CueOrigin;
using domain::CueOrigins;
using domain::CuePoint;
using domain::Track;
namespace fs = std::filesystem;
namespace local = seabass::infrastructure::local;

namespace
{

int failures = 0;

void check(bool ok, const std::string &what)
{
    if (!ok) {
        std::cerr << "FAIL: " << what << "\n";
        ++failures;
    }
}

bool closeTo(double a, double b)
{
    return std::abs(a - b) <= domain::CueOriginWithinMs / 2;
}

std::string describe(const std::vector<CuePoint> &cues)
{
    std::string out = "[";
    for (const CuePoint &cue : cues) {
        out += std::string(cue.kind == CuePoint::Kind::Hot ? " hot " + std::to_string(cue.hotCueNumber) : " memory")
            + "@" + std::to_string(cue.positionMs)
            + (cue.isLoop ? "-" + std::to_string(cue.loopEndMs) : std::string()) + " '" + cue.color + "' '"
            + cue.comment + "'";
    }
    return out + " ]";
}

std::string describe(const CueOrigins &record)
{
    std::string out = "{" + record.pathKey;
    for (const CueOrigin &line : record.cues) {
        out += " " + line.library + ":" + (line.origin.kind == CuePoint::Kind::Hot ? "hot" : "memory")
            + std::to_string(line.origin.hotCueNumber) + " origin " + std::to_string(line.origin.positionMs)
            + " last " + std::to_string(line.lastMs) + " by " + line.movedBy;
    }
    return out + " }";
}

CuePoint hot(int pad, double ms, std::string colour = {}, std::string name = {})
{
    CuePoint cue;
    cue.kind = CuePoint::Kind::Hot;
    cue.hotCueNumber = pad;
    cue.positionMs = ms;
    cue.color = std::move(colour);
    cue.comment = std::move(name);
    return cue;
}

CuePoint loop(int pad, double startMs, double endMs)
{
    CuePoint cue = hot(pad, startMs, "#00FF00", "Loop");
    cue.isLoop = true;
    cue.loopEndMs = endMs;
    return cue;
}

CuePoint memory(double ms, std::string name = {})
{
    CuePoint cue;
    cue.kind = CuePoint::Kind::Memory;
    cue.positionMs = ms;
    cue.comment = std::move(name);
    return cue;
}

std::vector<CuePoint> movedBy(std::vector<CuePoint> cues, double deltaMs)
{
    for (CuePoint &cue : cues) {
        cue.positionMs += deltaMs;
        if (cue.isLoop) {
            cue.loopEndMs += deltaMs;
        }
    }
    return cues;
}

// Every field the restore promises: kind, pad, start, loop and its end,
// colour, name.
bool exactly(const CuePoint &a, const CuePoint &b)
{
    return a.kind == b.kind && a.hotCueNumber == b.hotCueNumber && closeTo(a.positionMs, b.positionMs)
        && a.isLoop == b.isLoop && (!a.isLoop || closeTo(a.loopEndMs, b.loopEndMs)) && a.color == b.color
        && domain::withoutTrailingNuls(a.comment) == domain::withoutTrailingNuls(b.comment);
}

bool exactly(const std::vector<CuePoint> &a, const std::vector<CuePoint> &b)
{
    if (a.size() != b.size()) {
        return false;
    }
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (!exactly(a[i], b[i])) {
            return false;
        }
    }
    return true;
}

// ---- the rule ---------------------------------------------------------------

// Two moves of every kind of cue, then a restore: each cue back at the
// place it had before the first move, with its colour, name, loop length
// and kind, whatever the second move did.
void firstWins()
{
    const std::vector<CuePoint> dj = {hot(1, 1000.0, "#FF0000", "Drop"), memory(2000.0, "Intro"), loop(2, 3000.0, 5000.0)};
    std::vector<CuePoint> first = movedBy(dj, 4.0);
    // The move a writer may make: a rekordbox cue encoded afresh loses its
    // name; the record still has it.
    first[0].comment.clear();
    first[0].bareSeabassEntry = true;
    const CueOrigins once = domain::withCueMoves(CueOrigins{"key", "/Contents/a.mp3", {}}, "rekordbox", dj, first,
                                                 "align-cues", 100);
    check(once.cues.size() == 3, "one line per moved cue after the first move: " + describe(once));
    const std::vector<CuePoint> second = movedBy(first, 7.0);
    const CueOrigins twice = domain::withCueMoves(once, "rekordbox", first, second, "cue-offset", 200);
    check(twice.cues.size() == 3, "the second move adds no line: " + describe(twice));
    for (const CueOrigin &line : twice.cues) {
        check(line.movedBy == "align-cues" && line.firstUnix == 100 && line.lastUnix == 200,
              "the first path and time stay, the last time is the second's: " + describe(twice));
    }
    const domain::CueOriginsRestore back = domain::restoredCues(twice, "rekordbox", second);
    check(back.restored == 3, "all three go back: " + std::to_string(back.restored));
    check(exactly(back.cues, dj), "the first places, exactly: " + describe(back.cues) + " against " + describe(dj));
    // Another library's lines are not this one's, nor another analysis
    // file's of the same library.
    const domain::CueOriginsRestore engine = domain::restoredCues(twice, "engine", second);
    check(engine.restored == 0 && exactly(engine.cues, second), "Engine's cues are not put back by rekordbox's lines");
    const CueOrigins qualified = domain::withCueMoves(CueOrigins{"key", "/Contents/a.mp3", {}},
                                                      "rekordbox:pioneer/usbanlz/p001/a/anlz0000.dat", dj, first,
                                                      "align-cues", 100);
    const domain::CueOriginsRestore other =
        domain::restoredCues(qualified, "rekordbox:pioneer/usbanlz/p002/b/anlz0000.dat", first);
    check(other.restored == 0, "another analysis file's cues are not put back by these lines");
    check(domain::restoredCues(qualified, "rekordbox:pioneer/usbanlz/p001/a/anlz0000.dat", first).restored == 3,
          "the lines' own analysis file's are");
}

// The DJ moved the hot cue on a player after Seabass's first move: that
// place is the DJ's. A restore then leaves it there, and a second move of
// Seabass's records it as the new first place.
void playerEdit()
{
    const std::vector<CuePoint> dj = {hot(1, 1000.0, "#FF0000", "Drop"), memory(2000.0)};
    const std::vector<CuePoint> aligned = movedBy(dj, 4.0);
    const CueOrigins once = domain::withCueMoves(CueOrigins{"key", "/Contents/a.mp3", {}}, "engine", dj, aligned,
                                                 "align-cues", 100);
    std::vector<CuePoint> played = aligned;
    played[0].positionMs = 1500.0;  // moved on the player
    const domain::CueOriginsRestore untouched = domain::restoredCues(once, "engine", played);
    check(closeTo(untouched.cues[0].positionMs, 1500.0),
          "a restore leaves the cue the DJ moved since: " + describe(untouched.cues));
    check(closeTo(untouched.cues[1].positionMs, 2000.0), "and puts the other back: " + describe(untouched.cues));
    check(untouched.restored == 1, "one goes back: " + std::to_string(untouched.restored));

    const std::vector<CuePoint> again = movedBy(played, 3.0);
    const CueOrigins twice = domain::withCueMoves(once, "engine", played, again, "align-cues", 200);
    const domain::CueOriginsRestore back = domain::restoredCues(twice, "engine", again);
    check(closeTo(back.cues[0].positionMs, 1500.0),
          "the player's place is the new first one: " + describe(back.cues) + " from " + describe(twice));
    check(back.cues[0].color == "#FF0000" && back.cues[0].comment == "Drop", "with its colour and name");
    check(closeTo(back.cues[1].positionMs, 2000.0), "the memory cue keeps its first place: " + describe(back.cues));
    // The older line stays as history: nothing is lost.
    bool history = false;
    for (const CueOrigin &line : twice.cues) {
        history = history || (line.origin.kind == CuePoint::Kind::Hot && closeTo(line.origin.positionMs, 1000.0));
    }
    check(history, "the first line of the hot cue is still in the record: " + describe(twice));
}

// rekordbox has every pad of one real track 52 ms apart between the .DAT
// and the .EXT: the backup's cues are the .EXT's, its .DAT list the .DAT's.
void beforeByDat()
{
    const std::vector<CuePoint> written = {hot(1, 1000.0), hot(2, 4000.0), memory(2000.0), loop(3, 6000.0, 8000.0),
                                           hot(4, 9000.0), hot(5, 10000.0)};
    const std::vector<CuePoint> datAtBackup = {hot(1, 1052.0), hot(2, 4052.0), memory(2052.0), loop(3, 6052.0, 8052.0),
                                               hot(4, 9052.0)};
    // Since the backup: pad 2 moved on a player, the loop's end too, the
    // memory cue as well; pad 1 only half a millisecond.
    std::vector<CuePoint> datNow = datAtBackup;
    datNow[0].positionMs += 0.5;
    datNow[1].positionMs += 1500.0;
    datNow[2].positionMs += 700.0;
    datNow[3].loopEndMs += 250.0;
    const std::vector<CuePoint> before = domain::placesBeforeByDat(written, datNow, datAtBackup);
    check(before.size() == written.size(), "before-by-dat: every written cue: " + describe(before));
    check(exactly(before[0], written[0]), "before-by-dat: rekordbox's 52 ms is no move: " + describe(before));
    check(closeTo(before[1].positionMs, 5500.0) && before[1].hotCueNumber == 2,
          "before-by-dat: the pad moved on a player stood where the player put it: " + describe(before));
    check(exactly(before[2], written[2]), "before-by-dat: a memory cue is not told by the .DAT: " + describe(before));
    check(closeTo(before[3].positionMs, 6000.0) && closeTo(before[3].loopEndMs, 8250.0),
          "before-by-dat: a loop whose end moved: " + describe(before));
    check(exactly(before[4], written[4]) && exactly(before[5], written[5]),
          "before-by-dat: a pad the .DAT has as it was, or one no list has: " + describe(before));
    // A cue written where the .DAT has it now (a start cue the stick
    // keeps) stands there.
    std::vector<CuePoint> kept = written;
    kept[1].positionMs = datNow[1].positionMs;
    check(exactly(domain::placesBeforeByDat(kept, datNow, datAtBackup)[1], kept[1]),
          "before-by-dat: a cue written where the .DAT has it is no move");
    // Two of a pad in a list: nothing to tell which.
    std::vector<CuePoint> twice = datNow;
    twice.push_back(hot(2, 7000.0));
    check(exactly(domain::placesBeforeByDat(written, twice, datAtBackup)[1], written[1]),
          "before-by-dat: a pad a list holds twice is told nothing");
    // Through the rule: one line, the player's place, nothing for the 52 ms.
    const CueOrigins record = domain::withCueMoves(CueOrigins{"key", "/Contents/a.mp3", {}}, "rekordbox", before,
                                                   written, "restore-metadata", 100);
    check(record.cues.size() == 2 && closeTo(record.cues[0].origin.positionMs, 5500.0),
          "before-by-dat: lines for the pad and the loop the player moved, none else: " + describe(record));
}

void unmoved()
{
    const std::vector<CuePoint> cues = {hot(1, 1000.0), memory(2000.0)};
    const CueOrigins record = domain::withCueMoves(CueOrigins{"key", "/Contents/a.mp3", {}}, "rekordbox", cues,
                                                   movedBy(cues, 0.4), "align-cues", 100);
    check(record.cues.empty(), "a move within a millisecond is no move: " + describe(record));
}

// Restore original analysis moves cues back to where Analyse again found
// them: the line Analyse again started is continued (its last place is
// the first one again), and a cue no line knows starts none, since the
// place it goes to is not the DJ's for all this change can tell.
void continueOnly()
{
    const std::vector<CuePoint> dj = {hot(1, 1000.0, "#FF0000", "Drop"), hot(2, 4000.0)};
    std::vector<CuePoint> analysed = movedBy(dj, 30.0);
    const CueOrigins once = domain::withCueMoves(CueOrigins{"key", "/Contents/a.mp3", {}}, "rekordbox",
                                                 {dj[0]}, {analysed[0]}, "analyse-again", 100);
    check(once.cues.size() == 1, "Analyse again recorded pad 1 only: " + describe(once));
    const CueOrigins back = domain::withCueMoves(once, "rekordbox", analysed, dj, "restore-analysis", 200,
                                                 domain::CueOriginLines::ContinueOnly);
    check(back.cues.size() == 1, "the restore starts no line for pad 2: " + describe(back));
    check(back.cues.size() == 1 && closeTo(back.cues[0].lastMs, 1000.0) && closeTo(back.cues[0].origin.positionMs, 1000.0)
              && back.cues[0].movedBy == "analyse-again" && back.cues[0].lastUnix == 200,
          "pad 1's line: last place the first one again: " + describe(back));
}

// A name and a colour the DJ gave after the record was written are theirs
// (#261), in every library; what Seabass lost goes back; and where nothing
// says who gave them, the line says what it would replace.
void djLook()
{
    const CueOrigins none{"key", "/Contents/a.mp3", {}};
    const std::vector<CuePoint> first{hot(1, 1000.0, "#FF0000", "1.1Bars")};
    const std::vector<CuePoint> typed{hot(1, 1000.0, "#00FF00", "Gr\xc3\xb6\xc3\x9f" "e")};
    const auto movedAs = [&](const std::string &library, const std::string &by, const std::string &then) {
        return domain::withCueMoves(domain::withCueMoves(none, library, first, movedBy(first, 30.0), by, 1), library,
                                    movedBy(first, 30.0), first, then, 2);
    };
    for (const std::string library : {"rekordbox:a", "onelibrary:a", "engine"}) {
        for (const auto &[by, then] : {std::pair<std::string, std::string>{"analyse-again", "restore-analysis"},
                                       {"sync", "put-back"}, {"sync", "restore-metadata"}}) {
            const std::string what = library + ", " + by + " and " + then + ": ";
            const CueOrigins record = movedAs(library, by, then);
            check(domain::restoredCues(record, library, typed).restored == 0, what + "nothing to put back");
            const auto states = domain::cueOriginStandings(record, library, typed);
            check(states.size() == 1 && states.front().standing == domain::CueOriginStanding::Back, what + "not offered");
        }
        const CueOrigins aligned = domain::withCueMoves(none, library, first, movedBy(first, 30.0), "align-cues", 1);
        const auto back = domain::restoredCues(aligned, library, movedBy(typed, 30.0));
        check(back.restored == 1 && exactly(back.cues, typed), library + ": put back, the DJ's name and colour stay: "
                                                                   + describe(back.cues));

        // Written by Sync or Copy Cues: nothing says whose the colour is,
        // nor, on Engine, the name, an empty one neither. The place goes
        // back and they stay; asked for, they go back too.
        const bool engine = library == "engine";
        const auto both = [](std::size_t) { return domain::CueOriginLook{true, true}; };
        for (const std::string by : {"sync", "copy-cues"}) {
            const CueOrigins synced = domain::withCueMoves(none, library, first, movedBy(first, 30.0), by, 1);
            for (const auto &now : {typed, std::vector<CuePoint>{hot(1, 1000.0)}}) {
                const std::string what = library + ", " + by + ", now '" + now.front().comment + "': ";
                const auto states = domain::cueOriginStandings(synced, library, movedBy(now, 30.0));
                check(states.size() == 1 && states.front().standing == domain::CueOriginStanding::Away
                          && states.front().changes && states.front().offersColour && states.front().offersName == engine
                          && exactly({states.front().back}, now),
                      what + "the place, with the rest offered apart");
                const auto place = domain::restoredCues(synced, library, movedBy(now, 30.0));
                check(place.restored == 1 && exactly(place.cues, now), what + "the place alone: " + describe(place.cues));
                const auto all = domain::restoredCues(synced, library, movedBy(now, 30.0), {}, both);
                check(all.restored == 1 && all.cues.front().color == "#FF0000"
                          && all.cues.front().comment == (engine ? "1.1Bars" : now.front().comment),
                      what + "asked for: " + describe(all.cues));
                // At its first place there is only the rest to offer.
                const CueOrigins home = domain::withCueMoves(synced, library, movedBy(first, 30.0), first, by, 2);
                const auto there = domain::cueOriginStandings(home, library, now);
                check(there.size() == 1 && there.front().standing == domain::CueOriginStanding::Away
                          && !there.front().changes && there.front().offersColour,
                      what + "at its first place, the rest is offered");
                check(domain::restoredCues(home, library, now).restored == 0, what + "and nothing else goes back");
            }
        }
        // A name and colour Restore Metadata itself replaced are offered.
        const CueOrigins replaced = domain::withCueMoves(none, library, first, movedBy(typed, 30.0), "restore-metadata", 1);
        auto states = domain::cueOriginStandings(replaced, library, movedBy(typed, 30.0));
        check(states.size() == 1 && states.front().offersColour && states.front().offersName == engine,
              library + ": what Restore Metadata replaced is offered");
        std::vector<CuePoint> bare{hot(1, 1030.0)};
        if (!engine) {
            bare.front().bareSeabassEntry = true;
            // Monday's loss (#239): moved and back, encoded afresh.
            bare.front().positionMs = 1000.0;
            const auto lost = domain::restoredCues(movedAs(library, "analyse-again", "restore-analysis"), library, bare);
            check(lost.restored == 1 && exactly(lost.cues, first), library + ": what Seabass lost goes back");
        }
    }
}

// A backup's record (#149) where the stick has none: which lines come back
// with a cue write. Only the places are the line's: a cue's name and colour
// are the ones it has.
void backedUpLines()
{
    const CueOrigins none{"key", "/Contents/a.mp3", {}};
    const std::vector<CuePoint> old{hot(1, 1000.0, "#FF0000", "Old"), memory(2000.0, "Intro")};
    std::vector<CuePoint> dj = old;
    dj[0].color = "#00FF00";
    dj[0].comment = "New";
    dj[1].comment = "Break";
    const auto renamed = [](std::vector<CuePoint> cues) {
        cues[0].comment = "Later";
        cues[0].color = "#0000FF";
        return cues;
    };
    for (const std::string library : {"engine", "rekordbox:a"}) {
        for (const std::string by : {"sync", "align-cues"}) {
            const std::string at = library + ", " + by + ": ";
            const CueOrigins kept = domain::withCueMoves(none, library, old, movedBy(old, 30.0), by, 100);
            const auto restoring = [&](const CueOrigins &from, const std::vector<CuePoint> &before,
                                       const std::vector<CuePoint> &after) {
                return domain::withBackedUpLines(none, {from, false}, library, before, after, "restore-metadata", 200);
            };
            // Nothing in doubt, the places go back, and a name and colour
            // given after the restore stay as well.
            const auto putsBack = [&](const CueOrigins &record, double off, const std::string &what) {
                for (const auto &look : {dj, renamed(dj)}) {
                    const auto back = domain::restoredCues(record, library, movedBy(look, off));
                    check(exactly(back.cues, look), at + what + ": " + describe(back.cues) + " against " + describe(look));
                    for (const auto &state : domain::cueOriginStandings(record, library, movedBy(look, off))) {
                        check(!state.offersName && !state.offersColour, at + what + ": nothing of the DJ's replaced");
                    }
                }
            };
            CueOrigins now = restoring(kept, {}, movedBy(dj, 30.0));
            check(now.cues.size() == 2, at + "a line a cue: " + describe(now));
            putsBack(now, 30.0, "gone, and back at 1030");
            now = restoring(kept, movedBy(dj, 30.0), movedBy(dj, 30.0));
            check(now.cues.size() == 2, at + "a line a cue still there: " + describe(now));
            putsBack(now, 30.0, "still at 1030");
            now = restoring(kept, movedBy(dj, 30.0), movedBy(dj, 1000.0));
            check(now.cues.size() == 2, at + "a line a cue moved on: " + describe(now));
            putsBack(now, 1000.0, "restored to 2000");

            // Another stick's lines: only for a cue written to a new place.
            const auto fromAnother = [&](const std::vector<CuePoint> &before, const std::vector<CuePoint> &after) {
                return domain::withBackedUpLines(none, {kept, true}, library, before, after, "restore-metadata", 200,
                                                 domain::CueOriginLines::ContinueOnly);
            };
            check(fromAnother(movedBy(dj, 30.0), movedBy(dj, 30.0)).cues.empty()
                      && fromAnother(movedBy(dj, 30.0), movedBy(dj, 1000.0)).cues.empty(),
                  at + "another stick's lines are not for cues this one has");
            check(fromAnother({}, movedBy(dj, 30.0)).cues.size() == 2
                      && fromAnother(movedBy(dj, 70.0), movedBy(dj, 30.0)).cues.size() == 2,
                  at + "but for those written");

            const CueOrigins home = domain::withCueMoves(kept, library, movedBy(old, 30.0), old, "put-back", 150);
            check(restoring(home, {}, dj).cues.empty() && restoring(home, dj, dj).cues.empty(),
                  at + "moved and put back: no line");
            check(restoring(kept, {}, dj).cues.empty(), at + "at the DJ's places: no line");

            const std::vector<CuePoint> played{hot(1, 5000.0, "#00FF00", "New"), movedBy(dj, 30.0)[1]};
            now = restoring(kept, played, movedBy(dj, 30.0));
            const auto back = domain::restoredCues(now, library, movedBy(dj, 30.0)).cues;
            check(now.cues.size() == 2 && closeTo(back[0].positionMs, 5000.0) && closeTo(back[1].positionMs, 2000.0),
                  at + "a cue the DJ placed since keeps that place: " + describe(back));

            // Written without its name: the stick's cue's, else the line's.
            std::vector<CuePoint> bare{hot(1, 1030.0)};
            now = restoring(kept, {}, bare);
            check(now.cues.size() == 1 && now.cues[0].origin.comment == "Old" && now.cues[0].origin.color == "#FF0000",
                  at + "written without a name: the line has its own");
            if (library != "engine") {
                bare[0].bareSeabassEntry = true;
                check(exactly(domain::restoredCues(now, library, bare).cues, {old[0]}), at + "and gives it back");
            }
            now = restoring(kept, {movedBy(dj, 30.0)[0]}, bare);
            check(now.cues.size() == 1 && now.cues[0].origin.comment == "New" && now.cues[0].origin.color == "#00FF00",
                  at + "in place of a named one: that name");

            const std::string other = library == "engine" ? "rekordbox:a" : "engine";
            const CueOrigins both = domain::withCueMoves(kept, other, old, movedBy(old, 30.0), by, 100);
            now = restoring(both, {}, movedBy(dj, 30.0));
            check(std::none_of(now.cues.begin(), now.cues.end(), [&](const auto &line) { return line.library == other; }),
                  at + "the other library's lines wait until it is written");
        }
    }
}

// The lines kept under a file's name from before (#269): only for places
// the ones under its own name say nothing of.
void linesOfAnOldName()
{
    const auto at = [](int pad, double ms) { return std::vector<CuePoint>{hot(pad, ms)}; };
    const auto line = [&](int pad, double from, double to, const std::string &library = "engine") {
        return domain::withCueMoves({"key", "/Contents/a.mp3", {}}, library, at(pad, from), at(pad, to), "align-cues", 100);
    };
    const auto joinedWith = [&](const CueOrigins &own, const CueOrigins &old) { return domain::withLinesOfOtherName(own, old); };
    const CueOrigins own = line(1, 1000.0, 1030.0);
    check(joinedWith(own, line(1, 500.0, 1000.0)) == own, "old name: not where the file's own line starts");
    check(joinedWith(own, line(1, 900.0, 1030.0)) == own, "old name: not where it ends");
    check(joinedWith(own, line(1, 1030.0, 1060.0)) == own, "old name: not on from where it ends");
    check(joinedWith(own, line(1, 1000.0, 1070.0)) == own, "old name: not the same first place");
    for (const CueOrigins &other : {line(2, 500.0, 1000.0), line(1, 500.0, 530.0), line(1, 500.0, 1000.0, "rekordbox:a")}) {
        const CueOrigins both = joinedWith(own, other);
        check(both.cues.size() == 2 && both.cues.front() == other.cues.front() && both.cues.back() == own.cues.front()
                  && both.pathKey == own.pathKey,
              "old name: another place's line goes first: " + describe(both));
    }
}

// What a later backup keeps of the lines it has: never less than the first
// place of a cue the backup or the stick holds.
void keptLines()
{
    const std::string library = "engine";
    const CueOrigins none{"key", "/Contents/a.mp3", {}};
    const auto at = [](double ms) { return std::vector<CuePoint>{hot(1, ms, "#FF0000", "Drop")}; };
    const auto moving = [&](const CueOrigins &record, double from, double to) {
        return domain::withCueMoves(record, library, at(from), at(to), "align-cues", 100);
    };
    // Where a cue restored at `ms` onto a stick without it goes back to.
    const auto firstOf = [&](const CueOrigins &kept, double ms) {
        const CueOrigins now = domain::withBackedUpLines(none, {kept, false}, library, {}, at(ms), "restore-metadata", 200);
        return domain::restoredCues(now, library, at(ms)).cues.front().positionMs;
    };
    const auto is = [&](const CueOrigins &kept, double ms, double first, const std::string &what) {
        check(closeTo(firstOf(kept, ms), first), what + ": " + std::to_string(firstOf(kept, ms)) + " from " + describe(kept));
    };
    const CueOrigins kept = moving(none, 1000.0, 1030.0);

    // Backed up with the cue at 1030; moved on, and backed up without it.
    const CueOrigins on = moving(kept, 1030.0, 1070.0);
    CueOrigins merged = domain::withLinesKept(on, kept, library, at(1070.0), at(1030.0));
    is(merged, 1030.0, 1000.0, "the stored cue keeps its first place");
    is(merged, 1070.0, 1000.0, "and so does the stick's");
    check(domain::withLinesKept(on, merged, library, at(1070.0), at(1030.0)) == merged, "the next run changes nothing");
    check(domain::withLinesKept(on, merged, library, at(1070.0), at(1070.0)) == on, "stored where the stick has it: one line");

    // Cues and record lost, then another cue moved.
    const CueOrigins other = domain::withCueMoves(none, library, {hot(2, 5000.0)}, {hot(2, 5030.0)}, "align-cues", 100);
    merged = domain::withLinesKept(other, kept, library, {hot(2, 5030.0)}, {hot(1, 1030.0), hot(2, 5000.0)});
    is(merged, 1030.0, 1000.0, "a cue gone from the stick keeps its first place");
    check(merged.cues.size() == 2, "and the other's line is there: " + describe(merged));

    // The record lost, the cue moved again, and again; then lost once more.
    CueOrigins anew = moving(none, 1030.0, 1070.0);
    merged = domain::withLinesKept(anew, kept, library, at(1070.0), at(1070.0));
    is(merged, 1070.0, 1000.0, "a line started where a kept one ended has its first place");
    check(domain::withLinesKept(anew, merged, library, at(1070.0), at(1070.0)) == merged, "joined: the next run changes nothing");
    anew = moving(anew, 1070.0, 1110.0);
    merged = domain::withLinesKept(anew, merged, library, at(1110.0), at(1110.0));
    is(merged, 1110.0, 1000.0, "moved on after that");
    anew = moving(none, 1110.0, 1150.0);
    merged = domain::withLinesKept(anew, merged, library, at(1150.0), at(1150.0));
    is(merged, 1150.0, 1000.0, "the record lost a second time");
    is(domain::withLinesKept(moving(none, 1030.0, 1000.0), kept, library, at(1000.0), at(1000.0)), 1000.0, 1000.0,
       "moved onto its first place, it is there");

    // The record was never lost: the DJ set the cue where Seabass had once
    // left it, and that is its first place.
    const CueOrigins own = moving(on, 1030.0, 1110.0);
    is(domain::withLinesKept(own, kept, library, at(1110.0), at(1110.0)), 1110.0, 1030.0, "the DJ's own place there stays");
    is(domain::withLinesKept(own, kept, library, at(1110.0), at(1030.0)), 1110.0, 1030.0, "also while the backup has the cue there");
}

// A restore after a lost record (#269): the stick's own line joined to the
// one its backup kept (part 1), and the backups of two sticks asked cue by
// cue (part 2). Both accept a rare worse case, pinned here: what is stored
// then looks the same as in a case the join puts right.
void joinedAtRestore()
{
    const std::string library = "engine";
    const CueOrigins none{"key", "/Contents/a.mp3", {}};
    const auto at = [](double ms) { return std::vector<CuePoint>{hot(1, ms)}; };
    const auto moving = [&](const CueOrigins &record, double from, double to) {
        return domain::withCueMoves(record, library, at(from), at(to), "align-cues", 100);
    };
    const auto backTo = [&](const CueOrigins &record, const domain::BackedUpCueOrigins &kept,
                            const std::vector<CuePoint> &before, const std::vector<CuePoint> &after) {
        const CueOrigins now = domain::withBackedUpLines(record, kept, library, before, after, "restore-metadata", 200);
        std::vector<double> out;
        for (const CuePoint &cue : domain::restoredCues(now, library, after).cues) {
            out.push_back(cue.positionMs);
        }
        return out;
    };
    const auto is = [&](const std::vector<double> &got, const std::vector<double> &want, const std::string &what) {
        bool same = got.size() == want.size();
        std::string said;
        for (std::size_t i = 0; i < got.size(); ++i) {
            same = same && closeTo(got[i], want[i]);
            said += (i ? ", " : "") + std::to_string(got[i]);
        }
        check(same, what + ": " + said);
    };

    // Part 1. The backup kept 1000 to 1030; the stick lost its record and
    // Seabass moved the cue on to 1070, which starts a line at 1030. The
    // restore puts the cue back at 1030: the line goes on to "1030 to 1030"
    // and would hide 1000.
    const CueOrigins kept = moving(none, 1000.0, 1030.0);
    const CueOrigins anew = moving(none, 1030.0, 1070.0);
    is(backTo(anew, {kept, false}, at(1070.0), at(1030.0)), {1000.0}, "joined: the restored cue goes back to 1000");
    is(backTo(anew, {kept, false}, at(1070.0), at(1070.0)), {1000.0}, "joined: so does one left at 1070");
    is(backTo(anew, {kept, true}, at(1070.0), at(1030.0)), {1030.0}, "another stick's line is not joined");
    // The stick's record knows 1000 as a first place: not lost then.
    const CueOrigins knows = moving(moving(none, 1000.0, 1010.0), 1030.0, 1070.0);
    is(backTo(knows, {kept, false}, at(1070.0), at(1030.0)), {1030.0}, "not where the stick knows that first place");
    // Nor to a line Restore Metadata itself last moved: it may have taken a
    // line from another stick, whose first place is not this stick's.
    CueOrigins restored = kept;
    restored.cues.front().lastBy = "restore-metadata";
    is(backTo(anew, {restored, false}, at(1070.0), at(1030.0)), {1030.0}, "not to a line Restore Metadata moved last");

    // Worse, accepted on 19 Dec (6 cues in 200,000 simulated trips, against
    // 1,640 better): Seabass moved the cue on from 1030 to 1050, the stick lost its
    // record, the DJ put the cue back at 1030 by hand, and Seabass moved it
    // to 1070. The stick's record is the one above, so the restore joins it:
    // the cue goes back to 1000, not to the DJ's own 1030.
    const CueOrigins byHand = moving(none, 1030.0, 1070.0);
    check(moving(kept, 1030.0, 1050.0).cues.size() == 1 && byHand == anew, "worse: the same record as the join's");
    is(backTo(byHand, {kept, false}, at(1070.0), at(1030.0)), {1000.0}, "worse: 1000, where the DJ had 1030");

    // Part 2. One backup, two sticks: this stick's record knows pad 2, the
    // other's pad 1. Before, only this stick's was asked.
    //
    // Worse, accepted on 19 Dec (23 cues in 200,000 simulated trips, against
    // 11,488 better), with the same data as the first check: on this stick
    // the DJ put pad 1 at 1030 by hand, on the other Seabass had moved it
    // there from 1000. This stick lost its cues and its record, and the
    // restore writes pad 1 at 1030: the other stick's line takes it back to
    // 1000, not to the DJ's own 1030 here.
    const std::vector<CuePoint> two{hot(1, 1030.0), hot(2, 5030.0)};
    const CueOrigins ofThis = domain::withCueMoves(none, library, {hot(2, 5000.0)}, {hot(2, 5030.0)}, "align-cues", 100);
    const CueOrigins ofOther = moving(none, 1000.0, 1030.0);
    is(backTo(none, {ofThis, false, {ofOther}}, {}, two), {1000.0, 5000.0}, "two sticks: each cue its line");
    is(backTo(none, {ofThis, false, {}}, {}, two), {1030.0, 5000.0}, "one stick: the other cue has none");
    is(backTo(none, {ofThis, false, {ofOther}}, two, two), {1030.0, 5000.0},
       "not for a cue this stick has at that place already");
    // The newest of the other sticks first; this stick's before them.
    is(backTo(none, {ofThis, false, {ofOther, moving(none, 990.0, 1030.0)}}, {}, two), {1000.0, 5000.0},
       "the newest other stick's line counts");
    is(backTo(none, {moving(none, 980.0, 1030.0), false, {ofOther}}, {}, at(1030.0)), {980.0},
       "this stick's line counts before another's");
    // Not where this stick's record knows the place.
    const CueOrigins startsThere = moving(none, 1030.0, 1050.0);
    is(backTo(startsThere, {ofThis, false, {ofOther}}, {}, two), {1030.0, 5000.0},
       "not where this stick's record has a line from that place");
    // Nor a line Restore Metadata itself last moved there.
    CueOrigins otherRestored = ofOther;
    otherRestored.cues.front().lastBy = "restore-metadata";
    is(backTo(none, {ofThis, false, {otherRestored}}, {}, two), {1030.0, 5000.0},
       "not a line Restore Metadata moved last");
    // The first record asked, when it is another stick's, is asked as it
    // was before #269: both of those count for it.
    is(backTo(startsThere, {ofOther, true}, {}, at(1030.0)), {1000.0}, "the first, another stick's: as before");
    is(backTo(none, {otherRestored, true}, {}, at(1030.0)), {1000.0},
       "the first, another stick's: also a line Restore Metadata moved last");
}

// ---- the file ---------------------------------------------------------------

std::string readAll(const fs::path &file)
{
    std::ifstream in(file, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

void file()
{
    CueOrigins record{"contents/a\tb\\c.mp3", "/Contents/A\tB\\c.mp3", {}};
    record = domain::withCueMoves(record, "rekordbox",
                                  {hot(1, 1000.125, "#FF0000", "Tab\there\nand\\"), memory(2000.0), loop(3, 3000.0, 5000.5)},
                                  {hot(1, 1004.0, "#FF0000", ""), memory(2003.0), loop(3, 3002.0, 5002.5)}, "align-cues",
                                  1764000000);
    check(record.cues.size() == 3, "three lines to write: " + describe(record));
    const std::string text = local::serializeCueOriginsFile({record});
    const local::CueOriginsLookup back = local::parseCueOrigins(text);
    check(back.status == local::CueOriginsLookup::Status::Found && back.record == record,
          "the record reads back as written: " + back.error + "\n" + text);

    std::string damaged = text;
    if (damaged.size() > 40) {
        damaged[30] = damaged[30] == 'x' ? 'y' : 'x';
    }
    check(local::parseCueOrigins(damaged).status == local::CueOriginsLookup::Status::Damaged, "a changed byte is refused");
    check(local::parseCueOrigins(text.substr(0, text.size() / 2)).status == local::CueOriginsLookup::Status::Damaged,
          "a file cut short is refused");

    const fs::path root = testing::scratchRoot() / "seabass_cue_origins_file";
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root);
    local::StickCueOriginsStore store(root);
    check(store.find(record.pathKey).status == local::CueOriginsLookup::Status::None, "nothing recorded yet");
    std::vector<std::string> hooked;
    store.setBeforeChange([&](const std::string &f) {
        check(!fs::exists(pathFromUtf8(f)), "the hook runs before the file is written");
        hooked.push_back(f);
    });
    store.keep(record);
    const fs::path where = local::cueOriginsFile(root, record.pathKey);
    check(hooked.size() == 1 && hooked.front() == pathToUtf8(where), "the hook was told the file");
    check(where.parent_path() == root / "Seabass" / "cue-origins" && pathToUtf8(where.filename()).size() == 6,
          "Seabass/cue-origins/<2 hex>.tsv, one file a shard: " + pathToUtf8(where));
    const local::CueOriginsLookup found = store.find(record.pathKey);
    check(found.status == local::CueOriginsLookup::Status::Found && found.record == record, "the store reads it back");
    check(readAll(where) == text, "the file is the serialised text");

    local::StickCueOriginsStore refusing(root);
    refusing.setBeforeChange([](const std::string &) { throw std::runtime_error("no backup"); });
    CueOrigins other = record;
    other.pathKey = "contents/other.mp3";
    bool threw = false;
    try {
        refusing.keep(other);
    } catch (const std::exception &) {
        threw = true;
    }
    check(threw && store.find(other.pathKey).status == local::CueOriginsLookup::Status::None,
          "a hook that throws writes nothing");
}

// Keys whose records share one file (the first two hex digits of their
// hash): `count` of them, "contents/<n>.mp3".
std::vector<std::string> keysOfOneShard(const fs::path &root, std::size_t count)
{
    std::map<std::string, std::vector<std::string>> byFile;
    for (int n = 0;; ++n) {
        const std::string key = "contents/" + std::to_string(n) + ".mp3";
        auto &keys = byFile[pathToUtf8(local::cueOriginsFile(root, key))];
        keys.push_back(key);
        if (keys.size() == count) {
            return keys;
        }
    }
}

CueOrigins oneLine(const std::string &key, double firstMs)
{
    return domain::withCueMoves(CueOrigins{key, "/" + key, {}}, "engine", {hot(1, firstMs)}, {hot(1, firstMs + 3.0)},
                                "align-cues", 100);
}

// One file, three tracks' records: each its own checksum. One damaged is
// damaged alone and set aside alone; the others stay byte for byte. A
// file damaged whole is set aside whole. An I/O error is not damage.
void shard()
{
    using Status = local::CueOriginsLookup::Status;
    const fs::path root = testing::scratchRoot() / "seabass_cue_origins_shard";
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root);
    local::StickCueOriginsStore store(root);
    const std::vector<std::string> keys = keysOfOneShard(root, 3);
    const fs::path file = local::cueOriginsFile(root, keys[0]);
    store.write(file, {{oneLine(keys[0], 1000.0), oneLine(keys[1], 2000.0), oneLine(keys[2], 3000.0)}, {}, {}});
    for (std::size_t i = 0; i < keys.size(); ++i) {
        check(store.find(keys[i]).status == Status::Found, "record " + std::to_string(i) + " of the file reads");
    }
    // A byte of the second record changed.
    std::string bytes = readAll(file);
    const std::size_t second = bytes.find("record\t" + keys[1]);
    const std::size_t at = bytes.find("2003", second);
    bytes[at] = '7';
    std::ofstream(file, std::ios::binary | std::ios::trunc) << bytes;
    const local::CueOriginsFileContent content = local::parseCueOriginsFile(bytes);
    check(!content.damagedWhole && content.blocks.size() == 3, "the file reads, three records in it");
    check(store.find(keys[0]).status == Status::Found && store.find(keys[2]).status == Status::Found,
          "the others still read");
    const local::CueOriginsLookup damaged = store.find(keys[1]);
    check(damaged.status == Status::Damaged && !damaged.wholeFile, "the changed one is damaged alone: " + damaged.error);
    bool threw = false;
    try {
        store.write(file, {{oneLine(keys[1], 2000.0)}, {}, {}});
    } catch (const std::exception &) {
        threw = true;
    }
    check(threw && readAll(file) == bytes, "a damaged record is not written over unless set aside");
    const std::string aside = store.asideNameFor(file, 500);
    store.write(file, {{oneLine(keys[1], 2500.0)}, {keys[1]}, aside});
    const std::string firstBlock = content.blocks[0].raw;
    const std::string thirdBlock = content.blocks[2].raw;
    const std::string now = readAll(file);
    check(now.find(firstBlock) != std::string::npos && now.find(thirdBlock) != std::string::npos,
          "the other records stay byte for byte");
    check(store.find(keys[1]).status == Status::Found && closeTo(store.find(keys[1]).record.cues[0].origin.positionMs, 2500.0),
          "a new record in its place");
    check(readAll(pathFromUtf8(aside)) == "seabass-cue-origins\t1\n" + content.blocks[1].raw,
          "the damaged one set aside alone, byte for byte");
    // Damaged whole: set aside whole.
    const std::string garbage = "seabass-cue-origins\t1\nnot a record line\n";
    std::ofstream(file, std::ios::binary | std::ios::trunc) << garbage;
    for (const std::string &key : keys) {
        const auto found = store.find(key);
        check(found.status == Status::Damaged && found.wholeFile, "a file damaged whole: every record of it damaged");
    }
    const std::string asideWhole = store.asideNameFor(file, 600);
    store.write(file, {{oneLine(keys[0], 1000.0)}, {keys[0]}, asideWhole});
    check(readAll(pathFromUtf8(asideWhole)) == garbage && store.find(keys[0]).status == Status::Found
              && store.find(keys[1]).status == Status::None,
          "the whole file set aside, a new one started");
    // An I/O error reading it: Unreadable, never set aside or written.
    const std::string before = readAll(file);
    local::setCueOriginsReadHookForTesting([&](const std::string &f) -> std::optional<std::string> {
        return f == pathToUtf8(file) ? std::optional<std::string>("Input/output error") : std::nullopt;
    });
    check(store.find(keys[0]).status == Status::Unreadable, "an I/O error is Unreadable, not damage");
    threw = false;
    try {
        store.write(file, {{oneLine(keys[0], 900.0)}, {keys[0]}, store.asideNameFor(file, 700)});
    } catch (const std::exception &) {
        threw = true;
    }
    local::setCueOriginsReadHookForTesting({});
    check(threw && readAll(file) == before, "and nothing is written over it");
    // No free name to set aside after 100 taken.
    const std::string base = pathToUtf8(file) + ".damaged-800";
    std::ofstream(pathFromUtf8(base)) << "x";
    for (int n = 2; n <= 100; ++n) {
        std::ofstream(pathFromUtf8(base + "-" + std::to_string(n))) << "x";
    }
    threw = false;
    try {
        (void)store.asideNameFor(file, 800);
    } catch (const std::exception &) {
        threw = true;
    }
    check(threw, "a hundred names taken: no name is made up, it throws");
}

// ---- the paths that move cues, on the fixture --------------------------------

struct Stick
{
    fs::path root;
    std::string str() const { return pathToUtf8(root); }
    std::string pioneer() const { return pathToUtf8(root / "PIONEER"); }
    std::string engine() const { return pathToUtf8(root / "Engine Library"); }
    QString pioneerQ() const { return pathToQString(root / "PIONEER"); }
    QString engineQ() const { return pathToQString(root / "Engine Library"); }
};

Stick freshStick(const std::string &name)
{
    Stick stick{testing::scratchRoot() / ("seabass_cue_origins_" + name)};
    std::error_code ec;
    fs::remove_all(stick.root, ec);
    fs::create_directories(stick.root.parent_path());
    fs::copy(pathFromUtf8(SEABASS_SOURCE_DIR) / "tests" / "fixtures" / "cue-offsets" / "stick", stick.root,
             fs::copy_options::recursive);
    return stick;
}

// The fixture's row for a file the cue-offset cases leave alone, with
// rekordbox's pad A and a memory cue, Engine's pad 1.
const char *const File = "beats-C-badcrc-44100.mp3";

std::optional<Track> rowOf(const std::vector<Track> &rows, const std::string &file)
{
    for (const Track &row : rows) {
        if (pathFromUtf8(row.filePath).filename() == pathFromUtf8(file)) {
            return row;
        }
    }
    return std::nullopt;
}

std::optional<Track> rekordboxRowOf(const Stick &stick, const std::string &file)
{
    infrastructure::rekordbox::KaitaiRekordboxReader reader(stick.pioneer());
    std::vector<Track> rows = reader.readTracks();
    reader.fillCues(rows);
    return rowOf(rows, file);
}

std::optional<Track> rekordboxRow(const Stick &stick)
{
    return rekordboxRowOf(stick, File);
}

// On Engine's own timeline, as Align Cue Points writes it.
std::optional<Track> engineRow(const Stick &stick)
{
    infrastructure::engine::LibdjinteropEngineReader reader(stick.engine());
    reader.setCorrectMp3CueTiming(false);
    return rowOf(reader.readAll(), File);
}

std::vector<UndoableBackup> &lastBackups()
{
    static std::vector<UndoableBackup> backups;
    return backups;
}

SaveLoopResult save(const Stick &stick, std::vector<std::shared_ptr<PendingChange>> changes);

// Undo Last Save of the last save().
SaveLoopResult undoLastSave(const Stick &stick)
{
    return save(stick, {std::make_shared<RestoreBackupsChange>(lastBackups())});
}

SaveLoopResult save(const Stick &stick, std::vector<std::shared_ptr<PendingChange>> changes)
{
    LibraryCatalogCache::instance().invalidate("rekordbox", stick.pioneer());
    LibraryCatalogCache::instance().invalidate("onelibrary", stick.pioneer());
    application::CancellationToken token;
    SaveContext ctx(token, application::NullProgressReporter::instance(), {}, stick.pioneerQ(), stick.engineQ());
    SaveLoopResult result = runSaveLoop(changes, ctx);
    lastBackups() = result.backups;
    if (!result.error.isEmpty()) {
        std::cerr << "save: " << result.error.toStdString() << "\n";
    }
    return result;
}

// The record of the row's file as the stick holds it.
std::optional<CueOrigins> recordOf(const std::string &catalogPath, const Track &row)
{
    const std::string file = cueOriginsFileOf(catalogPath, row);
    if (file.empty() || !fs::exists(pathFromUtf8(file))) {
        return std::nullopt;
    }
    const local::CueOriginsLookup found =
        local::lookupCueOrigins(local::parseCueOriginsFile(readAll(pathFromUtf8(file))), cueOriginsKeyOf(catalogPath, row));
    if (found.status != local::CueOriginsLookup::Status::Found) {
        std::cerr << "the record cannot be read: " << found.error << "\n";
        return std::nullopt;
    }
    return found.record;
}

// The first cue moved by `deltaMs`: what the page hands the change.
std::vector<CuePoint> firstMoved(std::vector<CuePoint> cues, double deltaMs)
{
    cues.front().positionMs += deltaMs;
    return cues;
}

// Align twice, the DJ's move on the player, align again: through the save
// loop each time, the record read from the stick after each.
//
// `read` reads the row as the page would, `playerMoves` writes the row's
// cues as a player would, `format` names the library, whose lines are of
// the row's analysis file (cueOriginsLibraryOf()).
template <class Read, class PlayerMoves>
void alignTwiceThenPlayer(const Stick &stick, const QString &catalog, const std::string &format, Read read,
                          PlayerMoves playerMoves)
{
    const std::string catalogPath = catalog.toStdString();
    const std::optional<Track> dj = read();
    if (!dj || dj->cues.empty()) {
        return check(false, format + ": the fixture's row of " + std::string(File) + " with cues");
    }
    const std::string library = cueOriginsLibraryOf(format, dj->analysisFile);
    check(format == "engine" ? library == "engine" : library.rfind(format + ":pioneer/usbanlz/", 0) == 0,
          format + ": the lines are of the row's analysis file: " + library);
    check(!recordOf(catalogPath, *dj), library + ": no record before the first move");

    // The first move.
    auto result = save(stick, {std::make_shared<AlignCuesChange>(catalog, *dj, firstMoved(dj->cues, 3.0), 0.0, 1)});
    check(result.error.isEmpty() && result.skippedIds.isEmpty(), library + ": the first alignment saves");
    const std::optional<Track> once = read();
    check(once && closeTo(once->cues.front().positionMs, dj->cues.front().positionMs + 3.0),
          library + ": the cue moved: " + (once ? describe(once->cues) : std::string("unread")));
    const std::optional<CueOrigins> afterOnce = recordOf(catalogPath, *dj);
    check(afterOnce.has_value(), library + ": the first move wrote the record");
    if (afterOnce) {
        check(afterOnce->cues.size() == 1 && afterOnce->cues.front().library == library
                  && closeTo(afterOnce->cues.front().origin.positionMs, dj->cues.front().positionMs)
                  && afterOnce->cues.front().movedBy == "align-cues",
              library + ": one line, the cue's first place: " + describe(*afterOnce));
    }
    if (!once) {
        return;
    }

    // The second move: the first place stays.
    result = save(stick, {std::make_shared<AlignCuesChange>(catalog, *once, firstMoved(once->cues, 3.0), 0.0, 1)});
    check(result.error.isEmpty() && result.skippedIds.isEmpty(), library + ": the second alignment saves");
    const std::optional<Track> twice = read();
    const std::optional<CueOrigins> afterTwice = recordOf(catalogPath, *dj);
    check(afterTwice && afterTwice->cues.size() == 1
              && closeTo(afterTwice->cues.front().origin.positionMs, dj->cues.front().positionMs),
          library + ": the second move keeps the first place: " + (afterTwice ? describe(*afterTwice) : "no record"));
    if (twice && afterTwice) {
        const domain::CueOriginsRestore back = domain::restoredCues(*afterTwice, library, twice->cues);
        check(back.restored == 1 && exactly(back.cues, dj->cues),
              library + ": a restore from the stick gives the DJ's cues: " + describe(back.cues) + " against "
                  + describe(dj->cues));
    }
    if (!twice) {
        return;
    }

    // The DJ moves the cue on a player, then Seabass moves it again: the
    // player's place is the first one now.
    std::vector<CuePoint> played = twice->cues;
    played.front().positionMs += 500.0;
    playerMoves(*twice, played);
    const std::optional<Track> onPlayer = read();
    if (!onPlayer || !closeTo(onPlayer->cues.front().positionMs, played.front().positionMs)) {
        return check(false, library + ": the player's move is on the stick");
    }
    result = save(stick, {std::make_shared<AlignCuesChange>(catalog, *onPlayer, firstMoved(onPlayer->cues, 3.0), 0.0, 1)});
    check(result.error.isEmpty() && result.skippedIds.isEmpty(), library + ": the alignment after the player saves");
    const std::optional<Track> thrice = read();
    const std::optional<CueOrigins> afterPlayer = recordOf(catalogPath, *dj);
    if (thrice && afterPlayer) {
        const domain::CueOriginsRestore back = domain::restoredCues(*afterPlayer, library, thrice->cues);
        check(back.restored == 1 && closeTo(back.cues.front().positionMs, played.front().positionMs),
              library + ": the player's place is the new first one: " + describe(back.cues) + " from "
                  + describe(*afterPlayer));
    } else {
        check(false, library + ": the record after the player's move");
    }
}

void alignRekordbox()
{
    const Stick stick = freshStick("align_rekordbox");
    alignTwiceThenPlayer(
        stick, stick.pioneerQ(), "rekordbox", [&] { return rekordboxRow(stick); },
        [&](const Track &row, const std::vector<CuePoint> &cues) {
            infrastructure::rekordbox::RekordboxCueWriter(stick.pioneer()).writeCuesToAnalysisFile(row.analysisFile, cues);
        });
}

// A OneLibrary row with analysis files of its own (the export keeps the
// two formats' analysis apart): its own lines, "onelibrary", in the record
// of the same audio file, beside nothing of DeviceLibrary's.
void alignOneLibrary()
{
    const Stick stick = freshStick("align_onelibrary");
    const std::optional<Track> device = rekordboxRow(stick);
    if (!device) {
        return check(false, "the fixture's DeviceLibrary row of " + std::string(File));
    }
    const auto rows = testing::giveOneLibraryItsOwnAnalysis(pathToUtf8(stick.root), device->sourceId, false);
    if (!rows || rows->own.empty()) {
        return check(false, "the OneLibrary row of " + std::string(File) + " got analysis files of its own");
    }
    const std::string own = rows->own;
    alignTwiceThenPlayer(
        stick, stick.pioneerQ(), "onelibrary",
        [&] {
            auto row = testing::oneLibraryRowWithCues(pathToUtf8(stick.root), own);
            if (row) {
                row->format = "onelibrary";
            }
            return row;
        },
        [&](const Track &row, const std::vector<CuePoint> &cues) {
            infrastructure::rekordbox::RekordboxCueWriter(stick.pioneer()).writeCuesToAnalysisFile(row.analysisFile, cues);
        });
    const std::optional<Track> deviceAfter = rekordboxRow(stick);
    check(deviceAfter && exactly(deviceAfter->cues, device->cues), "DeviceLibrary's own files are not touched");
    if (const auto record = recordOf(stick.pioneer(), *device)) {
        for (const CueOrigin &line : record->cues) {
            check(line.library.rfind("onelibrary:", 0) == 0, "every line is OneLibrary's: " + describe(*record));
        }
    }
}

// A write that does not read back: the file as it was before, or none.
void readBack()
{
    const fs::path root = testing::scratchRoot() / "seabass_cue_origins_read_back";
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root);
    local::StickCueOriginsStore store(root);
    CueOrigins first = domain::withCueMoves(CueOrigins{"contents/a.mp3", "/Contents/a.mp3", {}}, "engine",
                                            {hot(1, 1000.0)}, {hot(1, 1003.0)}, "align-cues", 100);
    store.keep(first);
    const fs::path where = local::cueOriginsFile(root, first.pathKey);
    const std::string before = readAll(where);
    local::setCueOriginsAfterWriteHookForTesting([](const std::string &f) {
        std::ofstream(pathFromUtf8(f), std::ios::binary | std::ios::trunc) << "not a record\n";
    });
    CueOrigins second = domain::withCueMoves(first, "engine", {hot(1, 1003.0)}, {hot(1, 1006.0)}, "align-cues", 200);
    bool threw = false;
    try {
        store.keep(second);
    } catch (const std::exception &e) {
        threw = true;
        std::cout << "  " << e.what() << "\n";
    }
    check(threw, "a write that does not read back throws");
    check(readAll(where) == before, "and the record is put back as it was");
    CueOrigins fresh = first;
    fresh.pathKey = "contents/b.mp3";
    threw = false;
    try {
        store.keep(fresh);
    } catch (const std::exception &) {
        threw = true;
    }
    local::setCueOriginsAfterWriteHookForTesting({});
    check(threw && store.find(fresh.pathKey).status == local::CueOriginsLookup::Status::None,
          "a new record that does not read back is taken away again");
    check(store.find(first.pathKey).status == local::CueOriginsLookup::Status::Found, "the old one still reads");
}

// The fixture's rekordbox row, its first cue moved 3 ms by Align with
// something planted where its record goes first.
struct PlantedAlign
{
    Stick stick;
    std::optional<Track> before;
    std::optional<Track> after;
    SaveLoopResult result;
    fs::path record;
};

PlantedAlign alignOver(const std::string &name, const std::function<void(const fs::path &record)> &plant)
{
    PlantedAlign out{freshStick(name), {}, {}, {}, {}};
    out.before = rekordboxRow(out.stick);
    if (!out.before || out.before->cues.empty()) {
        check(false, "the fixture's row with cues");
        return out;
    }
    out.record = pathFromUtf8(cueOriginsFileOf(out.stick.pioneer(), *out.before));
    fs::create_directories(out.record.parent_path());
    plant(out.record);
    out.result = save(out.stick, {std::make_shared<AlignCuesChange>(out.stick.pioneerQ(), *out.before,
                                                                     firstMoved(out.before->cues, 3.0), 0.0, 1)});
    out.after = rekordboxRow(out.stick);
    return out;
}

bool notesSay(const SaveLoopResult &result, const QString &words)
{
    return result.notes.join(QLatin1Char(' ')).contains(words);
}

// A folder where the record goes: nothing can be recorded, so the track's
// cues stay where they are, and the summary says why.
void alignRefused()
{
    const PlantedAlign a = alignOver("align_refused", [](const fs::path &record) { fs::create_directories(record); });
    check(a.result.error.isEmpty(), "the save itself goes through");
    check(a.result.skippedIds.size() == 1, "the track is left alone: " + std::to_string(a.result.skippedIds.size()));
    check(a.before && a.after && exactly(a.after->cues, a.before->cues), "its cues are untouched");
    check(notesSay(a.result, QStringLiteral("could not be recorded")),
          "the summary says so: " + a.result.notes.join(QLatin1Char('|')).toStdString());
    check(fs::is_directory(a.record), "the folder is left as it was");
}

// A memory cue added before the one there is no move of it: the one there
// stays where it was, nothing recorded. A memory cue that did move, with
// one added, is paired with the nearest one left.
void memoryInserted()
{
    const CueOrigins none{"key", "/a.mp3", {}};
    const CueOrigins added = domain::withCueMoves(none, "rekordbox", {memory(10000.0)},
                                                  {memory(5000.0), memory(10000.0)}, "sync", 1);
    check(added.cues.empty(), "a memory cue added ahead records no move: " + describe(added));
    const CueOrigins movedOne = domain::withCueMoves(none, "rekordbox", {memory(10000.0)},
                                                     {memory(5000.0), memory(10012.0)}, "sync", 1);
    check(movedOne.cues.size() == 1 && closeTo(movedOne.cues.front().origin.positionMs, 10000.0)
              && closeTo(movedOne.cues.front().lastMs, 10012.0),
          "a moved one pairs with the nearest: " + describe(movedOne));
}

// A row naming neither an audio file nor an analysis file has no record
// key: a change that would move one of its cues leaves it alone and says
// why, its cues where they were.
void keylessRefused()
{
    const Stick stick = freshStick("keyless_refused");
    const std::optional<Track> dj = rekordboxRow(stick);
    if (!dj || dj->cues.empty()) {
        return check(false, "the fixture's row with cues");
    }
    Track keyless = *dj;
    keyless.filePath.clear();
    keyless.analysisFile.clear();
    check(cueOriginsKeyOf(stick.pioneer(), keyless).empty(), "the row has no record key");
    const SaveLoopResult result =
        save(stick, {std::make_shared<AlignCuesChange>(stick.pioneerQ(), keyless, firstMoved(dj->cues, 3.0), 0.0, 1)});
    check(result.error.isEmpty(), "the save itself goes through");
    check(result.skippedIds.size() == 1, "the track is left alone: " + std::to_string(result.skippedIds.size()));
    check(notesSay(result, QStringLiteral("could not be recorded")),
          "the summary says so: " + result.notes.join(QLatin1Char('|')).toStdString());
    const std::optional<Track> after = rekordboxRow(stick);
    check(after && exactly(after->cues, dj->cues), "its cues are untouched: "
                                                       + (after ? describe(after->cues) : std::string("unread")));
}

// A damaged record: moved aside beside where it was, bytes kept; a new
// record started with the move; the cue moved; the summary says so.
void alignDamaged()
{
    const std::string garbage = "seabass-cue-origins\t1\nthis is not a record\n";
    const PlantedAlign a = alignOver("align_damaged", [&](const fs::path &record) {
        std::ofstream(record, std::ios::binary) << garbage;
    });
    check(a.result.error.isEmpty() && a.result.skippedIds.empty(), "the alignment saves");
    check(a.before && a.after && closeTo(a.after->cues.front().positionMs, a.before->cues.front().positionMs + 3.0),
          "the cue moved");
    const local::CueOriginsLookup now = local::parseCueOrigins(readAll(a.record));
    check(now.status == local::CueOriginsLookup::Status::Found && now.record.cues.size() == 1
              && a.before && closeTo(now.record.cues.front().origin.positionMs, a.before->cues.front().positionMs),
          "a new record with the cue's first place: " + now.error);
    int aside = 0;
    for (const auto &entry : fs::directory_iterator(a.record.parent_path())) {
        const std::string n = pathToUtf8(entry.path().filename());
        if (n.find(".damaged-") != std::string::npos) {
            ++aside;
            check(readAll(entry.path()) == garbage, "the damaged record is kept aside byte for byte");
        }
    }
    check(aside == 1, "one record set aside: " + std::to_string(aside));
    check(notesSay(a.result, QStringLiteral("set aside")),
          "the summary says so: " + a.result.notes.join(QLatin1Char('|')).toStdString());
    // Undo Last Save: the damaged record back, the set-aside one gone, the
    // cues back.
    const SaveLoopResult undone = undoLastSave(a.stick);
    check(undone.error.isEmpty(), "Undo Last Save goes through: " + undone.error.toStdString());
    check(readAll(a.record) == garbage, "Undo puts the damaged record back byte for byte");
    int left = 0;
    for (const auto &entry : fs::directory_iterator(a.record.parent_path())) {
        left += pathToUtf8(entry.path().filename()).find(".damaged-") != std::string::npos ? 1 : 0;
    }
    check(left == 0, "and takes the set-aside copy away");
    const auto back = rekordboxRow(a.stick);
    check(a.before && back && exactly(back->cues, a.before->cues), "and the cues back where they were");
}

// The record cannot be read (an I/O error): never set aside; the track is
// left alone, cues untouched, record untouched, the summary says so.
void alignUnreadable()
{
    const std::string damaged = "seabass-cue-origins\t1\nthis is not a record\n";
    std::string recordFile;
    local::setCueOriginsReadHookForTesting([&](const std::string &f) -> std::optional<std::string> {
        return f == recordFile ? std::optional<std::string>("Input/output error") : std::nullopt;
    });
    const PlantedAlign a = alignOver("align_unreadable", [&](const fs::path &record) {
        std::ofstream(record, std::ios::binary) << damaged;
        recordFile = pathToUtf8(record);
    });
    local::setCueOriginsReadHookForTesting({});
    check(a.result.error.isEmpty(), "the save itself goes through");
    check(a.result.skippedIds.size() == 1, "the track is left alone");
    check(a.before && a.after && exactly(a.after->cues, a.before->cues), "its cues are untouched");
    check(readAll(a.record) == damaged, "the record is not touched");
    int aside = 0;
    for (const auto &entry : fs::directory_iterator(a.record.parent_path())) {
        aside += pathToUtf8(entry.path().filename()).find(".damaged-") != std::string::npos ? 1 : 0;
    }
    check(aside == 0, "nothing is set aside");
    check(notesSay(a.result, QStringLiteral("could not be recorded")),
          "the summary says so: " + a.result.notes.join(QLatin1Char('|')).toStdString());
}

// By hand: every DeviceLibrary row with cues of the stick copy at `dir`
// (a whole stick: PIONEER and Engine Library under it), its first cue 3 ms
// later, in one save; the time per track with the record.
void timeAlign(const fs::path &dir)
{
    const Stick stick{dir};
    infrastructure::rekordbox::KaitaiRekordboxReader reader(stick.pioneer());
    std::vector<Track> rows = reader.readTracks();
    reader.fillCues(rows);
    std::vector<std::shared_ptr<PendingChange>> changes;
    for (const Track &row : rows) {
        if (!row.cues.empty() && !row.analysisFile.empty()) {
            changes.push_back(std::make_shared<AlignCuesChange>(stick.pioneerQ(), row, firstMoved(row.cues, 3.0), 0.0, 1));
        }
    }
    // Engine's rows (on its own timeline) up to 1000 tracks in all; rows
    // without a cue given one first (setup, not timed), as a player would.
    {
        infrastructure::engine::LibdjinteropEngineReader setupReader(stick.engine());
        setupReader.setCorrectMp3CueTiming(false);
        std::size_t cued = changes.size();
        std::vector<std::string> bare;
        for (const Track &row : setupReader.readAll()) {
            (row.cues.empty() ? bare.push_back(row.sourceId) : (void)++cued);
        }
        infrastructure::engine::LibdjinteropEngineCueWriter writer(stick.engine());
        for (std::size_t i = 0; i < bare.size() && cued < 1000; ++i, ++cued) {
            writer.writeEngineStoredCues(bare[i], {hot(1, 1000.0)});
        }
    }
    infrastructure::engine::LibdjinteropEngineReader engineReader(stick.engine());
    engineReader.setCorrectMp3CueTiming(false);
    for (const Track &row : engineReader.readAll()) {
        if (changes.size() >= 1000) {
            break;
        }
        if (!row.cues.empty()) {
            changes.push_back(std::make_shared<AlignCuesChange>(stick.engineQ(), row, firstMoved(row.cues, 3.0), 0.0, 1));
        }
    }
    const auto started = std::chrono::steady_clock::now();
    const SaveLoopResult result = save(stick, changes);
    const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
    std::size_t records = 0;
    if (fs::exists(stick.root / "Seabass" / "cue-origins")) {
        for (const auto &entry : fs::recursive_directory_iterator(stick.root / "Seabass" / "cue-origins")) {
            records += entry.is_regular_file() ? 1 : 0;
        }
    }
    const local::CueOriginsWriteCounts counts = local::cueOriginsWriteCounts(true);
    std::cout << "time-align: record files written " << counts.files << " (each one durable write: fsync, "
              << "rename, fsync of the folder), " << records << " file(s) on the stick\n";
    std::cout << "time-align: " << changes.size() << " tracks, " << result.appliedIds.size() << " applied, "
              << result.skippedIds.size() << " skipped, " << records << " records, " << seconds << " s, "
              << (changes.empty() ? 0.0 : 1000.0 * seconds / changes.size()) << " ms per track; error \""
              << result.error.toStdString() << "\"\n";
    std::uintmax_t bytes = 0;
    std::size_t files = 0;
    if (fs::exists(stick.root / "Seabass" / "cue-origins")) {
        for (const auto &entry : fs::recursive_directory_iterator(stick.root / "Seabass" / "cue-origins")) {
            if (entry.is_regular_file()) {
                bytes += entry.file_size();
                ++files;
            }
        }
    }
    std::cout << "time-align: records " << bytes << " bytes in " << files << " file(s): at least "
              << files * 16 << " kB on FAT32 with 16 kB clusters, " << files * 128
              << " kB on exFAT with 128 kB clusters\n";
}

void alignEngine()
{
    const Stick stick = freshStick("align_engine");
    alignTwiceThenPlayer(
        stick, stick.engineQ(), "engine", [&] { return engineRow(stick); },
        [&](const Track &row, const std::vector<CuePoint> &cues) {
            infrastructure::engine::LibdjinteropEngineCueWriter(stick.engine()).writeEngineStoredCues(row.sourceId, cues);
        });
}

// ---- putting cues back ------------------------------------------------------

using domain::CueOriginStanding;

std::string describe(const std::vector<domain::CueOriginLineState> &states)
{
    std::string out;
    for (const auto &state : states) {
        out += std::to_string(state.line) + ":"
            + (state.standing == domain::CueOriginStanding::Away ? "away" : state.standing == CueOriginStanding::Back ? "back" : "moved-since")
            + " ";
    }
    return out;
}

// Every cue of the row moved 3 ms by Align Cue Points, then put back the
// way the page does it: the first line alone (when there are two), then
// the rest; each save read back, then Undo Last Save of the last one.
template <class Read>
void putBack(const Stick &stick, const QString &catalog, const std::string &format, Read read)
{
    const std::string catalogPath = catalog.toStdString();
    const std::optional<Track> dj = read();
    if (!dj || dj->cues.empty()) {
        return check(false, format + ": the fixture's row of " + std::string(File) + " with cues");
    }
    const std::string library = cueOriginsLibraryOf(format, dj->analysisFile);
    auto result = save(stick, {std::make_shared<AlignCuesChange>(catalog, *dj, movedBy(dj->cues, 3.0), 0.0,
                                                                 static_cast<int>(dj->cues.size()))});
    check(result.error.isEmpty() && result.skippedIds.isEmpty(), library + ": the alignment saves");
    const std::optional<Track> aligned = read();
    const std::optional<CueOrigins> record = recordOf(catalogPath, *dj);
    if (!aligned || !record || record->cues.size() != dj->cues.size()) {
        return check(false, library + ": a line a cue after the alignment: " + (record ? describe(*record) : "no record"));
    }
    auto states = domain::cueOriginStandings(*record, library, aligned->cues);
    bool allAway = states.size() == dj->cues.size();
    for (const auto &state : states) {
        allAway = allAway && state.standing == domain::CueOriginStanding::Away;
    }
    check(allAway, library + ": every line stands away: " + describe(states));

    // The first line alone, where there is a second to leave.
    std::optional<Track> now = aligned;
    if (dj->cues.size() > 1) {
        const domain::CueOriginsRestore one =
            domain::restoredCues(*record, library, aligned->cues, [](std::size_t line) { return line == 0; });
        check(one.restored == 1, library + ": the page's list puts one cue back");
        result = save(stick, {std::make_shared<PutBackCuesChange>(catalog, *aligned, one.cues, 0.0, one.restored)});
        check(result.error.isEmpty() && result.skippedIds.isEmpty(),
              library + ": putting one back saves: " + result.error.toStdString());
        now = read();
        const std::optional<CueOrigins> afterOne = recordOf(catalogPath, *dj);
        if (!now || !afterOne) {
            return check(false, library + ": the row and the record after putting one back");
        }
        check(exactly(now->cues.front(), dj->cues.front()), library + ": the first cue is where the DJ set it: "
                                                                 + describe(now->cues));
        check(closeTo(now->cues.back().positionMs, dj->cues.back().positionMs + 3.0), library + ": the other stays aligned");
        check(afterOne->cues.size() == record->cues.size(), library + ": putting back starts no line");
        check(afterOne->cues.front().lastBy == "put-back" && afterOne->cues.front().movedBy == "align-cues"
                  && closeTo(afterOne->cues.front().lastMs, dj->cues.front().positionMs),
              library + ": the first line continued by put-back: " + describe(*afterOne));
        check(afterOne->cues.back() == record->cues.back(), library + ": the other line untouched");
        states = domain::cueOriginStandings(*afterOne, library, now->cues);
        check(states.size() == dj->cues.size() && states.front().standing == domain::CueOriginStanding::Back
                  && states.back().standing == domain::CueOriginStanding::Away,
              library + ": the first back, the other away: " + describe(states));
    }

    // The rest.
    const std::optional<CueOrigins> before = recordOf(catalogPath, *dj);
    const std::string recordFile = cueOriginsFileOf(catalogPath, *dj);
    const std::string recordBytes = readAll(pathFromUtf8(recordFile));
    const domain::CueOriginsRestore rest = domain::restoredCues(*before, library, now->cues);
    check(rest.restored == (dj->cues.size() > 1 ? static_cast<int>(dj->cues.size()) - 1 : 1),
          library + ": the rest to put back: " + std::to_string(rest.restored));
    result = save(stick, {std::make_shared<PutBackCuesChange>(catalog, *now, rest.cues, 0.0, rest.restored)});
    check(result.error.isEmpty() && result.skippedIds.isEmpty(), library + ": putting the rest back saves");
    const std::optional<Track> home = read();
    check(home && exactly(home->cues, dj->cues), library + ": every cue where the DJ set it: "
                                                     + (home ? describe(home->cues) : std::string("unread")));
    const std::optional<CueOrigins> afterAll = recordOf(catalogPath, *dj);
    if (home && afterAll) {
        states = domain::cueOriginStandings(*afterAll, library, home->cues);
        bool allBack = states.size() == dj->cues.size();
        for (const auto &state : states) {
            allBack = allBack && state.standing == domain::CueOriginStanding::Back;
        }
        check(allBack, library + ": every line stands back: " + describe(states));
        check(domain::restoredCues(*afterAll, library, home->cues).restored == 0, library + ": nothing left to put back");
        bool continued = afterAll->cues.size() == dj->cues.size();
        for (const CueOrigin &line : afterAll->cues) {
            continued = continued && line.lastBy == "put-back" && line.movedBy == "align-cues";
        }
        check(continued, library + ": every line continued by put-back, none started: " + describe(*afterAll));
    }

    // Undo Last Save: the cues where the last put-back found them, the
    // record as it was before it.
    const SaveLoopResult undone = undoLastSave(stick);
    check(undone.error.isEmpty(), library + ": Undo Last Save goes through: " + undone.error.toStdString());
    const std::optional<Track> undoneRow = read();
    check(undoneRow && exactly(undoneRow->cues, now->cues), library + ": Undo puts the cues back where they were: "
                                                                + (undoneRow ? describe(undoneRow->cues) : std::string("unread")));
    check(readAll(pathFromUtf8(recordFile)) == recordBytes, library + ": and the record byte for byte");
}

void putBackRekordbox()
{
    const Stick stick = freshStick("put_back_rekordbox");
    putBack(stick, stick.pioneerQ(), "rekordbox", [&] { return rekordboxRow(stick); });
}

void putBackEngine()
{
    const Stick stick = freshStick("put_back_engine");
    putBack(stick, stick.engineQ(), "engine", [&] { return engineRow(stick); });
}

// The page read the row, then the DJ moved the cue on a player: the
// put-back is left alone, the player's place and the record untouched,
// and the line no longer stands away.
void putBackMovedSince()
{
    const Stick stick = freshStick("put_back_moved_since");
    const std::optional<Track> dj = rekordboxRow(stick);
    if (!dj || dj->cues.empty()) {
        return check(false, "the fixture's row with cues");
    }
    const std::string library = cueOriginsLibraryOf("rekordbox", dj->analysisFile);
    auto result = save(stick, {std::make_shared<AlignCuesChange>(stick.pioneerQ(), *dj, firstMoved(dj->cues, 3.0), 0.0, 1)});
    check(result.error.isEmpty() && result.skippedIds.isEmpty(), "the alignment saves");
    const std::optional<Track> pageRead = rekordboxRow(stick);
    const std::optional<CueOrigins> record = recordOf(stick.pioneer(), *dj);
    if (!pageRead || !record) {
        return check(false, "the row and the record after the alignment");
    }
    const domain::CueOriginsRestore wanted = domain::restoredCues(*record, library, pageRead->cues);

    std::vector<CuePoint> played = pageRead->cues;
    played.front().positionMs += 500.0;
    infrastructure::rekordbox::RekordboxCueWriter(stick.pioneer()).writeCuesToAnalysisFile(pageRead->analysisFile, played);
    const std::string recordFile = cueOriginsFileOf(stick.pioneer(), *dj);
    const std::string recordBytes = readAll(pathFromUtf8(recordFile));
    const std::optional<Track> onPlayer = rekordboxRow(stick);

    result = save(stick, {std::make_shared<PutBackCuesChange>(stick.pioneerQ(), *pageRead, wanted.cues, 0.0, wanted.restored)});
    check(result.error.isEmpty(), "the save itself goes through");
    check(result.skippedIds.size() == 1, "the row is left alone: " + std::to_string(result.skippedIds.size()));
    check(notesSay(result, QStringLiteral("changed after they were read")),
          "the summary says so: " + result.notes.join(QLatin1Char('|')).toStdString());
    const std::optional<Track> after = rekordboxRow(stick);
    check(after && onPlayer && exactly(after->cues, onPlayer->cues), "the player's cues are untouched");
    check(readAll(pathFromUtf8(recordFile)) == recordBytes, "the record is untouched byte for byte");
    if (after) {
        const auto states = domain::cueOriginStandings(*record, library, after->cues);
        check(states.size() == 1 && states.front().standing == domain::CueOriginStanding::MovedSince,
              "the line stands moved since: " + describe(states));
        check(domain::restoredCues(*record, library, after->cues).restored == 0, "nothing to put back");
    }
}

// ---- a cue's name put back -------------------------------------------------

namespace rb = infrastructure::rekordbox;

// The hot cue entries of the row's analysis file (.EXT) as stored.
std::vector<rb::RawHotCueEntry> hotEntriesOf(const Stick &stick, const Track &row)
{
    const rb::AnlzFile file = rb::AnlzFile::readRaw(rb::extAnlzPath(stick.pioneer(), row.analysisFile));
    for (const auto &section : file.sections) {
        if (section.fourcc == 0x50434F32u) {  // PCO2
            auto entries = rb::AnlzCueCodec::decodeHotCues(section.rawBytes, rb::CueListTypeHot);
            if (!entries.empty()) {
                return entries;
            }
        }
    }
    return {};
}

// A real entry rekordbox wrote with a name: its name taken off and put
// back gives its bytes back exactly; a fresh entry with a name reads back
// with it, through the codec and through the reader.
void codecName()
{
    const Stick stick = freshStick("codec_name");
    const std::optional<Track> row = rekordboxRow(stick);
    if (!row || row->cues.empty() || row->cues.front().comment.empty()) {
        return check(false, "the fixture's row with a named hot cue");
    }
    const std::string name = row->cues.front().comment;
    const std::vector<rb::RawHotCueEntry> entries = hotEntriesOf(stick, *row);
    const rb::RawHotCueEntry *named = nullptr;
    for (const auto &entry : entries) {
        if (rb::hasComment(entry, name)) {
            named = &entry;
        }
    }
    if (!named) {
        return check(false, "the stored entry named \"" + name + "\" (" + std::to_string(entries.size()) + " entries)");
    }
    check(rb::withComment(*named, name).rawBytes == named->rawBytes, "the same name gives the same bytes");
    const rb::RawHotCueEntry bare = rb::withComment(*named, "");
    check(rb::hasComment(bare, "") && bare.rawBytes.size() == named->rawBytes.size() - rb::anlzCommentBytes(name).size(),
          "the name taken off leaves the entry shorter by the comment");
    check(rb::withComment(bare, name).rawBytes == named->rawBytes, "and put back gives rekordbox's bytes exactly");
    // The section round trip: the entry without its name, then named again,
    // reads back with its colour and place.
    const std::string section = rb::AnlzCueCodec::encodeHotCues({bare}, rb::CueListTypeHot);
    const auto back = rb::AnlzCueCodec::decodeHotCues(section, rb::CueListTypeHot);
    check(back.size() == 1 && back.front().color == named->color && back.front().timeMs == named->timeMs,
          "a nameless entry keeps its colour and place");
    rb::RawHotCueEntry fresh;
    fresh.hotCueNumber = 3;
    fresh.timeMs = 4000;
    fresh.color = std::make_tuple(uint8_t{0x10}, uint8_t{0x20}, uint8_t{0x30});
    fresh.comment = "Drop \xc3\xbc \xf0\x9f\x8e\xb5";
    const auto freshBack =
        rb::AnlzCueCodec::decodeHotCues(rb::AnlzCueCodec::encodeHotCues({fresh}, rb::CueListTypeHot), rb::CueListTypeHot);
    check(freshBack.size() == 1 && rb::hasComment(freshBack.front(), fresh.comment) && freshBack.front().color == fresh.color,
          "a fresh named entry reads back with its name and colour");

    // Through the writer with names on, and the reader.
    std::vector<CuePoint> cues = row->cues;
    cues.front().comment = fresh.comment;
    rb::RekordboxCueWriter writer(stick.pioneer());
    writer.setWritesCueNames(true);
    writer.writeCuesToAnalysisFile(row->analysisFile, cues);
    const std::optional<Track> read = rekordboxRow(stick);
    check(read && !read->cues.empty() && read->cues.front().comment == fresh.comment
              && read->cues.front().color == row->cues.front().color,
          "the reader reads the name written: " + (read ? describe(read->cues) : std::string("unread")));
    // Off (every other writer): the name is not the writer's to change.
    cues.front().comment = "not written";
    rb::RekordboxCueWriter(stick.pioneer()).writeCuesToAnalysisFile(row->analysisFile, cues);
    const std::optional<Track> unchanged = rekordboxRow(stick);
    check(unchanged && !unchanged->cues.empty() && unchanged->cues.front().comment == fresh.comment,
          "a writer without names keeps the entry's name");
}

// The cue table comments of the OneLibrary rows of `file`, by kind (0 a
// memory cue, else the pad), read straight from exportLibrary.db.
std::vector<std::pair<std::int64_t, std::string>> oneLibraryCommentsOf(const Stick &stick, const std::string &file)
{
    namespace ol = infrastructure::onelibrary;
    std::vector<std::pair<std::int64_t, std::string>> out;
    for (const Track &row : ol::OneLibraryReader(stick.pioneer()).readTracks()) {
        if (pathFromUtf8(row.filePath).filename() != pathFromUtf8(file)) {
            continue;
        }
        const std::string db = ol::OneLibraryCueWriter::dbPathFor(stick.pioneer());
        ol::SqlCipherLibrary lib;
        ol::SqlCipherDb conn(lib, db, /*readOnly=*/true);
        conn.exec(ol::oneLibraryKeyPragma(db));
        ol::SqlCipherStatement query(conn, "SELECT kind, COALESCE(cueComment, '') FROM cue WHERE content_id = ?");
        query.bindInt64(1, std::stoll(row.sourceId));
        while (query.step()) {
            out.emplace_back(query.columnInt64(0), query.columnText(1));
        }
    }
    return out;
}

// Align moves the named hot cue, then it is recoloured, which leaves its
// name alone (#239): Put Back puts the place back and leaves the new colour
// (#261), the line stands back, and nothing is left to put back. The
// OneLibrary row sharing the files says the same name in its table.
void putBackName()
{
    const Stick stick = freshStick("put_back_name");
    const std::optional<Track> dj = rekordboxRow(stick);
    if (!dj || dj->cues.empty() || dj->cues.front().comment.empty()) {
        return check(false, "the fixture's row with a named hot cue");
    }
    const std::string library = cueOriginsLibraryOf("rekordbox", dj->analysisFile);
    SaveLoopResult result =
        save(stick, {std::make_shared<AlignCuesChange>(stick.pioneerQ(), *dj, firstMoved(dj->cues, 3.0), 0.0, 1)});
    check(result.error.isEmpty() && result.skippedIds.isEmpty(), "the alignment saves");
    std::optional<Track> aligned = rekordboxRow(stick);
    if (!aligned) {
        return check(false, "the row after the alignment");
    }
    std::vector<CuePoint> recoloured = aligned->cues;
    recoloured.front().color = "#00FF00";
    rb::RekordboxCueWriter(stick.pioneer()).writeCuesToAnalysisFile(aligned->analysisFile, recoloured);
    const std::optional<Track> recolouredRow = rekordboxRow(stick);
    check(recolouredRow && !recolouredRow->cues.empty() && recolouredRow->cues.front().comment == dj->cues.front().comment
              && recolouredRow->cues.front().color == "#00FF00",
          "recoloured, the name kept: " + (recolouredRow ? describe(recolouredRow->cues) : std::string("unread")));
    const std::optional<CueOrigins> record = recordOf(stick.pioneer(), *dj);
    if (!recolouredRow || !record) {
        return check(false, "the row and the record");
    }
    const domain::CueOriginsRestore rest = domain::restoredCues(*record, library, recolouredRow->cues);
    result = save(stick, {std::make_shared<PutBackCuesChange>(stick.pioneerQ(), *recolouredRow, rest.cues, 0.0, rest.restored)});
    check(result.error.isEmpty() && result.skippedIds.isEmpty(), "the put-back saves");
    const std::optional<Track> home = rekordboxRow(stick);
    std::vector<CuePoint> green = dj->cues;
    green.front().color = "#00FF00";
    check(home && exactly(home->cues, green),
          "the place back, the new colour and the name kept: " + (home ? describe(home->cues) : std::string("unread"))
              + " against " + describe(green));
    if (home) {
        const std::optional<CueOrigins> after = recordOf(stick.pioneer(), *dj);
        const auto states = after ? domain::cueOriginStandings(*after, library, home->cues)
                                  : std::vector<domain::CueOriginLineState>{};
        bool allBack = !states.empty();
        for (const auto &state : states) {
            allBack = allBack && state.standing == domain::CueOriginStanding::Back;
        }
        check(allBack, "every line stands back: " + describe(states));
        check(after && domain::restoredCues(*after, library, home->cues).restored == 0, "nothing left to put back");
    }
    bool tableNamed = false;
    std::string table;
    for (const auto &[kind, comment] : oneLibraryCommentsOf(stick, File)) {
        table += std::to_string(kind) + ":" + comment + " ";
        tableNamed = tableNamed || (kind == dj->cues.front().hotCueNumber && comment == dj->cues.front().comment);
    }
    check(tableNamed, "the OneLibrary row's table has the name too: " + table);
}

// ---- every path that writes cues records ----------------------------------

// On rekordbox's timeline, as Sync, Merge Cues and the rest hand a writer
// an Engine row's cues.
std::optional<Track> engineRowAsReadOf(const Stick &stick, const std::string &file)
{
    infrastructure::engine::LibdjinteropEngineReader reader(stick.engine());
    reader.setCorrectMp3CueTiming(true);
    return rowOf(reader.readAll(), file);
}

std::optional<Track> engineRowAsRead(const Stick &stick)
{
    return engineRowAsReadOf(stick, File);
}

// The fixture's row of File in `format` as stored (what a record holds) and
// as read (what a change is handed), the catalog's paths.
struct PathRow
{
    QString catalog;
    std::string catalogPath;
    std::optional<Track> stored;
    std::optional<Track> asRead;
};

// The OneLibrary row of File given analysis files of its own, by stick.
std::map<std::string, std::string> &oneLibraryRows()
{
    static std::map<std::string, std::string> rows;
    return rows;
}

std::optional<Track> oneLibraryRow(const Stick &stick)
{
    const auto it = oneLibraryRows().find(stick.str());
    if (it == oneLibraryRows().end()) {
        return std::nullopt;
    }
    auto row = testing::oneLibraryRowWithCues(stick.str(), it->second);
    if (row) {
        row->format = "onelibrary";
    }
    return row;
}

std::optional<Track> storedRow(const Stick &stick, const std::string &format)
{
    if (format == "onelibrary") {
        return oneLibraryRow(stick);
    }
    return format == "engine" ? engineRow(stick) : rekordboxRow(stick);
}

PathRow pathRow(const Stick &stick, const std::string &format)
{
    if (format == "engine") {
        return {stick.engineQ(), stick.engine(), engineRow(stick), engineRowAsRead(stick)};
    }
    if (format == "onelibrary") {
        if (const std::optional<Track> device = rekordboxRow(stick)) {
            const auto rows = testing::giveOneLibraryItsOwnAnalysis(stick.str(), device->sourceId, false);
            if (rows && !rows->own.empty()) {
                oneLibraryRows()[stick.str()] = rows->own;
            }
        }
        return {stick.pioneerQ(), stick.pioneer(), oneLibraryRow(stick), oneLibraryRow(stick)};
    }
    return {stick.pioneerQ(), stick.pioneer(), rekordboxRow(stick), rekordboxRow(stick)};
}

// What a path's change is made of: the stick, the row as read, the cues to
// write onto it (its first cue 3 ms later).
using MakeChange =
    std::function<std::shared_ptr<PendingChange>(const Stick &, const PathRow &, const std::vector<CuePoint> &)>;

// The path writes the row's cues: its first cue moves 3 ms, and the record
// holds where it was, first moved by `movedBy`. Then, on a fresh stick, a
// folder where the record goes: the track is left alone, its cues where
// they were, and the summary says why.
void recordsAndRefuses(const std::string &name, const std::string &format, const std::string &movedBy,
                       const MakeChange &make)
{
    {
        const Stick stick = freshStick(name);
        const PathRow row = pathRow(stick, format);
        if (!row.stored || !row.asRead || row.stored->cues.empty()) {
            return check(false, name + ": the fixture's row with cues");
        }
        const std::string library = cueOriginsLibraryOf(format, row.stored->analysisFile);
        const SaveLoopResult result = save(stick, {make(stick, row, firstMoved(row.asRead->cues, 3.0))});
        check(result.error.isEmpty() && result.skippedIds.isEmpty(), name + ": the change saves");
        const std::optional<Track> after = storedRow(stick, format);
        check(after && !after->cues.empty()
                  && closeTo(after->cues.front().positionMs, row.stored->cues.front().positionMs + 3.0),
              name + ": the first cue moved: " + (after ? describe(after->cues) : std::string("unread")));
        const std::optional<CueOrigins> record = recordOf(row.catalogPath, *row.stored);
        bool held = false;
        if (record) {
            for (const CueOrigin &line : record->cues) {
                held = held
                    || (line.library == library && line.movedBy == movedBy && line.lastBy == movedBy
                        && closeTo(line.origin.positionMs, row.stored->cues.front().positionMs));
            }
        }
        check(held, name + ": the record holds where the cue was, first moved by " + movedBy + ": "
                        + (record ? describe(*record) : std::string("no record")));
    }
    {
        const Stick stick = freshStick(name + "_refused");
        const PathRow row = pathRow(stick, format);
        if (!row.stored || !row.asRead) {
            return check(false, name + ": the fixture's row");
        }
        const fs::path recordFile = pathFromUtf8(cueOriginsFileOf(row.catalogPath, *row.stored));
        fs::create_directories(recordFile);
        const SaveLoopResult result = save(stick, {make(stick, row, firstMoved(row.asRead->cues, 3.0))});
        check(result.error.isEmpty(), name + " refused: the save itself goes through");
        check(result.skippedIds.size() == 1, name + " refused: the track is left alone: "
                                                 + std::to_string(result.skippedIds.size()));
        const std::optional<Track> after = storedRow(stick, format);
        check(after && exactly(after->cues, row.stored->cues), name + " refused: its cues are untouched: "
                                                                   + (after ? describe(after->cues) : std::string("unread")));
        check(notesSay(result, QStringLiteral("could not be recorded")),
              name + " refused: the summary says so: " + result.notes.join(QLatin1Char('|')).toStdString());
        check(fs::is_directory(recordFile), name + " refused: the folder is left as it was");
    }
}

// A path's own skip: nothing written, no record.
void skippedWritesNothing(const std::string &name, const Stick &stick, const PathRow &row,
                          const std::optional<Track> &expected, const SaveLoopResult &result)
{
    check(result.error.isEmpty(), name + ": the save itself goes through");
    const std::optional<Track> after = storedRow(stick, row.stored->format);
    check(after && expected && exactly(after->cues, expected->cues),
          name + ": the cues are as they were: " + (after ? describe(after->cues) : std::string("unread")));
    const fs::path recordFile = pathFromUtf8(cueOriginsFileOf(row.catalogPath, *row.stored));
    check(!fs::exists(recordFile), name + ": and nothing is recorded");
}

// Records the move of the row's cues through a save, as Align does.
class RecordMoveForTest : public AlignCuesChange
{
public:
    RecordMoveForTest(std::string catalog, Track row, std::vector<CuePoint> before, std::vector<CuePoint> after)
        : AlignCuesChange(QString::fromStdString(catalog), row, {}, 0.0, 1)
        , m_catalog(std::move(catalog))
        , m_row(std::move(row))
        , m_before(std::move(before))
        , m_after(std::move(after))
    {
    }
    QString id() const override { return QStringLiteral("record-move"); }
    std::vector<BackupTarget> filesToBackup(SaveContext &) const override { return {}; }
    QStringList formatsTouched() const override { return {QStringLiteral("rekordbox")}; }
    ChangeOutcome apply(SaveContext &ctx) override
    {
        recordCueMoves(ctx, m_catalog, m_row, "rekordbox", m_before, m_after, "align-cues");
        return ChangeOutcome::success();
    }

private:
    std::string m_catalog;
    Track m_row;
    std::vector<CuePoint> m_before;
    std::vector<CuePoint> m_after;
};

// #487: the path key composes a Korean name a Mac lists in jamo since
// 2fc51b528. The record a Seabass before it kept of such a name, under the
// old key and in that key's file, is the name's record all the same: a save
// and a sync go on from it, where the cue was first, and a save leaves it
// under today's key only.
void koreanOldKey()
{
    const std::string jamo = "\xE1\x84\x92\xE1\x85\xA1\xE1\x86\xAB";  // "한" as a Mac lists it
    for (const bool throughSave : {true, false}) {
        const std::string what = std::string("korean old key, ") + (throughSave ? "a save" : "a sync");
        const Stick stick = freshStick(throughSave ? "korean_old_key_save" : "korean_old_key_sync");
        Track row;
        row.format = "rekordbox";
        row.filePath = stick.str() + "/Contents/" + jamo + ".mp3";
        row.analysisFile = "/PIONEER/USBANLZ/P000/0000/ANLZ0000.DAT";
        const std::string key = cueOriginsKeyOf(stick.pioneer(), row);
        const std::string oldKey = "contents/" + jamo + ".mp3";
        if (key == oldKey) {
            return check(false, what + ": setup: the key does not compose jamo");
        }
        local::StickCueOriginsStore(stick.root)
            .keep(domain::withCueMoves(CueOrigins{oldKey, "/Contents/" + jamo + ".mp3", {}},
                                       throughSave ? std::string("rekordbox") : cueOriginsLibraryOf(row.format, row.analysisFile),
                                       {hot(1, 1000.0)}, {hot(1, 1004.0)}, "align-cues", 1));
        if (throughSave) {
            const SaveLoopResult result =
                save(stick, {std::make_shared<RecordMoveForTest>(stick.pioneer(), row, std::vector{hot(1, 1004.0)},
                                                                 std::vector{hot(1, 1010.0)})});
            check(result.error.isEmpty(), what + ": the save failed: " + result.error.toStdString());
        } else {
            local::recordCueMovesNow(stick.pioneer(), row, {hot(1, 1004.0)}, {hot(1, 1010.0)}, "sync");
        }
        const local::CueOriginsLookup now = local::StickCueOriginsStore(stick.root).find(key);
        // A sync keeps both places until the cue is written (cueOriginsAhead()).
        check(now.status == local::CueOriginsLookup::Status::Found && !now.record.cues.empty()
                  && (now.record.cues.size() == 1 || !throughSave)
                  && std::all_of(now.record.cues.begin(), now.record.cues.end(),
                                 [](const CueOrigin &line) { return line.origin.positionMs == 1000.0; }),
              what + ": the record does not go on from where the cue was first: "
                  + (now.status == local::CueOriginsLookup::Status::Found ? describe(now.record) : now.error));
        if (throughSave) {
            const fs::path oldFile = local::cueOriginsFile(stick.root, oldKey);
            const bool oldGone = !fs::exists(oldFile)
                || local::lookupCueOrigins(local::parseCueOriginsFile(readAll(oldFile)), oldKey).status
                       == local::CueOriginsLookup::Status::None;
            check(oldGone, what + ": the record under the old key is still there");
        }
    }
}

std::optional<std::string> bytesOf(const fs::path &file)
{
    return fs::exists(file) ? std::optional<std::string>(readAll(file)) : std::nullopt;
}

// R2-S1 (#487): Undo Last Save of a save that took over the record under
// the old key puts that record's file back byte for byte, and today's file
// as it was: the lookup gives the first place again. Once after a save that
// ended, once after one cut off after it wrote its records and before it
// ended, undone from the records its note names.
void koreanOldKeyUndo()
{
    const std::string jamo = "\xE1\x84\x92\xE1\x85\xA1\xE1\x86\xAB";  // "한" as a Mac lists it
    for (const bool cutOff : {false, true}) {
        const std::string what = std::string("korean old key, undo after a save ") + (cutOff ? "cut off" : "that ended");
        const Stick stick = freshStick(cutOff ? "korean_old_key_undo_cut" : "korean_old_key_undo");
        Track row;
        row.format = "rekordbox";
        row.filePath = stick.str() + "/Contents/" + jamo + ".mp3";
        row.analysisFile = "/PIONEER/USBANLZ/P000/0000/ANLZ0000.DAT";
        const std::string key = cueOriginsKeyOf(stick.pioneer(), row);
        const std::string oldKey = "contents/" + jamo + ".mp3";
        if (key == oldKey) {
            return check(false, what + ": setup: the key does not compose jamo");
        }
        local::StickCueOriginsStore(stick.root)
            .keep(domain::withCueMoves(CueOrigins{oldKey, "/Contents/" + jamo + ".mp3", {}}, "rekordbox", {hot(1, 1000.0)},
                                       {hot(1, 1004.0)}, "align-cues", 1));
        const fs::path oldFile = local::cueOriginsFile(stick.root, oldKey);
        const fs::path todayFile = local::cueOriginsFile(stick.root, key);
        if (oldFile == todayFile) {
            return check(false, what + ": setup: both keys in one file");
        }
        const std::optional<std::string> oldBefore = bytesOf(oldFile);
        const std::optional<std::string> todayBefore = bytesOf(todayFile);
        // Cut off: the stick as the save left it at its last record write,
        // put back in its place once the save has run on.
        const fs::path left = fs::path(stick.root).concat("_left");
        std::error_code ec;
        fs::remove_all(left, ec);
        if (cutOff) {
            local::setCueOriginsAfterWriteHookForTesting([&](const std::string &) {
                fs::remove_all(left);
                fs::copy(stick.root, left, fs::copy_options::recursive);
            });
        }
        const SaveLoopResult result =
            save(stick, {std::make_shared<RecordMoveForTest>(stick.pioneer(), row, std::vector{hot(1, 1004.0)}, std::vector{hot(1, 1010.0)})});
        local::setCueOriginsAfterWriteHookForTesting(nullptr);
        check(result.error.isEmpty(), what + ": the save failed: " + result.error.toStdString());
        const bool tookOver = !bytesOf(oldFile) || bytesOf(oldFile) != oldBefore;
        check(tookOver, what + ": setup: the save left the old key's record as it was");
        std::vector<UndoableBackup> records = lastBackups();
        if (cutOff) {
            if (!fs::exists(left)) {
                return check(false, what + ": setup: no record was written");
            }
            fs::remove_all(stick.root);
            fs::rename(left, stick.root);
            // Before finish(): today's record written, the old one not yet taken away.
            check(bytesOf(todayFile) != todayBefore && bytesOf(oldFile) == oldBefore,
                  what + ": setup: not cut off between today's record and the old one's going");
            const std::string backupDir = infrastructure::backup::backupDirForStickRoot(stick.str());
            const std::vector<std::string> ids = infrastructure::backup::interruptedSaveRecords(backupDir);
            check(!ids.empty(), what + ": setup: the stick holds no note of the save");
            records.clear();
            for (const std::string &id : ids) {
                records.push_back({QString::fromStdString(backupDir), QString::fromStdString(id), {}, {}});
            }
        }
        const SaveLoopResult undone = save(stick, {std::make_shared<RestoreBackupsChange>(records)});
        check(undone.error.isEmpty(), what + ": Undo goes through: " + undone.error.toStdString());
        check(bytesOf(oldFile) == oldBefore, what + ": the old key's record is not back byte for byte");
        check(bytesOf(todayFile) == todayBefore, what + ": today's key's file is not as it was");
        const local::CueOriginsLookup found = local::StickCueOriginsStore(stick.root).find(key);
        check(found.status == local::CueOriginsLookup::Status::Found && found.record.cues.size() == 1
                  && found.record.cues.front().origin.positionMs == 1000.0,
              what + ": the lookup does not give the first place again: "
                  + (found.status == local::CueOriginsLookup::Status::Found ? describe(found.record) : found.error));
    }
}

// Has the save write Engine's m.db in a scratch copy, as one of many
// changes to a small library does.
class ScratchCopyForTest : public AlignCuesChange
{
public:
    explicit ScratchCopyForTest(const std::string &engine)
        : AlignCuesChange(QString::fromStdString(engine), Track{}, {}, 0.0, 1), m_engine(engine)
    {
    }
    QString id() const override { return QStringLiteral("scratch-copy"); }
    std::vector<BackupTarget> filesToBackup(SaveContext &) const override { return {}; }
    QStringList formatsTouched() const override { return {QStringLiteral("engine")}; }
    ChangeOutcome apply(SaveContext &ctx) override
    {
        const FormatWriteSession &session = sharedFormatWriteSession(ctx, "engine", m_engine, 100000, "test");
        check(session.usesScratch(), "m.db is written in a scratch copy");
        return ChangeOutcome::success();
    }

private:
    std::string m_engine;
};

// On: keepsOnPath() checks recordedFirst() instead of what a cue keeps.
bool &recordFirstOnly()
{
    static bool on = false;
    return on;
}

// The stick as a save stopped at the first write of the record leaves it
// (#241): copied there at that moment.
struct StoppedSave
{
    explicit StoppedSave(const Stick &from) : stick{fs::path(from.root).concat("_stopped")}
    {
        std::error_code ec;
        fs::remove_all(stick.root, ec);
        local::setCueOriginsAfterWriteHookForTesting([this, root = from.root](const std::string &) {
            if (!stopped) {
                stopped = true;
                fs::copy(root, stick.root, fs::copy_options::recursive);
            }
        });
    }
    ~StoppedSave() { local::setCueOriginsAfterWriteHookForTesting(nullptr); }
    Stick stick;
    bool stopped = false;
};

// Two saves over one row through the path, each first stopped once its
// record is on the stick. Stopped there no cue has moved, and nothing is
// offered that was not before: after the first stop nothing at all, after
// the second the first place, by the first save's line. `scratch`: in a
// scratch copy of m.db, which lands when the save ends.
void recordedFirst(const std::string &name, const std::string &format, const MakeChange &make, bool scratch = false,
                   int rounds = 2)
{
    const Stick stick = freshStick(name);
    const PathRow first = pathRow(stick, format);
    if (!first.stored || !first.asRead || first.stored->cues.empty()) {
        return check(false, name + ": the fixture's row with cues");
    }
    const std::string library = cueOriginsLibraryOf(format, first.stored->analysisFile);
    for (int round = 1; round <= rounds; ++round) {
        const std::string at = name + (scratch ? ", scratch copy, save " : ", save ") + std::to_string(round);
        PathRow row = first;
        row.stored = storedRow(stick, format);
        row.asRead = format == "engine" ? engineRowAsRead(stick) : row.stored;
        std::vector<std::shared_ptr<PendingChange>> changes;
        if (scratch) {
            changes.push_back(std::make_shared<ScratchCopyForTest>(stick.engine()));
        }
        // Put Back writes on in a line there is: Align makes it one.
        if (round == 1 && name.find("put-back") != std::string::npos) {
            changes.push_back(std::make_shared<AlignCuesChange>(row.catalog, *row.stored,
                                                                firstMoved(row.stored->cues, 3.0), 0.0, 1));
        } else {
            changes.push_back(make(stick, row, firstMoved(row.asRead->cues, 3.0)));
        }
        StoppedSave stop(stick);
        const SaveLoopResult result = save(stick, changes);
        check(result.error.isEmpty() && result.skippedIds.isEmpty(), at + ": saves");
        if (!stop.stopped) {
            return check(false, at + ": a record is written");
        }
        if (format == "onelibrary") {
            oneLibraryRows()[stop.stick.str()] = oneLibraryRows()[stick.str()];
        }
        const std::optional<Track> left = storedRow(stop.stick, format);
        check(left && exactly(left->cues, row.stored->cues),
              at + ": stopped once the record is written, no cue has moved: "
                  + (left ? describe(left->cues) : std::string("unread")));
        Track there = *row.stored;
        there.filePath = pathToUtf8(stop.stick.root / fs::relative(pathFromUtf8(there.filePath), stick.root));
        const std::optional<CueOrigins> record =
            recordOf(format == "engine" ? stop.stick.engine() : stop.stick.pioneer(), there);
        check(record.has_value(), at + ": stopped, the record reads");
        if (record && left) {
            const domain::CueOriginsRestore back = domain::restoredCues(*record, library, left->cues);
            check(back.restored == round - 1 && exactly(back.cues, first.stored->cues),
                  at + ": stopped, the first places: " + std::to_string(back.restored) + " " + describe(back.cues));
            for (const auto &state : domain::cueOriginStandings(*record, library, left->cues)) {
                check(state.standing == (round == 1 ? CueOriginStanding::Back : CueOriginStanding::Away),
                      at + ": stopped, the line stands as before the save");
            }
        }
        const std::optional<CueOrigins> ended = recordOf(row.catalogPath, *row.stored);
        std::size_t lines = 0;
        for (const CueOrigin &line : ended ? ended->cues : std::vector<CueOrigin>{}) {
            lines += line.library == library ? 1 : 0;
        }
        check(lines == 1, at + ": ended, one line: " + (ended ? describe(*ended) : std::string("no record")));
    }
}

domain::SyncPlan syncPlanOnto(const Stick &stick, const PathRow &engine, const std::vector<CuePoint> &cues)
{
    domain::SyncPlan plan;
    plan.kind = domain::SyncPlan::Kind::Conflict;
    plan.match.trackA = *rekordboxRow(stick);
    plan.match.trackB = *engine.asRead;
    plan.direction = domain::SyncPlan::Direction::ToB;
    plan.cuesToApply = cues;
    return plan;
}

void syncRecords()
{
    recordsAndRefuses("sync", "engine", "sync", [](const Stick &stick, const PathRow &row, const auto &cues) {
        return std::make_shared<SyncPlanChange>(stick.pioneerQ(), stick.engineQ(), syncPlanOnto(stick, row, cues), 1);
    });
}

void syncEmptyDat();
void syncUsbanlzGone();
void syncDamagedExt();
void syncEmptyDatOneLibrary();
void syncEmptyDatMissingExtOneLibrary();
void syncEmptyDatNamesLibrary();
std::shared_ptr<SyncPlanChange> syncOntoRekordbox(const Stick &stick, const PathRow &row,
                                                  const std::vector<CuePoint> &cues);

// The DJ moved Engine's cue on a player after the page read it: Sync's
// check leaves the track alone, and records nothing.
void syncSkip()
{
    const Stick stick = freshStick("sync_skip");
    const PathRow row = pathRow(stick, "engine");
    if (!row.stored || !row.asRead || row.stored->cues.empty()) {
        return check(false, "the fixture's Engine row with cues");
    }
    auto change = std::make_shared<SyncPlanChange>(stick.pioneerQ(), stick.engineQ(),
                                                   syncPlanOnto(stick, row, firstMoved(row.asRead->cues, 3.0)), 1);
    change->setCheckTargetAsRead(true);
    infrastructure::engine::LibdjinteropEngineCueWriter(stick.engine())
        .writeEngineStoredCues(row.stored->sourceId, firstMoved(row.stored->cues, 500.0));
    const std::optional<Track> played = engineRow(stick);
    const SaveLoopResult result = save(stick, {change});
    check(result.skippedIds.size() == 1, "sync skip: the track is left alone");
    skippedWritesNothing("sync skip", stick, row, played, result);
    syncEmptyDat();
    syncUsbanlzGone();
    syncDamagedExt();
    syncEmptyDatOneLibrary();
    syncEmptyDatMissingExtOneLibrary();
    syncEmptyDatNamesLibrary();
}

// A pulled stick can leave a .DAT of 0 bytes: Sync leaves the track
// alone and names it, instead of failing the whole save with a raw
// "bad magic" error. A healthy second track in the same save is written
// as usual.
void syncEmptyDat()
{
    const Stick stick = freshStick("sync_empty_dat");
    const PathRow row = pathRow(stick, "rekordbox");
    if (!row.stored || !row.asRead || row.stored->cues.empty()) {
        return check(false, "sync empty dat: the fixture's rekordbox row with cues");
    }
    const std::string otherFile = "beats-D-lame-44100.mp3";
    const std::optional<Track> other = rekordboxRowOf(stick, otherFile);
    const std::optional<Track> otherEngine = engineRowAsReadOf(stick, otherFile);
    if (!other || !otherEngine || other->cues.empty() || otherEngine->cues.empty()) {
        return check(false, "sync empty dat: the fixture's second row with cues");
    }
    const fs::path ext = pathFromUtf8(rb::extAnlzPath(stick.pioneer(), row.stored->analysisFile));
    const fs::path dat = pathFromUtf8(rb::datAnlzPath(stick.pioneer(), row.stored->analysisFile));
    const std::string extBefore = readAll(ext);
    {
        std::ofstream empty(dat, std::ios::binary | std::ios::trunc);
        check(empty.good(), "sync empty dat: the .DAT is replaced by an empty file");
    }
    check(fs::file_size(dat) == 0, "sync empty dat: the .DAT is 0 bytes");
    auto damaged = syncOntoRekordbox(stick, row, firstMoved(row.asRead->cues, 3.0));
    domain::SyncPlan plan;
    plan.kind = domain::SyncPlan::Kind::Conflict;
    plan.match.trackA = *other;
    plan.match.trackB = *otherEngine;
    plan.direction = domain::SyncPlan::Direction::ToA;
    plan.cuesToApply = firstMoved(other->cues, 3.0);
    auto healthy = std::make_shared<SyncPlanChange>(stick.pioneerQ(), stick.engineQ(), plan, 1);
    const SaveLoopResult result = save(stick, {damaged, healthy});
    check(result.error.isEmpty(), "sync empty dat: the save itself goes through: " + result.error.toStdString());
    check(result.skippedIds.size() == 1,
          "sync empty dat: the track is left alone: " + std::to_string(result.skippedIds.size()));
    check(result.leftAloneIds.size() == 1 && result.leftAloneIds.contains(damaged->id()),
          "sync empty dat: the damaged track is the one left alone: " + result.leftAloneIds.join(QLatin1Char(' ')).toStdString());
    check(result.appliedIds.contains(healthy->id()) && !result.leftAloneIds.contains(healthy->id())
              && !result.skippedIds.contains(healthy->id()),
          "sync empty dat: the healthy track is written: " + result.appliedIds.join(QLatin1Char(' ')).toStdString());
    const std::optional<Track> otherAfter = rekordboxRowOf(stick, otherFile);
    check(otherAfter && closeTo(otherAfter->cues.front().positionMs, other->cues.front().positionMs + 3.0),
          "sync empty dat: the healthy track's first cue moved: "
              + (otherAfter ? describe(otherAfter->cues) : std::string("unread")));
    const QString notes = result.notes.join(QLatin1Char(' '));
    check(notes.contains(QStringLiteral("analysis file for cue points")),
          "sync empty dat: the summary says why: " + notes.toStdString());
    const QString title = QString::fromStdString(row.stored->title.empty() ? row.stored->filename : row.stored->title);
    check(notes.contains(title), "sync empty dat: the summary names the track: " + notes.toStdString());
    check(!notes.contains(QStringLiteral("bad magic")) && !notes.contains(QStringLiteral("ANLZ")),
          "sync empty dat: no raw error in the summary: " + notes.toStdString());
    check(readAll(ext) == extBefore, "sync empty dat: the .EXT is byte for byte as it was");
    check(fs::file_size(dat) == 0, "sync empty dat: the .DAT is still 0 bytes");
    const std::optional<Track> after = rekordboxRow(stick);
    check(after && exactly(after->cues, row.stored->cues),
          "sync empty dat: the row's cues are exactly as they were: "
              + (after ? describe(after->cues) : std::string("unread")) + " against " + describe(row.stored->cues));
}

// The analysis folder gone in the middle of a save (the stick pulled):
// that is not a damaged file. The writer throws on the file it cannot
// open and the save fails with that error; no note calls anything
// damaged and nothing is left alone.
void syncUsbanlzGone()
{
    const Stick stick = freshStick("sync_usbanlz_gone");
    const PathRow row = pathRow(stick, "rekordbox");
    if (!row.stored || !row.asRead || row.stored->cues.empty()) {
        return check(false, "sync usbanlz gone: the fixture's rekordbox row with cues");
    }
    fs::rename(stick.root / "PIONEER" / "USBANLZ", stick.root / "PIONEER" / "USBANLZ_pulled");
    check(!fs::exists(stick.root / "PIONEER" / "USBANLZ"), "sync usbanlz gone: USBANLZ is gone");
    const SaveLoopResult result = save(stick, {syncOntoRekordbox(stick, row, firstMoved(row.asRead->cues, 3.0))});
    check(!result.error.isEmpty(), "sync usbanlz gone: the save gives an error: " + result.error.toStdString());
    check(result.skippedIds.isEmpty() && result.leftAloneIds.isEmpty(),
          "sync usbanlz gone: the track is not left alone: skipped " + std::to_string(result.skippedIds.size())
              + ", left alone " + std::to_string(result.leftAloneIds.size()));
    const QString notes = result.notes.join(QLatin1Char(' '));
    check(!notes.contains(QStringLiteral("damaged")),
          "sync usbanlz gone: no note says damaged: " + notes.toStdString());
}

// A .EXT cut off in the middle (not empty): the file is there, opens and
// reads, but is no analysis file. Sync leaves the track alone and names
// it, and the .DAT is byte for byte as it was.
void syncDamagedExt()
{
    const Stick stick = freshStick("sync_damaged_ext");
    const PathRow row = pathRow(stick, "rekordbox");
    if (!row.stored || !row.asRead || row.stored->cues.empty()) {
        return check(false, "sync damaged ext: the fixture's rekordbox row with cues");
    }
    const fs::path ext = pathFromUtf8(rb::extAnlzPath(stick.pioneer(), row.stored->analysisFile));
    const fs::path dat = pathFromUtf8(rb::datAnlzPath(stick.pioneer(), row.stored->analysisFile));
    const std::string extBefore = readAll(ext);
    const std::string datBefore = readAll(dat);
    {
        std::ofstream cut(ext, std::ios::binary | std::ios::trunc);
        cut << extBefore.substr(0, extBefore.size() / 2);
    }
    check(fs::file_size(ext) > 0 && fs::file_size(ext) < extBefore.size(),
          "sync damaged ext: the .EXT is cut off in the middle, not empty");
    const SaveLoopResult result = save(stick, {syncOntoRekordbox(stick, row, firstMoved(row.asRead->cues, 3.0))});
    check(result.error.isEmpty(), "sync damaged ext: the save itself goes through: " + result.error.toStdString());
    check(result.leftAloneIds.size() == 1 && result.skippedIds.size() == 1,
          "sync damaged ext: the track is left alone: left alone " + std::to_string(result.leftAloneIds.size()));
    const QString notes = result.notes.join(QLatin1Char(' '));
    check(notes.contains(QStringLiteral("analysis file for cue points")),
          "sync damaged ext: the summary says why: " + notes.toStdString());
    const QString title = QString::fromStdString(row.stored->title.empty() ? row.stored->filename : row.stored->title);
    check(notes.contains(title), "sync damaged ext: the summary names the track: " + notes.toStdString());
    check(!notes.contains(QStringLiteral("bad magic")) && !notes.contains(QStringLiteral("ANLZ")),
          "sync damaged ext: no raw error in the summary: " + notes.toStdString());
    check(readAll(dat) == datBefore, "sync damaged ext: the .DAT is byte for byte as it was");
    check(fs::file_size(ext) == extBefore.size() / 2, "sync damaged ext: the .EXT is still cut off");
    const std::optional<Track> after = rekordboxRow(stick);
    check(after && after->cues.empty(),
          "sync damaged ext: the row's cues do not read from the cut file: "
              + (after ? describe(after->cues) : std::string("unread")));
}

// The same onto a OneLibrary target: a 0-byte .DAT among the row's
// analysis files leaves the track alone and names it, instead of
// failing the whole save with a raw "bad magic" error.
void syncEmptyDatOneLibrary()
{
    const Stick stick = freshStick("sync_empty_dat_onelibrary");
    const PathRow row = pathRow(stick, "onelibrary");
    if (!row.stored || !row.asRead || row.stored->cues.empty()) {
        return check(false, "sync empty dat onelibrary: the fixture's OneLibrary row with cues");
    }
    const fs::path ext = pathFromUtf8(rb::extAnlzPath(stick.pioneer(), row.stored->analysisFile));
    const fs::path dat = pathFromUtf8(rb::datAnlzPath(stick.pioneer(), row.stored->analysisFile));
    check(fs::exists(dat), "sync empty dat onelibrary: the row's own analysis has a .DAT");
    const std::string extBefore = readAll(ext);
    {
        std::ofstream empty(dat, std::ios::binary | std::ios::trunc);
        check(empty.good(), "sync empty dat onelibrary: the .DAT is replaced by an empty file");
    }
    check(fs::file_size(dat) == 0, "sync empty dat onelibrary: the .DAT is 0 bytes");
    const SaveLoopResult result = save(stick, {syncOntoRekordbox(stick, row, firstMoved(row.asRead->cues, 3.0))});
    check(result.error.isEmpty(),
          "sync empty dat onelibrary: the save itself goes through: " + result.error.toStdString());
    check(result.leftAloneIds.size() == 1 && result.skippedIds.size() == 1,
          "sync empty dat onelibrary: the track is left alone: left alone "
              + std::to_string(result.leftAloneIds.size()));
    const QString notes = result.notes.join(QLatin1Char(' '));
    check(notes.contains(QStringLiteral("analysis file for cue points")),
          "sync empty dat onelibrary: the summary says why: " + notes.toStdString());
    const QString title = QString::fromStdString(row.stored->title.empty() ? row.stored->filename : row.stored->title);
    check(notes.contains(title), "sync empty dat onelibrary: the summary names the track: " + notes.toStdString());
    check(!notes.contains(QStringLiteral("bad magic")) && !notes.contains(QStringLiteral("ANLZ")),
          "sync empty dat onelibrary: no raw error in the summary: " + notes.toStdString());
    check(readAll(ext) == extBefore, "sync empty dat onelibrary: the .EXT is byte for byte as it was");
    check(fs::file_size(dat) == 0, "sync empty dat onelibrary: the .DAT is still 0 bytes");
}

// The same onto a OneLibrary target with the .EXT missing as well: the
// missing file is not among the row's cue files at all (only files that
// are there are), the 0-byte .DAT is, and the track is left alone with a
// note, instead of the save failing.
void syncEmptyDatMissingExtOneLibrary()
{
    const Stick stick = freshStick("sync_empty_dat_missing_ext_onelibrary");
    const PathRow row = pathRow(stick, "onelibrary");
    if (!row.stored || !row.asRead || row.stored->cues.empty()) {
        return check(false, "sync empty dat missing ext onelibrary: the fixture's OneLibrary row with cues");
    }
    const fs::path ext = pathFromUtf8(rb::extAnlzPath(stick.pioneer(), row.stored->analysisFile));
    const fs::path dat = pathFromUtf8(rb::datAnlzPath(stick.pioneer(), row.stored->analysisFile));
    check(fs::exists(ext) && fs::exists(dat),
          "sync empty dat missing ext onelibrary: the row's own analysis has both files");
    fs::remove(ext);
    check(!fs::exists(ext), "sync empty dat missing ext onelibrary: the .EXT is gone");
    {
        std::ofstream empty(dat, std::ios::binary | std::ios::trunc);
        check(empty.good(), "sync empty dat missing ext onelibrary: the .DAT is replaced by an empty file");
    }
    check(fs::file_size(dat) == 0, "sync empty dat missing ext onelibrary: the .DAT is 0 bytes");
    const SaveLoopResult result = save(stick, {syncOntoRekordbox(stick, row, firstMoved(row.asRead->cues, 3.0))});
    check(result.error.isEmpty(),
          "sync empty dat missing ext onelibrary: the save itself goes through: " + result.error.toStdString());
    check(result.leftAloneIds.size() == 1 && result.skippedIds.size() == 1,
          "sync empty dat missing ext onelibrary: the track is left alone: left alone "
              + std::to_string(result.leftAloneIds.size()));
    const QString notes = result.notes.join(QLatin1Char(' '));
    check(notes.contains(QStringLiteral("analysis file for cue points")),
          "sync empty dat missing ext onelibrary: the summary says why: " + notes.toStdString());
    const QString title = QString::fromStdString(row.stored->title.empty() ? row.stored->filename : row.stored->title);
    check(notes.contains(title), "sync empty dat missing ext onelibrary: the summary names the track: "
                                     + notes.toStdString());
    check(!notes.contains(QStringLiteral("bad magic")) && !notes.contains(QStringLiteral("ANLZ")),
          "sync empty dat missing ext onelibrary: no raw error in the summary: " + notes.toStdString());
    check(!fs::exists(ext), "sync empty dat missing ext onelibrary: the .EXT is still gone");
    check(fs::file_size(dat) == 0, "sync empty dat missing ext onelibrary: the .DAT is still 0 bytes");
}

// The same left-alone note when the same save also wrote the track's
// Engine cues: the note names the library that was left alone, not
// "nothing of the track was changed", which the Engine write makes
// untrue.
void syncEmptyDatNamesLibrary()
{
    const Stick stick = freshStick("sync_empty_dat_names_library");
    const PathRow rbRow = pathRow(stick, "rekordbox");
    const PathRow enRow = pathRow(stick, "engine");
    if (!rbRow.stored || !rbRow.asRead || rbRow.stored->cues.empty() || !enRow.stored || !enRow.asRead
        || enRow.stored->cues.empty()) {
        return check(false, "sync empty dat names library: the fixture's rows with cues");
    }
    const fs::path dat = pathFromUtf8(rb::datAnlzPath(stick.pioneer(), rbRow.stored->analysisFile));
    {
        std::ofstream empty(dat, std::ios::binary | std::ios::trunc);
        check(empty.good(), "sync empty dat names library: the .DAT is replaced by an empty file");
    }
    check(fs::file_size(dat) == 0, "sync empty dat names library: the .DAT is 0 bytes");
    auto damaged = syncOntoRekordbox(stick, rbRow, firstMoved(rbRow.asRead->cues, 3.0));
    auto toEngine = std::make_shared<SyncPlanChange>(stick.pioneerQ(), stick.engineQ(),
                                                     syncPlanOnto(stick, enRow, firstMoved(enRow.asRead->cues, 5.0)),
                                                     1);
    const SaveLoopResult result = save(stick, {damaged, toEngine});
    check(result.error.isEmpty(),
          "sync empty dat names library: the save itself goes through: " + result.error.toStdString());
    check(result.leftAloneIds.size() == 1 && result.leftAloneIds.contains(damaged->id()),
          "sync empty dat names library: the damaged track is the one left alone: "
              + result.leftAloneIds.join(QLatin1Char(' ')).toStdString());
    check(result.appliedIds.contains(toEngine->id()),
          "sync empty dat names library: the Engine change landed: "
              + result.appliedIds.join(QLatin1Char(' ')).toStdString());
    const std::optional<Track> engineAfter = engineRow(stick);
    check(engineAfter && closeTo(engineAfter->cues.front().positionMs, enRow.stored->cues.front().positionMs + 5.0),
          "sync empty dat names library: the Engine cue moved: "
              + (engineAfter ? describe(engineAfter->cues) : std::string("unread")));
    QString leftAloneNote;
    for (const QString &note : result.notes) {
        if (note.contains(QStringLiteral("left alone")) && note.contains(QStringLiteral("damaged"))) {
            leftAloneNote = note;
        }
    }
    check(!leftAloneNote.isEmpty(),
          "sync empty dat names library: the summary has the left-alone note: "
              + result.notes.join(QLatin1Char('|')).toStdString());
    check(leftAloneNote.contains(QStringLiteral("DeviceLibrary")),
          "sync empty dat names library: the note names the library left alone: " + leftAloneNote.toStdString());
    check(!leftAloneNote.contains(QStringLiteral("Engine")),
          "sync empty dat names library: the note names only that library: " + leftAloneNote.toStdString());
    check(!leftAloneNote.contains(QStringLiteral("Nothing of the track")),
          "sync empty dat names library: the note does not claim nothing was changed: "
              + leftAloneNote.toStdString());
    check(fs::file_size(dat) == 0, "sync empty dat names library: the .DAT is still 0 bytes");
}

// The track Copy Cues copies from: a second track of the stick, in the
// library of the copy it writes.
const char *const SourceFile = "beats-A-notag-44100.mp3";

void putOnStick(const Stick &stick, const Track &row, const std::vector<CuePoint> &cues);

std::optional<Track> copySourceOf(const Stick &stick, const QString &format)
{
    std::optional<Track> row;
    if (format == QLatin1String("engine")) {
        row = engineRowAsReadOf(stick, SourceFile);
    } else if (format == QLatin1String("onelibrary")) {
        infrastructure::onelibrary::OneLibraryReader reader(stick.pioneer(), infrastructure::ReadFor::Writing);
        std::vector<Track> rows = reader.readTracks();
        reader.fillCues(rows);
        row = rowOf(rows, SourceFile);
    } else {
        row = rekordboxRowOf(stick, SourceFile);
    }
    if (row) {
        row->format = format.toStdString();
    }
    return row;
}

// Copy Cues of `cues` onto the row, from a real source as the page has
// one (#424 reads the source again at Save): `cues` are written onto the
// second track first, and the source is that track read back.
DuplicatesCopyOp copyOnto(const Stick &stick, const QString &format, const PathRow &row,
                          const std::vector<CuePoint> &cues, double shiftMs)
{
    DuplicatesCopyOp op;
    const std::optional<Track> source = copySourceOf(stick, format);
    if (!source) {
        check(false, "the fixture's second track, to copy from");
    } else {
        if (format == QLatin1String("engine")) {
            putOnStick(stick, *source, cues);
        } else {
            // With their names, as rekordbox wrote the source's.
            rb::RekordboxCueWriter writer(stick.pioneer());
            writer.setWritesCueNames(true);
            writer.writeCuesToAnalysisFile(source->analysisFile, cues);
        }
        op.source = copySourceOf(stick, format).value_or(Track{});
        // In the reader's order; a cue with no colour gets the writer's.
        const bool holds = op.source.cues.size() == cues.size()
            && std::all_of(cues.begin(), cues.end(), [&](const CuePoint &want) {
                   return std::any_of(op.source.cues.begin(), op.source.cues.end(), [&](const CuePoint &have) {
                       CuePoint wanted = want;
                       if (wanted.color.empty()) {
                           wanted.color = have.color;
                       }
                       return exactly(have, wanted);
                   });
               });
        check(holds, "the source holds the cues to copy: " + describe(op.source.cues) + " against " + describe(cues));
    }
    op.targets = {*row.asRead};
    op.targetShiftMs = {shiftMs};
    return op;
}

void copyCuesRecords()
{
    recordsAndRefuses("copy_cues", "rekordbox", "copy-cues", [](const Stick &stick, const PathRow &row, const auto &cues) {
        return std::make_shared<CopyCuesChange>(QStringLiteral("rekordbox"), row.catalog, QStringLiteral("group"),
                                                copyOnto(stick, QStringLiteral("rekordbox"), row, cues, 0.0));
    });
}

// Every cue would land off the copy's end: the copy is not written, and
// nothing is recorded for it.
void copyCuesSkip()
{
    const Stick stick = freshStick("copy_cues_skip");
    const PathRow row = pathRow(stick, "rekordbox");
    if (!row.stored || !row.asRead || row.stored->cues.empty()) {
        return check(false, "the fixture's row with cues");
    }
    const SaveLoopResult result = save(
        stick, {std::make_shared<CopyCuesChange>(QStringLiteral("rekordbox"), row.catalog, QStringLiteral("group"),
                                                 copyOnto(stick, QStringLiteral("rekordbox"), row, firstMoved(row.asRead->cues, 3.0), 1.0e9))});
    skippedWritesNothing("copy cues skip", stick, row, row.stored, result);
}

void mergeCuesRecords()
{
    recordsAndRefuses("merge_cues", "engine", "merge-cues", [](const Stick &, const PathRow &row, const auto &cues) {
        domain::RestoreCandidate candidate;
        candidate.stickTrack = *row.asRead;
        candidate.localTrack = candidate.stickTrack;
        candidate.mergedCues = cues;
        return std::make_shared<MergeCuesChange>(QStringLiteral("engine"), row.catalog, candidate);
    });
}

void repairRecords()
{
    recordsAndRefuses("repair", "rekordbox", "duplicate-repair", [](const Stick &, const PathRow &row, const auto &cues) {
        domain::LibraryConsistencyIssue issue;
        issue.survivor = *row.asRead;
        issue.survivorCues = cues;
        return std::make_shared<RepairIssueChange>(row.catalog, issue, 1);
    });
}

domain::MetadataRestoreProposal restoreOf(const PathRow &row, const std::vector<CuePoint> &cues)
{
    domain::MetadataRestoreProposal proposal;
    proposal.stickTrack = *row.asRead;
    proposal.cues = cues;
    proposal.cuesOffered = true;
    return proposal;
}

void restoreMetadataRecords()
{
    recordsAndRefuses("restore_metadata", "rekordbox", "restore-metadata",
                      [](const Stick &, const PathRow &row, const auto &cues) {
                          return std::make_shared<RestoreMetadataChange>(
                              QStringLiteral("rekordbox"), row.catalog, QString::fromStdString(row.asRead->sourceId),
                              restoreOf(row, cues), 1);
                      });
}

void restoreMetadataOneLibraryRecords()
{
    recordsAndRefuses("restore_metadata_onelibrary", "onelibrary", "restore-metadata",
                      [](const Stick &, const PathRow &row, const auto &cues) {
                          return std::make_shared<RestoreMetadataChange>(
                              QStringLiteral("onelibrary"), row.catalog, QString::fromStdString(row.asRead->sourceId),
                              restoreOf(row, cues), 1);
                      });
}

// Cues not offered: none written, none recorded.
void restoreMetadataSkip()
{
    const Stick stick = freshStick("restore_metadata_skip");
    const PathRow row = pathRow(stick, "rekordbox");
    if (!row.stored || !row.asRead || row.stored->cues.empty()) {
        return check(false, "the fixture's row with cues");
    }
    domain::MetadataRestoreProposal proposal = restoreOf(row, firstMoved(row.asRead->cues, 3.0));
    proposal.cuesOffered = false;
    const SaveLoopResult result = save(
        stick, {std::make_shared<RestoreMetadataChange>(QStringLiteral("rekordbox"), row.catalog,
                                                        QString::fromStdString(row.asRead->sourceId), proposal, 1)});
    skippedWritesNothing("restore metadata skip", stick, row, row.stored, result);
}

// A byte for byte copy of File's audio in a folder of its own as a second
// DeviceLibrary row: the copy Clean Up removes. With `cues`, the copy has
// analysis files of its own that hold them (another track's files, the
// cues written over), so that a folded plan merges them as the scan's
// rows hand them over; without, it has no analysis and no cues.
std::optional<Track> deviceLibraryCopyOf(const Stick &stick, const Track &device, const std::vector<CuePoint> &cues = {})
{
    namespace rb = infrastructure::rekordbox;
    const fs::path audio = pathFromUtf8(device.filePath);
    const fs::path copy = audio.parent_path() / "removed copy" / audio.filename();
    fs::create_directories(copy.parent_path());
    fs::copy_file(audio, copy, fs::copy_options::overwrite_existing);
    std::string analysis;
    if (!cues.empty()) {
        const std::optional<Track> from = rekordboxRowOf(stick, "beats-A-notag-44100.mp3");
        if (!from || from->analysisFile.empty()) {
            return std::nullopt;
        }
        analysis = "/PIONEER/USBANLZ/P0CP/" + device.sourceId + "/ANLZ0000.DAT";
        const fs::path fromDir = (stick.root / pathFromUtf8(from->analysisFile.substr(1))).parent_path();
        const fs::path toDir = (stick.root / pathFromUtf8(analysis.substr(1))).parent_path();
        fs::create_directories(toDir);
        for (const char *extension : {"DAT", "EXT", "2EX"}) {
            const fs::path file = fromDir / (std::string("ANLZ0000.") + extension);
            if (fs::exists(file)) {
                fs::copy_file(file, toDir / file.filename(), fs::copy_options::overwrite_existing);
            }
        }
        rb::RekordboxCueWriter(stick.pioneer()).writeCuesToAnalysisFile(analysis, cues);
    }
    std::uint32_t id = 0;
    {
        rb::PdbRowWriter rows(pathToUtf8(stick.root / "PIONEER" / "rekordbox" / "export.pdb"));
        rb::PdbRowWriter::NewTrack row;
        row.pathOnStick = "/" + pathToGenericUtf8(fs::relative(copy, stick.root));
        row.title = device.title.empty() ? pathToUtf8(audio.stem()) : device.title;
        row.durationSeconds = static_cast<int>(std::lround(device.durationSeconds));
        row.sampleRateHz = 44100;
        row.date = "2026-11-28";
        row.analyzePath = analysis;
        id = rows.addTrack(row);
        if (!rows.commit()) {
            return std::nullopt;
        }
    }
    auto read = testing::deviceLibraryRowWithCues(stick.str(), std::to_string(id));
    if (read) {
        read->format = "rekordbox";
    }
    return read;
}

// A copy as Clean Up's scan hands it over: folded, its row in the browsed
// catalog its one catalog row, with that row's own cues, rating and
// comment. An unfolded plan on a stick with OneLibrary is one its save
// leaves alone (unfoldedWithOneLibraryUnsure(), #424).
Track folded(Track copy)
{
    if (!copy.catalogRows.empty() || copy.isUnreferenced) {
        return copy;
    }
    domain::CatalogRowRef row;
    row.format = copy.format;
    row.sourceId = copy.sourceId;
    row.cues = copy.cues;
    row.analysisFile = copy.analysisFile;
    row.bpm = copy.bpm;
    row.cueTimelineShiftMs = copy.cueTimelineShiftMs;
    row.cuesDamaged = copy.cuesDamaged;
    row.cueRateUnverified = copy.cueRateUnverified;
    row.annotation = {copy.rating, copy.comment};
    copy.catalogRows = {std::move(row)};
    return copy;
}

// The stick as an export without OneLibrary leaves it. Its Clean Up scan
// has one catalog to fold, so it hands over unfolded plans, whose merged
// cues may move the kept copy's; where OneLibrary is, #424 leaves such a
// plan alone, and a folded one only adds cues to the kept copy's own.
void withoutOneLibrary(const Stick &stick)
{
    namespace ol = infrastructure::onelibrary;
    std::error_code ec;
    fs::remove(pathFromUtf8(ol::OneLibraryCueWriter::dbPathFor(stick.pioneer())), ec);
    check(!ol::OneLibraryCueWriter::existsFor(stick.pioneer()), "the stick has no OneLibrary");
}

void cleanupRecords()
{
    // The record is declared with the save's backups, as every other
    // writer declares it.
    {
        const Stick stick = freshStick("cleanup_declares");
        const PathRow row = pathRow(stick, "rekordbox");
        const std::optional<Track> doomed = row.asRead ? deviceLibraryCopyOf(stick, *row.asRead) : std::nullopt;
        if (!row.asRead || !doomed) {
            return check(false, "the fixture's row and a copy to remove");
        }
        domain::DuplicateCleanupPlan plan;
        plan.survivor = *row.asRead;
        plan.toRemove = {*doomed};
        plan.group.tracks = {plan.survivor, *doomed};
        plan.removedShiftMs = {0.0};
        plan.mergedCuesForSurvivor = firstMoved(row.asRead->cues, 3.0);
        plan.mergedCuesForSurvivor.push_back(memory(7000.0));
        CleanupGroupChange change(QStringLiteral("rekordbox"), row.catalog, plan, 1);
        application::CancellationToken token;
        SaveContext ctx(token, application::NullProgressReporter::instance(), {}, stick.pioneerQ(), stick.engineQ());
        const std::string file = cueOriginsFileOf(stick.pioneer(), *row.asRead);
        bool declared = false;
        for (const BackupTarget &target : change.filesToBackup(ctx)) {
            declared = declared || (target.file == file && target.removeOnRestoreIfAbsent);
        }
        check(declared, "Clean Up declares the survivor's record in its backups");
    }
    // Clean Up moves a cue only on a stick without OneLibrary (withoutOneLibrary()).
    recordsAndRefuses("cleanup", "rekordbox", "cleanup", [](const Stick &stick, const PathRow &row, const auto &cues) {
        withoutOneLibrary(stick);
        const std::optional<Track> doomed = deviceLibraryCopyOf(stick, *row.asRead);
        if (!doomed) {
            check(false, "the copy to remove");
        }
        domain::DuplicateCleanupPlan plan;
        plan.survivor = *row.asRead;
        plan.toRemove = {doomed.value_or(Track{})};
        plan.group.tracks = {plan.survivor, plan.toRemove.front()};
        plan.removedShiftMs = {0.0};
        // Clean Up writes the survivor's cues only when the copies add
        // one: a memory cue of the copy's, and the survivor's first moved.
        plan.mergedCuesForSurvivor = cues;
        plan.mergedCuesForSurvivor.push_back(memory(7000.0));
        return std::make_shared<CleanupGroupChange>(QStringLiteral("rekordbox"), row.catalog, plan, 1);
    });
}

// ---- a damaged analysis file leaves one track alone, not the save (#291) ---

// The fixture's row of File with a 0-byte .DAT (a pulled stick leaves one),
// and a second row with cues whose files are whole.
struct DamagedStick
{
    Stick stick;
    PathRow row;
    std::optional<Track> other;
    fs::path ext;
    fs::path dat;
    std::string extBefore;
    std::string datBefore;
};

const char *const OtherFile = "beats-D-lame-44100.mp3";

// The fixture's row of File with its .DAT (or, with `ext`, its .EXT) cut
// to 0 bytes, as a pulled stick can leave it, and a second row with cues.
std::optional<DamagedStick> damagedStick(const std::string &name, bool ext = false)
{
    DamagedStick d{freshStick(name), {}, {}, {}, {}, {}, {}};
    d.row = pathRow(d.stick, "rekordbox");
    d.other = rekordboxRowOf(d.stick, OtherFile);
    if (!d.row.stored || !d.row.asRead || d.row.stored->cues.empty() || !d.other || d.other->cues.empty()) {
        check(false, name + ": the fixture's two rows with cues");
        return std::nullopt;
    }
    d.row.asRead->format = "rekordbox";
    d.other->format = "rekordbox";
    d.ext = pathFromUtf8(rb::extAnlzPath(d.stick.pioneer(), d.row.stored->analysisFile));
    d.dat = pathFromUtf8(rb::datAnlzPath(d.stick.pioneer(), d.row.stored->analysisFile));
    const fs::path &cut = ext ? d.ext : d.dat;
    {
        std::ofstream empty(cut, std::ios::binary | std::ios::trunc);
    }
    check(fs::exists(cut) && fs::file_size(cut) == 0, name + ": the analysis file is 0 bytes");
    d.extBefore = readAll(d.ext);
    d.datBefore = readAll(d.dat);
    check(!d.extBefore.empty() || !d.datBefore.empty(), name + ": the other analysis file is whole");
    return d;
}

// The save went through, `damaged` was left alone with the note, its files
// and cues as they were, and `healthy` (when given) was written.
void leftAloneWithNote(const std::string &name, const DamagedStick &d, const SaveLoopResult &result,
                       const QString &damaged, const QString &healthy = {})
{
    check(result.error.isEmpty(), name + ": the save itself goes through: " + result.error.toStdString());
    if (!damaged.isEmpty()) {
        check(result.leftAloneIds.contains(damaged),
              name + ": the damaged track is left alone: " + result.leftAloneIds.join(QLatin1Char(' ')).toStdString());
    }
    if (!healthy.isEmpty()) {
        check(result.appliedIds.contains(healthy) && !result.leftAloneIds.contains(healthy),
              name + ": the healthy track is written: " + result.appliedIds.join(QLatin1Char(' ')).toStdString());
    }
    const QString notes = result.notes.join(QLatin1Char(' '));
    check(notes.contains(QStringLiteral("analysis file for cue points")), name + ": the summary says why: " + notes.toStdString());
    const Track &stored = *d.row.stored;
    check(notes.contains(QString::fromStdString(stored.title.empty() ? stored.filename : stored.title)),
          name + ": the summary names the track: " + notes.toStdString());
    check(!notes.contains(QStringLiteral("bad magic")) && !notes.contains(QStringLiteral("ANLZ")),
          name + ": no raw error in the summary: " + notes.toStdString());
    check(readAll(d.ext) == d.extBefore, name + ": the .EXT is byte for byte as it was");
    check(readAll(d.dat) == d.datBefore, name + ": the .DAT is byte for byte as it was");
    // A 0-byte .EXT reads no cues; its bytes above are the proof then.
    if (!d.extBefore.empty()) {
        const std::optional<Track> after = rekordboxRow(d.stick);
        check(after && exactly(after->cues, stored.cues),
              name + ": the row's cues are exactly as they were: " + (after ? describe(after->cues) : std::string("unread")));
    }
}

std::shared_ptr<AddCueChange> addCueOnto(const Stick &stick, const Track &row)
{
    return std::make_shared<AddCueChange>(QStringLiteral("rekordbox"), stick.pioneerQ(), QString::fromStdString(row.sourceId),
                                          5000.0, QStringLiteral("hot"), 8, QStringLiteral("#ffcc00"), QString(), false,
                                          0.0, QStringLiteral("t"));
}

bool hasHotAt(const std::optional<Track> &row, int pad, double ms)
{
    return row && std::any_of(row->cues.begin(), row->cues.end(), [&](const CuePoint &c) {
               return c.kind == CuePoint::Kind::Hot && static_cast<int>(c.hotCueNumber) == pad && closeTo(c.positionMs, ms);
           });
}

bool hasMemoryAt(const std::optional<Track> &row, double ms)
{
    return row && std::any_of(row->cues.begin(), row->cues.end(), [&](const CuePoint &c) {
               return c.kind == CuePoint::Kind::Memory && closeTo(c.positionMs, ms);
           });
}

void damagedAddCue()
{
    const std::optional<DamagedStick> d = damagedStick("damaged_add_cue");
    if (!d) {
        return;
    }
    const auto damaged = addCueOnto(d->stick, *d->row.asRead);
    const auto healthy = addCueOnto(d->stick, *d->other);
    const SaveLoopResult result = save(d->stick, {damaged, healthy});
    leftAloneWithNote("damaged add cue", *d, result, damaged->id(), healthy->id());
    check(hasHotAt(rekordboxRowOf(d->stick, OtherFile), 8, 5000.0), "damaged add cue: the healthy track has the new cue");
}

void damagedCopyCues()
{
    const std::optional<DamagedStick> d = damagedStick("damaged_copy_cues");
    if (!d) {
        return;
    }
    // One group, two copies, one of them damaged: the whole group is left
    // alone and counted so, the healthy copy keeps its cues too. Written
    // in part, the group would count as copied while one copy did not get
    // the cues.
    std::vector<CuePoint> copied = firstMoved(d->row.asRead->cues, 3.0);
    copied.push_back(memory(7000.0));
    DuplicatesCopyOp op = copyOnto(d->stick, QStringLiteral("rekordbox"), d->row, copied, 0.0);
    op.targets = {*d->row.asRead, *d->other};
    op.targetShiftMs = {0.0, 0.0};
    const auto change =
        std::make_shared<CopyCuesChange>(QStringLiteral("rekordbox"), d->row.catalog, QStringLiteral("group"), op);
    const SaveLoopResult result = save(d->stick, {change});
    leftAloneWithNote("damaged copy cues", *d, result, change->id());
    check(result.leftAloneIds.size() == 1, "damaged copy cues: the group counts once as left alone: "
                                               + result.leftAloneIds.join(QLatin1Char(' ')).toStdString());
    const std::optional<Track> otherAfter = rekordboxRowOf(d->stick, OtherFile);
    check(otherAfter && exactly(otherAfter->cues, d->other->cues),
          "damaged copy cues: the healthy copy keeps its cues: "
              + (otherAfter ? describe(otherAfter->cues) : std::string("unread")));
    check(result.notes.join(QLatin1Char(' ')).contains(QStringLiteral("other copies in its group kept their cue points")),
          "damaged copy cues: the note says the group was left alone: " + result.notes.join(QLatin1Char('|')).toStdString());

    // Every copy of the group damaged: the group is left alone.
    const std::optional<DamagedStick> all = damagedStick("damaged_copy_cues_all");
    if (!all) {
        return;
    }
    const auto alone = std::make_shared<CopyCuesChange>(QStringLiteral("rekordbox"), all->row.catalog,
                                                        QStringLiteral("group"),
                                                        copyOnto(all->stick, QStringLiteral("rekordbox"), all->row, firstMoved(all->row.asRead->cues, 3.0), 0.0));
    leftAloneWithNote("damaged copy cues, the only copy", *all, save(all->stick, {alone}), alone->id());
}

std::shared_ptr<MergeCuesChange> mergeOnto(const PathRow &row, const Track &track)
{
    domain::RestoreCandidate candidate;
    candidate.stickTrack = track;
    candidate.localTrack = track;
    candidate.mergedCues = track.cues;
    candidate.mergedCues.push_back(memory(7000.0));
    return std::make_shared<MergeCuesChange>(QStringLiteral("rekordbox"), row.catalog, candidate);
}

void damagedMergeCues()
{
    const std::optional<DamagedStick> d = damagedStick("damaged_merge_cues");
    if (!d) {
        return;
    }
    const auto damaged = mergeOnto(d->row, *d->row.asRead);
    const auto healthy = mergeOnto(d->row, *d->other);
    const SaveLoopResult result = save(d->stick, {damaged, healthy});
    leftAloneWithNote("damaged merge cues", *d, result, damaged->id(), healthy->id());
    check(hasMemoryAt(rekordboxRowOf(d->stick, OtherFile), 7000.0), "damaged merge cues: the healthy track has the merged cue");
}

void damagedJunkCue()
{
    const std::optional<DamagedStick> d = damagedStick("damaged_junk_cue");
    if (!d) {
        return;
    }
    // The first cue of each, named as the one to take away.
    const auto damaged =
        std::make_shared<RemoveJunkCueChange>(d->row.catalog, *d->row.asRead, std::vector<CuePoint>{d->row.asRead->cues.front()});
    const auto healthy =
        std::make_shared<RemoveJunkCueChange>(d->row.catalog, *d->other, std::vector<CuePoint>{d->other->cues.front()});
    const SaveLoopResult result = save(d->stick, {damaged, healthy});
    leftAloneWithNote("damaged junk cue", *d, result, damaged->id(), healthy->id());
    const std::optional<Track> otherAfter = rekordboxRowOf(d->stick, OtherFile);
    check(otherAfter && otherAfter->cues.size() + 1 == d->other->cues.size(),
          "damaged junk cue: the healthy track lost the cue: " + (otherAfter ? describe(otherAfter->cues) : std::string("unread")));
}

std::size_t rowsOfFile(const Stick &stick, const std::string &file)
{
    infrastructure::rekordbox::KaitaiRekordboxReader reader(stick.pioneer());
    std::size_t n = 0;
    for (const Track &row : reader.readTracks()) {
        n += pathFromUtf8(row.filePath).filename() == pathFromUtf8(file) ? 1 : 0;
    }
    return n;
}

// Folded, as Clean Up's scan hands it over: the copy holds a memory cue the
// kept one lacks, which the kept one gains.
std::shared_ptr<CleanupGroupChange> cleanupOf(const Stick &stick, const PathRow &row, const Track &survivor)
{
    const std::optional<Track> doomed = deviceLibraryCopyOf(stick, survivor, {memory(7000.0)});
    if (!doomed) {
        check(false, "the copy to remove");
    }
    domain::DuplicateCleanupPlan plan;
    plan.survivor = folded(survivor);
    plan.toRemove = {folded(doomed.value_or(Track{}))};
    plan.group.tracks = {plan.survivor, plan.toRemove.front()};
    plan.removedShiftMs = {0.0};
    plan.mergedCuesForSurvivor = domain::mergedCuesFor(plan, "rekordbox");
    return std::make_shared<CleanupGroupChange>(QStringLiteral("rekordbox"), row.catalog, plan, 2);
}

void damagedCleanup()
{
    const std::optional<DamagedStick> d = damagedStick("damaged_cleanup");
    if (!d) {
        return;
    }
    const auto damaged = cleanupOf(d->stick, d->row, *d->row.asRead);
    const auto healthy = cleanupOf(d->stick, d->row, *d->other);
    check(rowsOfFile(d->stick, File) == 2 && rowsOfFile(d->stick, OtherFile) == 2, "damaged cleanup: two copies of each");
    const SaveLoopResult result = save(d->stick, {damaged, healthy});
    leftAloneWithNote("damaged cleanup", *d, result, damaged->id(), healthy->id());
    check(rowsOfFile(d->stick, File) == 2, "damaged cleanup: no copy of the damaged track is removed");
    check(rowsOfFile(d->stick, OtherFile) == 1, "damaged cleanup: the healthy group's copy is removed");
    check(hasMemoryAt(rekordboxRowOf(d->stick, OtherFile), 7000.0), "damaged cleanup: the healthy survivor has the merged cue");
}

// A damaged .EXT beside a whole .DAT is damaged the same: left alone.
void damagedExt()
{
    const std::optional<DamagedStick> d = damagedStick("damaged_ext", /*ext=*/true);
    if (!d) {
        return;
    }
    const auto damaged = mergeOnto(d->row, *d->row.asRead);
    const auto healthy = mergeOnto(d->row, *d->other);
    const SaveLoopResult result = save(d->stick, {damaged, healthy});
    leftAloneWithNote("damaged ext", *d, result, damaged->id(), healthy->id());
    check(hasMemoryAt(rekordboxRowOf(d->stick, OtherFile), 7000.0), "damaged ext: the healthy track has the merged cue");
}

// Copy Cues onto the OneLibrary row's own analysis, with its .DAT cut to
// 0 bytes and/or its .EXT taken away. `leftAlone` says what must come of
// it: left alone with a note and nothing written, or written.
struct OneLibraryDamage
{
    bool emptyDat = false;
    bool extGone = false;
};

// The cue table rows of OneLibrary row `contentId` (kind, inUsec), read
// straight from exportLibrary.db: the reader takes cues from the analysis
// files, which a missing .EXT leaves without any.
std::vector<std::pair<std::int64_t, std::int64_t>> oneLibraryCueTableOf(const Stick &stick, const std::string &contentId)
{
    namespace ol = infrastructure::onelibrary;
    std::vector<std::pair<std::int64_t, std::int64_t>> out;
    const std::string db = ol::OneLibraryCueWriter::dbPathFor(stick.pioneer());
    ol::SqlCipherLibrary lib;
    ol::SqlCipherDb conn(lib, db, /*readOnly=*/true);
    conn.exec(ol::oneLibraryKeyPragma(db));
    ol::SqlCipherStatement query(conn, "SELECT kind, inUsec FROM cue WHERE content_id = ? ORDER BY kind, inUsec");
    query.bindInt64(1, std::stoll(contentId));
    while (query.step()) {
        out.emplace_back(query.columnInt64(0), query.columnInt64(1));
    }
    return out;
}

// `sinceRead`: the damage comes after the page read the track, so the save
// finds it changed since (#424): left alone, named, nothing written,
// whatever the damage. Otherwise the page reads the stick as it is.
void copyOntoOneLibrary(const std::string &name, OneLibraryDamage damage, bool leftAlone, bool sinceRead = false)
{
    const Stick stick = freshStick(name);
    PathRow row = pathRow(stick, "onelibrary");
    if (!row.stored || !row.asRead || row.stored->cues.empty()) {
        return check(false, name + ": the fixture's OneLibrary row with cues");
    }
    const fs::path ext = pathFromUtf8(rb::extAnlzPath(stick.pioneer(), row.stored->analysisFile));
    const fs::path dat = pathFromUtf8(rb::datAnlzPath(stick.pioneer(), row.stored->analysisFile));
    check(fs::exists(ext) && fs::exists(dat), name + ": the row's own analysis has both files");
    if (damage.emptyDat) {
        std::ofstream empty(dat, std::ios::binary | std::ios::trunc);
    }
    if (damage.extGone) {
        fs::remove(ext);
    }
    const std::string extBefore = fs::exists(ext) ? readAll(ext) : "gone";
    const std::string datBefore = readAll(dat);
    const auto tableBefore = oneLibraryCueTableOf(stick, row.stored->sourceId);
    if (!sinceRead) {
        row.stored = row.asRead = oneLibraryRow(stick);
        if (!row.asRead) {
            return check(false, name + ": the damaged row reads");
        }
    }
    std::vector<CuePoint> cues = row.asRead->cues;
    cues.push_back(memory(7000.0));
    const auto change = std::make_shared<CopyCuesChange>(QStringLiteral("onelibrary"), row.catalog, QStringLiteral("group"),
                                                         copyOnto(stick, QStringLiteral("onelibrary"), row, cues, 0.0));
    const SaveLoopResult result = save(stick, {change});
    check(result.error.isEmpty(), name + ": the save goes through: " + result.error.toStdString());
    const QString notes = result.notes.join(QLatin1Char(' '));
    const auto table = oneLibraryCueTableOf(stick, row.stored->sourceId);
    if (sinceRead) {
        check(result.leftAloneIds.contains(change->id()),
              name + ": the track is left alone: " + result.leftAloneIds.join(QLatin1Char(' ')).toStdString());
        check(notes.contains(QString::fromStdString(row.asRead->title)), name + ": the summary names it: " + notes.toStdString());
        check((fs::exists(ext) ? readAll(ext) : "gone") == extBefore && readAll(dat) == datBefore,
              name + ": the analysis files are byte for byte as they were");
        check(table == tableBefore, name + ": the cue table is as it was: " + std::to_string(table.size()) + " rows");
    } else if (leftAlone) {
        check(result.leftAloneIds.contains(change->id()),
              name + ": the track is left alone: " + result.leftAloneIds.join(QLatin1Char(' ')).toStdString());
        check(notes.contains(QStringLiteral("left alone on OneLibrary"))
                  && notes.contains(QStringLiteral("analysis file for cue points is damaged or empty")),
              name + ": the summary says where and why: " + notes.toStdString());
        // Damaged when the page read it, so neither changed since nor gone,
        // and said once.
        check(!notes.contains(QStringLiteral("changed on the stick"))
                  && !notes.contains(QStringLiteral("not on the stick any more"))
                  && notes.count(QStringLiteral("was left alone")) == 1,
              name + ": the summary says only that: " + notes.toStdString());
        check((fs::exists(ext) ? readAll(ext) : "gone") == extBefore && readAll(dat) == datBefore,
              name + ": the analysis files are byte for byte as they were");
        check(table == tableBefore, name + ": the cue table is as it was: " + std::to_string(table.size()) + " rows");
    } else {
        check(result.leftAloneIds.isEmpty() && result.appliedIds.contains(change->id()),
              name + ": the track is written: " + result.leftAloneIds.join(QLatin1Char(' ')).toStdString());
        check(!notes.contains(QStringLiteral("damaged")), name + ": no note says damaged: " + notes.toStdString());
        check(std::any_of(table.begin(), table.end(),
                          [](const auto &cue) { return cue.first == 0 && std::llabs(cue.second - 7000000) <= 1000; }),
              name + ": the cue table has the new memory cue: " + std::to_string(table.size()) + " rows");
    }
}

void damagedOneLibrary()
{
    // A 0-byte .DAT of the row's own analysis: left alone, the note names
    // OneLibrary and the damage.
    copyOntoOneLibrary("damaged_onelibrary", {.emptyDat = true}, /*leftAlone=*/true);
    // A missing .EXT fails nothing on OneLibrary: the writer passes the
    // analysis file by and writes the cue table alone, as before #291.
    copyOntoOneLibrary("damaged_onelibrary_ext_gone", {.extGone = true}, /*leftAlone=*/false);
    // A 0-byte .DAT beside a missing .EXT: left alone, as Sync does
    // (syncEmptyDatMissingExtOneLibrary()). Analyse again repairs both.
    copyOntoOneLibrary("damaged_onelibrary_ext_gone_dat_empty", {.emptyDat = true, .extGone = true}, /*leftAlone=*/true);
    // The .EXT gone after the page read the track: the track changed on
    // the stick since it was chosen, and is left alone (#424).
    copyOntoOneLibrary("damaged_onelibrary_ext_gone_since", {.extGone = true}, /*leftAlone=*/true, /*sinceRead=*/true);
}

// Clean Up whose kept copy's rekordbox files are whole but whose OneLibrary
// row, which gets the merged cues, has a 0-byte .DAT: the whole group is
// left alone, no copy removed, nothing of rekordbox written.
void damagedCleanupSecondary()
{
    const std::string name = "damaged cleanup secondary";
    const Stick stick = freshStick("damaged_cleanup_secondary");
    PathRow rbRow = pathRow(stick, "rekordbox");
    PathRow olRow = pathRow(stick, "onelibrary");
    if (!rbRow.asRead || !olRow.asRead || !olRow.stored || rbRow.asRead->cues.empty()) {
        return check(false, name + ": the fixture's rows");
    }
    const fs::path rbExt = pathFromUtf8(rb::extAnlzPath(stick.pioneer(), rbRow.asRead->analysisFile));
    const fs::path rbDat = pathFromUtf8(rb::datAnlzPath(stick.pioneer(), rbRow.asRead->analysisFile));
    const fs::path olDat = pathFromUtf8(rb::datAnlzPath(stick.pioneer(), olRow.stored->analysisFile));
    check(olDat != rbDat, name + ": OneLibrary's row has analysis files of its own");
    // The kept copy's rekordbox row already has the copy's memory cue, its
    // OneLibrary row has a 0-byte .DAT, both as the page reads them.
    std::vector<CuePoint> rbCues = rbRow.asRead->cues;
    rbCues.push_back(memory(7000.0));
    rb::RekordboxCueWriter(stick.pioneer()).writeCuesToAnalysisFile(rbRow.asRead->analysisFile, rbCues);
    {
        std::ofstream empty(olDat, std::ios::binary | std::ios::trunc);
    }
    rbRow = {rbRow.catalog, rbRow.catalogPath, rekordboxRow(stick), rekordboxRow(stick)};
    olRow.stored = olRow.asRead = oneLibraryRow(stick);
    std::optional<Track> doomed = deviceLibraryCopyOf(stick, *rbRow.asRead, {memory(7000.0)});
    if (!rbRow.asRead || !olRow.asRead || !doomed) {
        return check(false, name + ": the rows and the copy to remove");
    }
    // The copy is a OneLibrary row too, naming its own file and analysis.
    const std::string olCopyId = testing::copyOneLibraryRow(stick.str(), olRow.asRead->sourceId);
    const std::string copyPath = "/" + pathToGenericUtf8(fs::relative(pathFromUtf8(doomed->filePath), stick.root));
    testing::execOnOneLibrary(stick.str(), "UPDATE content SET path = '" + copyPath + "', analysisDataFilePath = '"
                                               + doomed->analysisFile + "' WHERE content_id = " + olCopyId);
    std::optional<Track> olCopy = testing::oneLibraryRowWithCues(stick.str(), olCopyId);
    if (!olCopy || olCopy->analysisFile != doomed->analysisFile) {
        return check(false, name + ": the copy's OneLibrary row");
    }
    auto ref = [](const Track &row, const std::string &format) {
        domain::CatalogRowRef r = folded(row).catalogRows.front();
        r.format = format;
        return r;
    };
    // Folded, as the scan hands it over: the kept copy is a row in each.
    domain::DuplicateCleanupPlan plan;
    plan.survivor = *rbRow.asRead;
    plan.survivor.format = "rekordbox";
    plan.survivor.catalogRows = {ref(*rbRow.asRead, "rekordbox"), ref(*olRow.asRead, "onelibrary")};
    doomed->format = "rekordbox";
    doomed->catalogRows = {ref(*doomed, "rekordbox"), ref(*olCopy, "onelibrary")};
    plan.toRemove = {*doomed};
    plan.group.tracks = {plan.survivor, plan.toRemove.front()};
    plan.removedShiftMs = {0.0};
    plan.mergedCuesForSurvivor = domain::mergedCuesFor(plan, "rekordbox");
    // Only OneLibrary gains a cue from the copy, so only that catalog needs
    // the merged cues.
    check(!domain::catalogNeedsMergedCues(plan, "rekordbox") && domain::catalogNeedsMergedCues(plan, "onelibrary"),
          name + ": only OneLibrary gets the merged cues");
    const auto change = std::make_shared<CleanupGroupChange>(QStringLiteral("rekordbox"), rbRow.catalog, plan, 2);

    const std::string rbExtBefore = readAll(rbExt);
    const std::string rbDatBefore = readAll(rbDat);
    const auto olTableBefore = oneLibraryCueTableOf(stick, olRow.stored->sourceId);
    check(rowsOfFile(stick, File) == 2, name + ": two copies");

    const SaveLoopResult result = save(stick, {change});
    check(result.error.isEmpty(), name + ": the save goes through: " + result.error.toStdString());
    check(result.leftAloneIds.contains(change->id()),
          name + ": the group is left alone: " + result.leftAloneIds.join(QLatin1Char(' ')).toStdString());
    const QString notes = result.notes.join(QLatin1Char(' '));
    // The .DAT was 0 bytes when the page read it: damaged, not changed
    // since, and said once.
    check(notes.contains(QStringLiteral("left alone on OneLibrary: its analysis file for cue points is damaged or empty"))
              && notes.contains(QStringLiteral("none of its copies was removed")),
          name + ": the summary says where and that nothing was removed: " + notes.toStdString());
    check(!notes.contains(QStringLiteral("changed on the stick")) && notes.count(QStringLiteral("was left alone")) == 1,
          name + ": the summary says only that: " + notes.toStdString());
    check(rowsOfFile(stick, File) == 2, name + ": no copy is removed");
    check(readAll(rbExt) == rbExtBefore && readAll(rbDat) == rbDatBefore,
          name + ": rekordbox's analysis files are byte for byte as they were");
    check(fs::file_size(olDat) == 0, name + ": OneLibrary's .DAT is still 0 bytes");
    check(oneLibraryCueTableOf(stick, olRow.stored->sourceId) == olTableBefore, name + ": OneLibrary's cue table is as it was");
}

// Undo Last Save after a save that left a damaged track alone: the
// healthy track's change is undone, the damaged track's files (backed up
// with the save, as every change's are) come back as they were, 0 bytes
// and all, and nothing else of it changes.
void undoAfterLeftAlone()
{
    const std::optional<DamagedStick> d = damagedStick("undo_after_left_alone");
    if (!d) {
        return;
    }
    const auto damaged = addCueOnto(d->stick, *d->row.asRead);
    const auto healthy = addCueOnto(d->stick, *d->other);
    const SaveLoopResult result = save(d->stick, {damaged, healthy});
    leftAloneWithNote("undo after left alone", *d, result, damaged->id(), healthy->id());
    check(hasHotAt(rekordboxRowOf(d->stick, OtherFile), 8, 5000.0), "undo after left alone: the healthy track has the cue");
    const SaveLoopResult undone = undoLastSave(d->stick);
    check(undone.error.isEmpty(), "undo after left alone: Undo goes through: " + undone.error.toStdString());
    const std::optional<Track> otherAfter = rekordboxRowOf(d->stick, OtherFile);
    check(otherAfter && exactly(otherAfter->cues, d->other->cues),
          "undo after left alone: the healthy track's cue is gone again: "
              + (otherAfter ? describe(otherAfter->cues) : std::string("unread")));
    check(readAll(d->ext) == d->extBefore && readAll(d->dat) == d->datBefore,
          "undo after left alone: the damaged track's files are byte for byte as they were");
    const std::optional<Track> after = rekordboxRow(d->stick);
    check(after && exactly(after->cues, d->row.stored->cues), "undo after left alone: the damaged track's cues are as they were");
}

// A .EXT that is not there is not a damaged file: the writer throws on the
// file it cannot open and the save fails with that error, for every one of
// these changes that does not read the track again at Save. No note calls
// anything damaged. Copy Cues and Clean Up read their tracks again at Save
// (#424): the .EXT gone since the track was chosen is a change since, so
// the track is left alone, named, and nothing of it written.
void missingStillFails()
{
    using Make = std::function<std::shared_ptr<PendingChange>(const Stick &, const PathRow &)>;
    struct Kind
    {
        std::string name;
        Make make;
        bool readsAgain = false;
    };
    const std::vector<Kind> kinds = {
        {"add cue", [](const Stick &stick, const PathRow &row) { return addCueOnto(stick, *row.asRead); }},
        {"copy cues",
         [](const Stick &stick, const PathRow &row) {
             return std::make_shared<CopyCuesChange>(QStringLiteral("rekordbox"), row.catalog, QStringLiteral("group"),
                                                     copyOnto(stick, QStringLiteral("rekordbox"), row, firstMoved(row.asRead->cues, 3.0), 0.0));
         },
         true},
        {"merge cues", [](const Stick &, const PathRow &row) { return mergeOnto(row, *row.asRead); }},
        {"junk cue",
         [](const Stick &, const PathRow &row) {
             return std::make_shared<RemoveJunkCueChange>(row.catalog, *row.asRead,
                                                          std::vector<CuePoint>{row.asRead->cues.front()});
         }},
        {"cleanup", [](const Stick &stick, const PathRow &row) { return cleanupOf(stick, row, *row.asRead); }, true},
    };
    for (const auto &[kind, make, readsAgain] : kinds) {
        const std::string name = "missing " + kind;
        const Stick stick = freshStick("missing_still_fails");
        PathRow row = pathRow(stick, "rekordbox");
        if (!row.stored || !row.asRead || row.stored->cues.empty()) {
            check(false, name + ": the fixture's row with cues");
            continue;
        }
        row.asRead->format = "rekordbox";
        // Made first: Add Cue reads the track when it is made.
        const auto change = make(stick, row);
        const fs::path ext = pathFromUtf8(rb::extAnlzPath(stick.pioneer(), row.stored->analysisFile));
        const fs::path dat = pathFromUtf8(rb::datAnlzPath(stick.pioneer(), row.stored->analysisFile));
        fs::remove(ext);
        check(!fs::exists(ext), name + ": the .EXT is gone");
        const std::string datBefore = readAll(dat);
        const std::size_t rowsBefore = rowsOfFile(stick, File);
        const SaveLoopResult result = save(stick, {change});
        const QString notes = result.notes.join(QLatin1Char(' '));
        if (readsAgain) {
            check(result.error.isEmpty(), name + ": the save goes through: " + result.error.toStdString());
            check(result.leftAloneIds == QStringList{change->id()},
                  name + ": the track is left alone: " + result.leftAloneIds.join(QLatin1Char(' ')).toStdString());
            check(notes.contains(QString::fromStdString(row.asRead->title)), name + ": the summary names it: " + notes.toStdString());
            check(!fs::exists(ext) && readAll(dat) == datBefore && rowsOfFile(stick, File) == rowsBefore,
                  name + ": nothing of it is written");
        } else {
            check(!result.error.isEmpty(), name + ": the save gives an error");
            check(result.leftAloneIds.isEmpty() && result.skippedIds.isEmpty(),
                  name + ": the track is not left alone: " + result.leftAloneIds.join(QLatin1Char(' ')).toStdString());
        }
        check(!notes.contains(QStringLiteral("damaged")), name + ": no note says damaged: " + notes.toStdString());
    }
}

// ---- the cues in the first second, as they are at save time (#264) --------

// A hot cue in the first second, on a pad the fixture's tracks do not use.
constexpr int EarlyPad = 6;
constexpr double EarlyMs = 400.0;

CuePoint earlyCue()
{
    CuePoint cue;
    cue.kind = CuePoint::Kind::Hot;
    cue.hotCueNumber = EarlyPad;
    cue.positionMs = EarlyMs;
    return cue;
}

// The row's cues on the stick changed behind the app's back, on
// rekordbox's timeline.
void putOnStick(const Stick &stick, const Track &row, const std::vector<CuePoint> &cues)
{
    if (row.format == "engine") {
        infrastructure::engine::LibdjinteropEngineCueWriter(stick.engine()).writeHotCues(row.sourceId, cues);
    } else {
        rb::RekordboxCueWriter(stick.pioneer()).writeCuesToAnalysisFile(row.analysisFile, cues);
    }
}

// The mark of Engine's rekordbox import on row `id` of `mdb`.
bool setImportMark(const std::string &mdb, const std::string &id)
{
    sqlite3 *db = nullptr;
    const bool opened = sqlite3_open_v2(mdb.c_str(), &db, SQLITE_OPEN_READWRITE, nullptr) == SQLITE_OK;
    const std::string sql = "UPDATE PerformanceData SET thirdPartySourceId = 1 WHERE trackId = " + id;
    const bool done = opened && sqlite3_exec(db, sql.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK
        && sqlite3_changes(db) == 1;
    sqlite3_close(db);
    return done;
}

void startCuesNow()
{
    enum class Kind { Restore, RestoreAsStored, Copy, Junk };
    const auto changeOf = [](const Stick &stick, Kind kind, const std::string &format, const PathRow &row,
                             const std::vector<CuePoint> &cues) -> std::shared_ptr<PendingChange> {
        const QString f = QString::fromStdString(format);
        if (kind == Kind::Copy) {
            return std::make_shared<CopyCuesChange>(f, row.catalog, QStringLiteral("group"), copyOnto(stick, f, row, cues, 0.0));
        }
        if (kind == Kind::Junk) {
            // One further on is the one listed.
            return std::make_shared<RemoveJunkCueChange>(row.catalog, *row.asRead, std::vector<CuePoint>{cues.back()});
        }
        domain::MetadataRestoreProposal proposal = restoreOf(row, cues);
        proposal.stickTrack.catalogRows = {{.format = format,
                                            .sourceId = row.asRead->sourceId,
                                            .cues = row.asRead->cues,
                                            .analysisFile = row.asRead->analysisFile,
                                            .cueTimelineShiftMs = row.asRead->cueTimelineShiftMs}};
        proposal.cuesToleranceMs = 2.0;
        if (kind == Kind::RestoreAsStored) {
            proposal.cuesEngineShiftMs = row.asRead->cueTimelineShiftMs;
        }
        return std::make_shared<RestoreMetadataChange>(f, row.catalog, QString::fromStdString(row.asRead->sourceId),
                                                       proposal, 1);
    };
    const std::vector<std::pair<Kind, std::string>> kinds = {
        {Kind::Restore, "restore"}, {Kind::RestoreAsStored, "restore as stored"}, {Kind::Copy, "copy"}, {Kind::Junk, "junk"}};
    for (const std::string format : {"rekordbox", "onelibrary", "engine"}) {
        for (const auto &[kind, kindName] : kinds) {
            if (kind == Kind::RestoreAsStored && format != "engine") {
                continue;
            }
            for (const bool gone : {true, false}) {
                const std::string name = "start cues now, " + kindName + " " + format
                    + (gone ? ", removed since" : ", put on since");
                const Stick stick = freshStick("start_cues_now");
                PathRow row = pathRow(stick, format);
                if (!row.asRead || row.asRead->cues.empty()) {
                    check(false, name + ": the fixture's row with cues");
                    continue;
                }
                row.asRead->format = format;
                const std::vector<CuePoint> without = domain::withoutJunkCues(row.asRead->cues);
                check(!without.empty(), name + ": a cue further on");
                std::vector<CuePoint> with = without;
                with.push_back(earlyCue());
                // The scan, then the stick.
                putOnStick(stick, *row.asRead, gone ? with : without);
                row = pathRow(stick, format);
                row.asRead->format = format;
                check(hasHotAt(row.asRead, EarlyPad, EarlyMs) == gone, name + ": as scanned: " + describe(row.asRead->cues));
                putOnStick(stick, *row.asRead, gone ? without : with);

                const auto change = changeOf(stick, kind, format, row, without);
                const SaveLoopResult result = save(stick, {change});
                if (kind != Kind::Junk) {
                    // The stick changed after the choice: the track is left
                    // alone and named, the player's cue as the player left
                    // it, nothing written (#424).
                    const std::optional<Track> after = pathRow(stick, format).asRead;
                    check(result.error.isEmpty() && result.leftAloneIds == QStringList{change->id()},
                          name + ": left alone: " + result.error.toStdString());
                    check(result.notes.size() == 1
                              && result.notes.front().contains(QString::fromStdString(row.asRead->title)),
                          name + ": and named: " + result.notes.join(QLatin1Char('|')).toStdString());
                    check(after && hasHotAt(after, EarlyPad, EarlyMs) == !gone
                              && after->cues.size() == without.size() + (gone ? 0 : 1),
                          name + ": the stick's own, as the player left it: "
                              + (after ? describe(after->cues) : std::string("unread")));
                    continue;
                }
                check(result.error.isEmpty() && result.skippedIds.isEmpty(),
                      name + ": the change saves: " + result.error.toStdString());
                // Of the two strays listed, the one gone since is told apart.
                const bool missed = kind == Kind::Junk && gone;
                check(change->unitsSkipped() == (missed ? 1 : 0), name + ": "
                                                                      + std::to_string(change->unitsSkipped())
                                                                      + " counted as not removed");
                check(result.notes.size() == (missed ? 1 : 0),
                      name + ": and said: " + result.notes.join(QLatin1Char('|')).toStdString());
                const std::optional<Track> after = pathRow(stick, format).asRead;
                check(after && hasHotAt(after, EarlyPad, EarlyMs) == !gone,
                      name + ": the stick's own: " + (after ? describe(after->cues) : std::string("unread")));
                check(after && after->cues.size() == without.size() + (gone ? 0 : 1) - (kind == Kind::Junk ? 1 : 0),
                      name + ": and the others: " + (after ? describe(after->cues) : std::string("unread")));
            }
        }
        // The only stray listed, gone since: nothing to remove, so the whole
        // change is skipped and the track keeps what it has.
        {
            const std::string name = "start cues now, the only stray gone " + format;
            const Stick stick = freshStick("start_cues_now");
            PathRow row = pathRow(stick, format);
            if (!row.asRead) {
                check(false, name + ": the fixture's row");
                continue;
            }
            row.asRead->format = format;
            const std::vector<CuePoint> without = domain::withoutJunkCues(row.asRead->cues);
            std::vector<CuePoint> with = without;
            with.push_back(earlyCue());
            putOnStick(stick, *row.asRead, with);
            row = pathRow(stick, format);
            row.asRead->format = format;
            putOnStick(stick, *row.asRead, without);
            const SaveLoopResult result =
                save(stick, {std::make_shared<RemoveJunkCueChange>(row.catalog, *row.asRead, std::vector<CuePoint>{})});
            check(result.error.isEmpty() && result.skippedIds.size() == 1, name + ": skipped, not counted as removed");
            check(result.notes.size() == 1, name + ": and said: " + result.notes.join(QLatin1Char('|')).toStdString());
            const std::optional<Track> after = pathRow(stick, format).asRead;
            check(after && after->cues.size() == without.size(),
                  name + ": its cues stay: " + (after ? describe(after->cues) : std::string("unread")));
        }
        // A cue on the pad of one written, put in the first second since the
        // scan or gone since: another number is replaced than the scan found,
        // and the summary says which.
        // Nothing is said where the stick is as scanned.
        enum class Since { Gone, PutOn, Same };
        for (const Kind kind : {Kind::Restore, Kind::RestoreAsStored, Kind::Copy}) {
            if (kind == Kind::RestoreAsStored && format != "engine") {
                continue;
            }
            for (const Since since : {Since::Gone, Since::PutOn, Since::Same}) {
                const bool gone = since == Since::Gone;
                const std::string name = std::string("start cues now, replaced by a ")
                    + (kind == Kind::Copy ? "copy " : kind == Kind::Restore ? "restore " : "restore as stored ") + format
                    + (gone ? ", gone since" : since == Since::PutOn ? ", put on since" : ", as scanned");
                const Stick stick = freshStick("start_cues_now");
                PathRow row = pathRow(stick, format);
                if (!row.asRead) {
                    check(false, name + ": the fixture's row");
                    continue;
                }
                row.asRead->format = format;
                const std::vector<CuePoint> without = domain::withoutJunkCues(row.asRead->cues);
                std::vector<CuePoint> with = without;
                with.push_back(earlyCue());
                putOnStick(stick, *row.asRead, since == Since::PutOn ? without : with);
                row = pathRow(stick, format);
                row.asRead->format = format;
                putOnStick(stick, *row.asRead, gone ? without : with);
                std::vector<CuePoint> written = without;
                written.push_back(earlyCue());
                written.back().positionMs = 9000.0;
                const auto change = changeOf(stick, kind, format, row, written);
                const SaveLoopResult result = save(stick, {change});
                const std::string said = result.notes.join(QLatin1Char('|')).toStdString();
                if (since != Since::Same) {
                    // The stick changed after the choice: the track is left
                    // alone and named, the player's cue as the player left
                    // it, nothing written (#424).
                    const std::optional<Track> after = pathRow(stick, format).asRead;
                    check(result.error.isEmpty() && result.leftAloneIds == QStringList{change->id()},
                          name + ": left alone: " + result.error.toStdString());
                    check(result.notes.size() == 1 && said.find(row.asRead->title) != std::string::npos,
                          name + ": and named: " + said);
                    check(after && hasHotAt(after, EarlyPad, EarlyMs) == !gone && !hasHotAt(after, EarlyPad, 9000.0)
                              && after->cues.size() == without.size() + (gone ? 0 : 1),
                          name + ": the stick's own, as the player left it, nothing written: "
                              + (after ? describe(after->cues) : std::string("unread")));
                    continue;
                }
                check(since != Since::Same || (result.error.isEmpty() && result.notes.isEmpty()),
                      name + ": nothing is said: " + said);
                check(since == Since::Same
                          || (result.error.isEmpty() && result.notes.size() == 1
                          && said.find(gone ? ": 0 cue point(s)" : ": 1 cue point(s)") != std::string::npos
                          && said.find(gone ? "not the 1 " : "not the 0 ") != std::string::npos),
                      name + ": the summary has the save's number: " + said);
                check(hasHotAt(pathRow(stick, format).asRead, EarlyPad, 9000.0), name + ": the cue is written");
            }
        }
        // Both in one save, whichever comes first: the stray goes, the
        // restored cue stays.
        for (const bool junkFirst : {true, false}) {
            const std::string name = "start cues now, one save " + format + (junkFirst ? ", junk first" : ", restore first");
            const Stick stick = freshStick("start_cues_now");
            PathRow row = pathRow(stick, format);
            if (!row.asRead) {
                check(false, name + ": the fixture's row");
                continue;
            }
            row.asRead->format = format;
            std::vector<CuePoint> cues = domain::withoutJunkCues(row.asRead->cues);
            cues.push_back(earlyCue());
            putOnStick(stick, *row.asRead, cues);
            row = pathRow(stick, format);
            row.asRead->format = format;
            cues.back().hotCueNumber = 7;
            cues.back().positionMs = 9000.0;
            const auto junk = std::make_shared<RemoveJunkCueChange>(row.catalog, *row.asRead, std::vector<CuePoint>{});
            const auto restore = changeOf(stick, Kind::Restore, format, row, cues);
            const SaveLoopResult result = save(stick, junkFirst ? std::vector<std::shared_ptr<PendingChange>>{junk, restore}
                                                                : std::vector<std::shared_ptr<PendingChange>>{restore, junk});
            check(result.error.isEmpty() && result.skippedIds.isEmpty(), name + ": saves: " + result.error.toStdString());
            const std::optional<Track> after = pathRow(stick, format).asRead;
            const std::string now = after ? describe(after->cues) : std::string("unread");
            check(after && !hasHotAt(after, EarlyPad, EarlyMs), name + ": the stray is gone: " + now);
            check(hasHotAt(after, 7, 9000.0), name + ": the restored cue is there: " + now);
        }
    }
    // rekordbox's two libraries name one analysis file: the second row of a
    // save finds what the first wrote, which is no change since the scan.
    // What another program changed is said by each, whatever wrote the file
    // before it in this save.
    const std::vector<std::pair<std::vector<Kind>, std::string>> pairs = {
        {{Kind::Restore, Kind::Restore}, "restore"},
        {{Kind::Copy, Kind::Copy}, "copy"},
        {{Kind::Junk, Kind::Junk}, "junk"},
        {{Kind::Junk, Kind::Restore}, "junk, then restore"},
        {{Kind::Junk, Kind::Copy}, "junk, then copy"}};
    for (const auto &[pair, pairName] : pairs) {
        for (const bool gone : {false, true}) {
            const std::string name = "start cues now, both libraries, " + pairName + (gone ? ", gone since" : "");
            const Stick stick = freshStick("start_cues_now");
            PathRow first = pathRow(stick, "rekordbox");
            PathRow second = first;
            const auto rows = first.asRead
                ? testing::giveOneLibraryItsOwnAnalysis(stick.str(), first.asRead->sourceId, true)
                : std::nullopt;
            const auto sharing = [&]() {
                return rows ? testing::oneLibraryRowWithCues(stick.str(), rows->shared) : std::nullopt;
            };
            second.asRead = sharing();
            if (!first.asRead || !second.asRead || first.asRead->analysisFile != second.asRead->analysisFile) {
                check(false, name + ": the fixture's rows of one analysis file");
                continue;
            }
            first.asRead->format = "rekordbox";
            const std::vector<CuePoint> without = domain::withoutJunkCues(first.asRead->cues);
            std::vector<CuePoint> with = without;
            with.push_back(earlyCue());
            putOnStick(stick, *first.asRead, with);
            first = pathRow(stick, "rekordbox");
            second.asRead = sharing();
            if (!second.asRead) {
                check(false, name + ": the sharing row is read again");
                continue;
            }
            first.asRead->format = "rekordbox";
            second.asRead->format = "onelibrary";
            if (gone) {
                putOnStick(stick, *first.asRead, without);
            }
            std::vector<CuePoint> written = without;
            written.push_back(earlyCue());
            written.back().positionMs = 9000.0;
            std::vector<std::shared_ptr<PendingChange>> changes;
            for (const auto &[format, row] : {std::pair{"rekordbox", first}, std::pair{"onelibrary", second}}) {
                const Kind kind = pair[changes.size()];
                changes.push_back(kind == Kind::Junk ? std::make_shared<RemoveJunkCueChange>(row.catalog, *row.asRead,
                                                                                             std::vector<CuePoint>{})
                                                     : changeOf(stick, kind, format, row, written));
            }
            const SaveLoopResult result = save(stick, changes);
            const std::optional<Track> after = sharing();
            check(after && !hasHotAt(after, EarlyPad, EarlyMs), name + ": the early cue is gone");
            if (gone) {
                // The one analysis file of both rows changed after the
                // choice: in each library a stray already gone is counted
                // as not removed, and a restore or copy is left alone and
                // named (#424). Nothing is written in either: the file
                // holds what the player left on it.
                for (std::size_t i = 0; i < changes.size(); ++i) {
                    const bool junk = pair[i] == Kind::Junk;
                    check(junk ? changes[i]->unitsSkipped() == 1 && result.skippedIds.contains(changes[i]->id())
                               : result.leftAloneIds.contains(changes[i]->id()),
                          name + ": " + std::to_string(i + 1) + " counted as " + (junk ? "not removed" : "left alone"));
                }
                check(result.error.isEmpty() && result.notes.size() == 2
                          && std::all_of(result.notes.begin(), result.notes.end(),
                                         [&](const QString &note) {
                                             return note.contains(QString::fromStdString(first.asRead->title));
                                         }),
                      name + ": said for both: " + result.notes.join(QLatin1Char('|')).toStdString());
                check(after && exactly(after->cues, without) && !hasHotAt(after, EarlyPad, 9000.0),
                      name + ": as the player left it in both: " + (after ? describe(after->cues) : std::string("unread")));
                continue;
            }
            check(result.error.isEmpty() && result.skippedIds.isEmpty() && changes[0]->unitsSkipped() == 0
                      && changes[1]->unitsSkipped() == 0,
                  name + ": counted as done in both");
            check(result.notes.isEmpty(), name + ": said: " + result.notes.join(QLatin1Char('|')).toStdString());
        }
    }
    // A row with the mark of Engine's rekordbox import holds its cues on
    // rekordbox's timeline: the stray seen there is the one on the stick.
    {
        const Stick stick = freshStick("start_cues_now");
        PathRow row = pathRow(stick, "engine");
        if (!row.asRead) {
            return check(false, "start cues now, marked row: the fixture's row");
        }
        check(row.asRead->cueTimelineShiftMs > 1.0, "start cues now, marked row: its file has a shift");
        std::vector<CuePoint> cues = domain::withoutJunkCues(row.asRead->cues);
        cues.push_back(earlyCue());
        infrastructure::engine::LibdjinteropEngineCueWriter(stick.engine()).writeEngineStoredCues(row.asRead->sourceId, cues);
        check(setImportMark(pathToUtf8(pathFromUtf8(stick.engine()) / "Database2" / "m.db"), row.asRead->sourceId),
              "start cues now, marked row: marked");
        row = pathRow(stick, "engine");
        row.asRead->format = "engine";
        check(row.asRead->engineCuesOnRekordboxTimeline && hasHotAt(row.asRead, EarlyPad, EarlyMs),
              "start cues now, marked row: the stray is there: " + describe(row.asRead->cues));
        const SaveLoopResult result =
            save(stick, {std::make_shared<RemoveJunkCueChange>(row.catalog, *row.asRead, std::vector<CuePoint>{})});
        const std::optional<Track> after = engineRowAsRead(stick);
        check(result.error.isEmpty() && after && after->cues.size() + 1 == row.asRead->cues.size()
                  && !hasHotAt(after, EarlyPad, EarlyMs),
              "start cues now, marked row: the stray is gone: " + (after ? describe(after->cues) : std::string("unread")));
    }
    // Engine's one memory cue is the player's CUE point, which its analysis
    // puts in the first second: never listed as a stray (#61), so it stays
    // when one is removed.
    {
        const Stick stick = freshStick("start_cues_now");
        PathRow row = pathRow(stick, "engine");
        if (!row.asRead) {
            return check(false, "start cues now, main cue: the fixture's row");
        }
        row.asRead->format = "engine";
        std::vector<CuePoint> cues = domain::withoutJunkCues(row.asRead->cues);
        std::erase_if(cues, [](const CuePoint &cue) { return cue.kind == CuePoint::Kind::Memory; });
        cues.push_back(earlyCue());
        cues.push_back(memory(300.0));
        putOnStick(stick, *row.asRead, cues);
        row = pathRow(stick, "engine");
        row.asRead->format = "engine";
        check(hasMemoryAt(row.asRead, 300.0), "start cues now, main cue: it is there: " + describe(row.asRead->cues));
        RemoveJunkCueChange counted(row.catalog, *row.asRead, {});
        check(counted.unitsWritten() == 1, "start cues now, main cue: one cue counted, not "
                                               + std::to_string(counted.unitsWritten()));
        const SaveLoopResult result =
            save(stick, {std::make_shared<RemoveJunkCueChange>(row.catalog, *row.asRead, std::vector<CuePoint>{})});
        const std::optional<Track> after = engineRowAsRead(stick);
        check(result.error.isEmpty() && after && !hasHotAt(after, EarlyPad, EarlyMs) && hasMemoryAt(after, 300.0),
              "start cues now, main cue: it stays, the stray goes: " + (after ? describe(after->cues) : std::string("unread")));
    }
    // A OneLibrary row whose .DAT is gone: whatever comes of the save, the
    // cues the .EXT holds are not emptied out.
    const Stick stick = freshStick("start_cues_now");
    PathRow row = pathRow(stick, "onelibrary");
    if (!row.asRead || row.asRead->cues.empty()) {
        return check(false, "start cues now, no .DAT: the fixture's row with cues");
    }
    row.asRead->format = "onelibrary";
    std::vector<CuePoint> cues = domain::withoutJunkCues(row.asRead->cues);
    cues.push_back(earlyCue());
    putOnStick(stick, *row.asRead, cues);
    fs::remove(pathFromUtf8(rb::datAnlzPath(stick.pioneer(), row.asRead->analysisFile)));
    row.asRead = oneLibraryRow(stick);
    row.asRead->format = "onelibrary";
    check(!row.asRead->cues.empty(), "start cues now, no .DAT: the scan reads cues");
    (void)save(stick, {std::make_shared<RemoveJunkCueChange>(row.catalog, *row.asRead, std::vector<CuePoint>{})});
    const std::optional<Track> after = oneLibraryRow(stick);
    check(after && after->cues.size() + 1 >= cues.size(),
          "start cues now, no .DAT: the cues further on stay: " + (after ? describe(after->cues) : std::string("unread")));
}

// ---- a cue that moves keeps its name, colour and the rest (#239) ----------

using testing::DjName;
using testing::DressedCue;
using testing::dressedCues;
using testing::LoopName;
using testing::MemoryName;

void dress(const Stick &stick, const Track &row, const std::vector<DressedCue> &cues = dressedCues())
{
    testing::dressAnalysisFiles(rb::extAnlzPath(stick.pioneer(), row.analysisFile),
                                rb::datAnlzPath(stick.pioneer(), row.analysisFile), cues);
}

std::map<std::string, std::string> analysisBytes(const Stick &stick, const Track &row)
{
    const std::string ext = rb::extAnlzPath(stick.pioneer(), row.analysisFile);
    std::map<std::string, std::string> out{{"EXT", readAll(pathFromUtf8(ext))},
                                           {"DAT", readAll(pathFromUtf8(rb::datAnlzPath(stick.pioneer(), row.analysisFile)))}};
    const fs::path twoEx = pathFromUtf8(ext.substr(0, ext.size() - 3) + "2EX");
    out["2EX"] = fs::exists(twoEx) ? readAll(twoEx) : "absent";
    return out;
}

void sameFiles(const std::map<std::string, std::string> &before, const std::map<std::string, std::string> &after,
               const std::string &what)
{
    for (const auto &[extension, bytes] : before) {
        check(bytes == after.at(extension), what + ": the ." + extension + " byte for byte (" + std::to_string(bytes.size())
                                                + " bytes before, " + std::to_string(after.at(extension).size()) + " after)");
    }
}

// The path moves every cue 150 ms later (the cue offset
// fix, which moves by little, 3) and then back: after the first save
// the analysis files are the dressed ones with nothing but times changed,
// and OneLibrary's table names the cues; after the second they are as
// before, byte for byte. With `growing` the path adds a memory cue of its
// own, so only the names and colours are looked at.
void keeps(const std::string &name, const std::string &format, const MakeChange &make, bool growing = false)
{
    if (recordFirstOnly()) {
        return recordedFirst("first_" + name, format, make, /*scratch=*/false, growing ? 1 : 2);
    }
    const Stick stick = freshStick("keeps_" + name);
    PathRow row = pathRow(stick, format);
    if (!row.stored) {
        return check(false, name + ": the fixture's row");
    }
    dress(stick, *row.stored);
    row.stored = row.asRead = storedRow(stick, format);
    const std::vector<CuePoint> dj = row.stored->cues;
    if (dj.size() != 6 || dj.front().comment != DjName) {
        return check(false, name + ": the dressed cues read: " + describe(dj));
    }
    const std::uint32_t by = name.starts_with("cue-offset") ? 3 : 150;
    const auto before = analysisBytes(stick, *row.stored);
    SaveLoopResult result = save(stick, {make(stick, row, movedBy(dj, by))});
    check(result.error.isEmpty() && result.skippedIds.isEmpty(), name + ": the move saves");
    std::optional<Track> after = storedRow(stick, format);
    if (!after) {
        return check(false, name + ": the row after the move");
    }
    const std::vector<CuePoint> expected = movedBy(dj, by);
    for (const CuePoint &cue : expected) {
        check(std::any_of(after->cues.begin(), after->cues.end(), [&](const CuePoint &now) { return exactly(now, cue); }),
              name + ": moved with its name, colour and loop: " + describe({cue}) + " in " + describe(after->cues));
    }
    // Clean Up moves cues only on a stick without OneLibrary
    // (withoutOneLibrary()): there is no table there to name them.
    if (infrastructure::onelibrary::OneLibraryCueWriter::existsFor(stick.pioneer())) {
        std::map<std::int64_t, std::string> table;
        for (const auto &[kind, comment] : oneLibraryCommentsOf(stick, File)) {
            table[kind] += comment;
        }
        check(table[1].find(DjName) != std::string::npos && table[4].find(LoopName) != std::string::npos
                  && table[0].find(MemoryName) != std::string::npos,
              name + ": OneLibrary's table has the names");
    } else {
        check(name.starts_with("cleanup"), name + ": OneLibrary is on the stick");
    }
    if (growing) {
        return;
    }
    const auto moved = analysisBytes(stick, *row.stored);
    std::vector<DressedCue> later = dressedCues();
    for (DressedCue &cue : later) {
        cue.timeMs += by;
        cue.endMs += cue.endMs ? by : 0;
    }
    dress(stick, *row.stored, later);
    sameFiles(analysisBytes(stick, *row.stored), moved, name + ", moved: only times differ");
    row.stored = row.asRead = after;
    result = save(stick, {make(stick, row, movedBy(after->cues, -static_cast<double>(by)))});
    check(result.error.isEmpty() && result.skippedIds.isEmpty(), name + ": the move back saves");
    sameFiles(before, analysisBytes(stick, *row.stored), name + ", moved and back");
}

// Sync onto the rekordbox side: `target` says which catalog it is.
std::shared_ptr<SyncPlanChange> syncOntoRekordbox(const Stick &stick, const PathRow &row, const std::vector<CuePoint> &cues)
{
    domain::SyncPlan plan;
    plan.kind = domain::SyncPlan::Kind::Conflict;
    plan.match.trackA = *row.asRead;
    plan.match.trackB = *engineRowAsRead(stick);
    plan.direction = domain::SyncPlan::Direction::ToA;
    plan.cuesToApply = cues;
    return std::make_shared<SyncPlanChange>(stick.pioneerQ(), stick.engineQ(), plan, 1);
}

void keepsOnPath(const std::string &path)
{
    for (const std::string &format : {std::string("rekordbox"), std::string("onelibrary")}) {
        const QString f = QString::fromStdString(format);
        const std::string name = path + "_" + format;
        if (path == "align") {
            keeps(name, format, [](const Stick &, const PathRow &row, const auto &cues) {
                return std::make_shared<AlignCuesChange>(row.catalog, *row.asRead, cues, 0.0, 1);
            });
        } else if (path == "put-back") {
            keeps(name, format, [](const Stick &, const PathRow &row, const auto &cues) {
                return std::make_shared<PutBackCuesChange>(row.catalog, *row.asRead, cues, 0.0, 1);
            });
        } else if (path == "sync") {
            keeps(name, format, [](const Stick &stick, const PathRow &row, const auto &cues) {
                return syncOntoRekordbox(stick, row, cues);
            });
        } else if (path == "cue-offset") {
            keeps(name, format, [](const Stick &stick, const PathRow &row, const auto &cues) {
                auto change = syncOntoRekordbox(stick, row, cues);
                change->setCheckTargetAsRead(true);
                return change;
            });
        } else if (path == "copy-cues") {
            keeps(name, format, [f](const Stick &stick, const PathRow &row, const auto &cues) {
                return std::make_shared<CopyCuesChange>(f, row.catalog, QStringLiteral("group"), copyOnto(stick, f, row, cues, 0.0));
            });
        } else if (path == "merge-cues") {
            keeps(name, format, [f](const Stick &, const PathRow &row, const auto &cues) {
                domain::RestoreCandidate candidate;
                candidate.stickTrack = *row.asRead;
                candidate.localTrack = candidate.stickTrack;
                candidate.mergedCues = cues;
                return std::make_shared<MergeCuesChange>(f, row.catalog, candidate);
            });
        } else if (path == "repair") {
            keeps(name, format, [](const Stick &, const PathRow &row, const auto &cues) {
                domain::LibraryConsistencyIssue issue;
                issue.survivor = *row.asRead;
                issue.survivorCues = cues;
                return std::make_shared<RepairIssueChange>(row.catalog, issue, 1);
            });
        } else if (path == "restore-metadata") {
            keeps(name, format, [f](const Stick &, const PathRow &row, const auto &cues) {
                return std::make_shared<RestoreMetadataChange>(f, row.catalog, QString::fromStdString(row.asRead->sourceId),
                                                               restoreOf(row, cues), 1);
            });
        } else if (path == "cleanup" && format == "rekordbox") {
            // Clean Up moves cues only on a stick without OneLibrary (withoutOneLibrary()).
            keeps(name, format, [](const Stick &stick, const PathRow &row, const auto &cues) {
                withoutOneLibrary(stick);
                domain::DuplicateCleanupPlan plan;
                plan.survivor = *row.asRead;
                plan.toRemove = {deviceLibraryCopyOf(stick, *row.asRead).value_or(Track{})};
                plan.group.tracks = {plan.survivor, plan.toRemove.front()};
                plan.removedShiftMs = {0.0};
                plan.mergedCuesForSurvivor = cues;
                plan.mergedCuesForSurvivor.push_back(memory(7000.0));
                return std::make_shared<CleanupGroupChange>(QStringLiteral("rekordbox"), row.catalog, plan, 1);
            }, /*growing=*/true);
        }
    }
}

void engineRecordedFirst(const std::string &path)
{
    const QString engine = QStringLiteral("engine");
    const MakeChange make = [&](const Stick &stick, const PathRow &row,
                                const std::vector<CuePoint> &cues) -> std::shared_ptr<PendingChange> {
        if (path == "align" || path == "put-back") {
            // On Engine's own timeline, as these two write.
            const std::vector<CuePoint> own = firstMoved(row.stored->cues, 3.0);
            if (path == "align") {
                return std::make_shared<AlignCuesChange>(row.catalog, *row.stored, own, 0.0, 1);
            }
            return std::make_shared<PutBackCuesChange>(row.catalog, *row.stored, own, 0.0, 1);
        }
        if (path == "sync") {
            return std::make_shared<SyncPlanChange>(stick.pioneerQ(), stick.engineQ(), syncPlanOnto(stick, row, cues), 1);
        }
        if (path == "copy-cues") {
            return std::make_shared<CopyCuesChange>(engine, row.catalog, QStringLiteral("group"), copyOnto(stick, engine, row, cues, 0.0));
        }
        if (path == "merge-cues") {
            domain::RestoreCandidate candidate;
            candidate.stickTrack = *row.asRead;
            candidate.localTrack = candidate.stickTrack;
            candidate.mergedCues = cues;
            return std::make_shared<MergeCuesChange>(engine, row.catalog, candidate);
        }
        if (path == "restore-metadata") {
            return std::make_shared<RestoreMetadataChange>(engine, row.catalog,
                                                           QString::fromStdString(row.asRead->sourceId),
                                                           restoreOf(row, cues), 1);
        }
        domain::LibraryConsistencyIssue issue;
        issue.survivor = *row.asRead;
        issue.survivorCues = cues;
        return std::make_shared<RepairIssueChange>(row.catalog, issue, 1);
    };
    for (const bool scratch : {false, true}) {
        recordedFirst("first_engine_" + path + (scratch ? "_scratch" : ""), "engine", make, scratch);
    }
}

// Sync writes Engine's cues over rekordbox's where Engine has a pad more:
// the same cues, one of them a millisecond earlier, in Engine's
// colours and with Engine's labels or none. rekordbox's stored names stay,
// as they do for a cue at the very same place; the colour is the plan's.
// An entry rekordbox does not hold as its own cue, a pad new in rekordbox
// or one holding another cue altogether, is written as a new entry, and
// since #335 that new entry gets Engine's name and colour with it.
void keepsEngineCues()
{
    const Stick stick = freshStick("keeps_engine_cues");
    PathRow row = pathRow(stick, "rekordbox");
    if (!row.stored) {
        return check(false, "the fixture's row");
    }
    dress(stick, *row.stored);
    row.stored = row.asRead = rekordboxRow(stick);
    const std::vector<CuePoint> engines = {hot(1, 999.4, "#00FF00", "Cue 1"), hot(2, 60000.0, "#112233", "elsewhere"),
                                           hot(3, 9000.0, "#445566", "added"), loop(4, 3352.0, 5007.0), hot(5, 90000.0)};
    const SaveLoopResult result = save(stick, {syncOntoRekordbox(stick, row, engines)});
    check(result.error.isEmpty() && result.skippedIds.isEmpty(), "the sync saves");
    std::map<int, CuePoint> now;
    const std::vector<CuePoint> stored = rekordboxRow(stick).value_or(Track{}).cues;
    for (const CuePoint &cue : stored) {
        now[cue.kind == CuePoint::Kind::Hot ? cue.hotCueNumber : 0] = cue;
    }
    check(now[1].comment == DjName && now[1].positionMs == 999.0 && now[1].color == "#00FF00",
          "a millisecond away, recoloured: the name stays, the colour is Engine's: " + describe(stored));
    check(now[4].comment == LoopName && now[4].color == "#00FF00" && now[4].loopEndMs == 5007.0,
          "at its very place, recoloured: the loop's name stays: " + describe({now[4]}));
    check(now[2].comment == "elsewhere" && now[2].positionMs == 60000.0 && now[2].color == "#112233",
          "another cue on pad 2, written as a new entry: Engine's name and colour: " + describe({now[2]}));
    check(now[5].comment.empty() && now[5].positionMs == 90000.0,
          "another cue on pad 5, Engine's of no name: none is written: " + describe({now[5]}));
    check(now[3].comment == "added" && now[3].positionMs == 9000.0 && now[3].color == "#445566",
          "the pad 3 new in rekordbox: Engine's name and colour go with it (#335): " + describe({now[3]}));
}

// Two memory cues a step apart, both moved by that step: the second's new
// place is free, the first's is the second's old one. Each keeps its own.
void keepsMemoryStep()
{
    const Stick stick = freshStick("keeps_memory_step");
    const std::optional<Track> row = rekordboxRow(stick);
    if (!row) {
        return check(false, "the fixture's row");
    }
    dress(stick, *row, {{0, 4000, 0, "first", 1, 3, 0, 0}, {0, 4500, 0, "second", 2, 5, 0, 0}, {0, 5000, 0, "", 3, 0, 0, 0}});
    const std::vector<CuePoint> dj = rekordboxRow(stick)->cues;
    rb::RekordboxCueWriter(stick.pioneer()).writeCuesToAnalysisFile(row->analysisFile, movedBy(dj, 500.0));
    const std::vector<CuePoint> now = rekordboxRow(stick)->cues;
    check(exactly(now, movedBy(dj, 500.0)), "each with its own name and colour: " + describe(now));
}

// The writer's matching rules the paths above do not settle alone, each on
// cues of its own: what is written over `stored`, and what it leaves.
void writerRules()
{
    const Stick stick = freshStick("writer_rules");
    const std::optional<Track> row = rekordboxRow(stick);
    if (!row) {
        return check(false, "the fixture's row");
    }
    const auto written = [&](const std::vector<DressedCue> &stored, const std::vector<CuePoint> &cues,
                             const std::vector<rb::MovedCue> &moved = {}) {
        dress(stick, *row, stored);
        rb::RekordboxCueWriter(stick.pioneer()).writeCuesToAnalysisFile(
            row->analysisFile, cues, rb::RekordboxCueWriter::Rewrite::Always, {}, moved);
        return rekordboxRow(stick).value_or(Track{}).cues;
    };
    const auto names = [](const std::vector<CuePoint> &cues) {
        std::string out;
        for (const CuePoint &cue : cues) {
            out += std::to_string(std::lround(cue.positionMs)) + " '" + cue.comment + "' ";
        }
        return out;
    };
    const auto is = [&](const std::string &what, const std::vector<CuePoint> &cues, const std::string &expected) {
        check(names(cues) == expected, what + ": " + names(cues) + "for " + expected);
    };
    const std::vector<DressedCue> pad{{1, 1000, 0, DjName, 507, 0, 42, 0x305AFF}};
    is("another name, far away", written(pad, {hot(1, 6000.0, "#00FF00", "Cue 1")}), "6000 '' ");
    is("the same, named as moved",
       written(pad, {hot(1, 6000.0, "#00FF00", "Cue 1")}, rb::movedCues({hot(1, 1000.0)}, {hot(1, 6000.0)})),
       std::string("6000 '") + DjName + "' ");
    is("the same name in another colour, 100 ms away", written(pad, {hot(1, 1100.0, "#00FF00", DjName)}),
       std::string("1100 '") + DjName + "' ");
    is("a new cue beside one at its place, which keeps its name",
       written({{0, 4000, 0, "x", 1, 3, 0, 0}}, {memory(4020.0), memory(4000.0)}), "4020 '' 4000 'x' ");
    is("two cues at one place, each entry given out once",
       written({{0, 4000, 0, "x", 1, 3, 0, 0}, {0, 4000, 0, "y", 2, 5, 0, 0}}, {memory(4000.0), memory(4000.0), memory(4000.0)}),
       "4000 'x' 4000 'y' 4000 '' ");
    const auto over = [&](const std::vector<CuePoint> &first, const std::vector<CuePoint> &then) {
        rb::RekordboxCueWriter(stick.pioneer()).writeCuesToAnalysisFile(row->analysisFile, first);
        rb::RekordboxCueWriter(stick.pioneer()).writeCuesToAnalysisFile(row->analysisFile, then);
        return rekordboxRow(stick).value_or(Track{}).cues;
    };
    dress(stick, *row, {{0, 4000, 0, "deleted one", 1, 3, 0, 0}});
    is("a deleted cue's name does not go to its nameless neighbour",
       over({memory(4000.0, "deleted one"), memory(4040.0)}, {memory(4015.0)}), "4015 '' ");
    // Nothing said, moved far, the cue before it deleted: the entry is
    // still the file's second (the number Seabass gives it at 30).
    dress(stick, *row, {});
    CuePoint red = memory(4000.0);
    red.color = "#FF0000";
    over({red, memory(5000.0)}, {memory(9000.0)});
    bool kept = false;
    for (const auto &section : rb::AnlzFile::readRaw(rb::extAnlzPath(stick.pioneer(), row->analysisFile)).sections) {
        if (section.fourcc == 0x50434F32u && section.rawBytes[15] == 0) {
            for (const rb::RawHotCueEntry &entry : rb::AnlzCueCodec::decodeHotCues(section.rawBytes, rb::CueListTypeMemory)) {
                kept = kept || (entry.timeMs == 9000 && entry.rawBytes[31] == 2);
            }
        }
    }
    check(kept, "a nameless cue moved far keeps its entry");
}

// The .DAT's memory list latest first, as rekordbox wrote testshark_t73's
// N2: moved cues keep that order, a new one goes in by its time, and the
// entries link up in the order they are in (#33). Earliest first stays too.
// And a place that went through Engine is the millisecond it was.
void legacyMemoryOrder()
{
    const Stick stick = freshStick("legacy_memory_order");
    const std::optional<Track> row = rekordboxRow(stick);
    if (!row) {
        return check(false, "the fixture's row");
    }
    const std::string dat = rb::datAnlzPath(stick.pioneer(), row->analysisFile);
    const auto be = [](const std::string &bytes, std::size_t at, std::size_t size) {
        std::uint32_t value = 0;
        for (std::size_t i = 0; i < size; ++i) {
            value = (value << 8) | static_cast<unsigned char>(bytes[at + i]);
        }
        return value;
    };
    // The times in file order, with the links read by hand.
    const auto list = [&] {
        std::string out;
        for (const auto &section : rb::AnlzFile::readRaw(dat).sections) {
            const std::string &b = section.rawBytes;
            if (section.fourcc != 0x50434F42u || be(b, 12, 4) != 0) {
                continue;
            }
            const std::uint32_t count = be(b, 18, 2);
            bool linked = be(b, 20, 4) == count - 1;
            for (std::uint32_t i = 0; i < count; ++i) {
                const std::size_t at = 24 + std::size_t{56} * i;
                out += std::to_string(be(b, at + 32, 4)) + " ";
                linked = linked && be(b, at + 24, 2) == (i == 0 ? 0xFFFFu : i - 1)
                    && be(b, at + 26, 2) == (i + 1 == count ? 0xFFFFu : i + 1);
            }
            out += linked ? "linked" : "NOT LINKED";
        }
        return out;
    };
    const auto is = [&](const std::string &what, const std::vector<CuePoint> &cues, const std::string &expected) {
        rb::RekordboxCueWriter(stick.pioneer()).writeCuesToAnalysisFile(row->analysisFile, cues);
        check(list() == expected, what + ": " + list() + " for " + expected);
    };
    const auto dressed = [&](std::vector<std::uint32_t> times) {
        std::vector<std::string> names;
        for (const std::uint32_t ms : times) {
            names.push_back("at " + std::to_string(ms));
        }
        std::vector<DressedCue> cues;
        for (std::size_t i = 0; i < times.size(); ++i) {
            cues.push_back({0, times[i], 0, names[i].c_str(), 0, 0, 0, 0});
        }
        dress(stick, *row, cues);
    };
    const auto at = [](double ms, double was) { return memory(ms, "at " + std::to_string(std::lround(was))); };
    dressed({9000, 5000, 1000});
    is("moved, given earliest first", {at(1100, 1000), at(5100, 5000), at(9100, 9000)}, "9100 5100 1100 linked");
    is("one new", {at(1100, 1000), at(5100, 5000), memory(7000.0, "new"), at(9100, 9000)}, "9100 7000 5100 1100 linked");
    is("one gone", {at(1100, 1000), memory(7000.0, "new"), at(9100, 9000)}, "9100 7000 1100 linked");
    dressed({1000, 5000, 9000});
    is("earliest first, given latest first, one new", {memory(9500.0, "new"), at(9000, 9000), at(5000, 5000), at(1000, 1000)},
       "1000 5000 9000 9500 linked");
    is("one moved past another", {at(6000, 1000), at(5000, 5000), at(9000, 9000), memory(9500.0, "new")},
       "5000 6000 9000 9500 linked");
    is("then a new one", {at(6000, 1000), at(5000, 5000), memory(5500.0, "newer"), at(9000, 9000)},
       "5000 5500 6000 9000 linked");
    dressed({5000, 1000, 9000});
    is("in no order, one new", {at(1000, 1000), memory(3000.0, "new"), at(5000, 5000), at(9000, 9000)},
       "5000 1000 9000 3000 linked");
    dressed({1000, 5000, 9000});
    is("through Engine, and really between two", {at(1000, 1000), at(4999.98, 5000), at(9000.7, 9000)}, "1000 5000 9000 linked");
}

// A FLAC's cues as rekordbox 7 wrote them say their place a second time
// after the colour; moved, that is zeroed and the rest kept. A cue that
// does not move keeps every byte.
void flacSeekData()
{
    const fs::path root = testing::scratchRoot() / "seabass_cue_origins_flac";
    std::error_code ec;
    fs::remove_all(root, ec);
    const std::string at = "/PIONEER/USBANLZ/P078/0001A792/ANLZ0000.DAT";
    const fs::path folder = root / "PIONEER" / "USBANLZ" / "P078" / "0001A792";
    fs::create_directories(folder);
    fs::copy(pathFromUtf8(SEABASS_SOURCE_DIR) / "tests" / "fixtures" / "testshark_t73" / "stick" / "PIONEER" / "USBANLZ"
                 / "P078" / "0001A792", folder, fs::copy_options::recursive);
    const std::string pioneer = pathToUtf8(root / "PIONEER");
    const auto hotEntries = [&] {
        std::vector<rb::RawHotCueEntry> out;
        for (const auto &section : rb::AnlzFile::readRaw(rb::extAnlzPath(pioneer, at)).sections) {
            if (section.fourcc == 0x50434F32u) {
                for (const rb::RawHotCueEntry &entry : rb::AnlzCueCodec::decodeHotCues(section.rawBytes)) {
                    out.push_back(entry);
                }
            }
        }
        return out;
    };
    const auto seek = [](const rb::RawHotCueEntry &entry) {
        const std::size_t comment = static_cast<unsigned char>(entry.rawBytes[43]);
        return entry.rawBytes.size() > 48 + comment ? entry.rawBytes.substr(48 + comment) : std::string();
    };
    const auto source = rb::anlzSourceForPioneerRoot(pioneer);
    const std::vector<CuePoint> cues = rb::readAnalysisFileCues(*source, at).value_or(std::vector<CuePoint>{});
    const std::vector<rb::RawHotCueEntry> before = hotEntries();
    if (cues.size() < 2 || before.size() != cues.size()
        || seek(before.back()).find_first_not_of('\0') == std::string::npos) {
        return check(false, "the fixture's cues, with seek data: " + describe(cues));
    }
    std::vector<CuePoint> one = cues;
    for (CuePoint &cue : one) {
        cue.positionMs += static_cast<std::uint32_t>(cue.positionMs) == before.back().timeMs ? 1000.0 : 0.0;
    }
    rb::RekordboxCueWriter(pioneer).writeCuesToAnalysisFile(at, one);
    const std::vector<rb::RawHotCueEntry> after = hotEntries();
    check(after.size() == before.size(), "as many cues");
    for (std::size_t i = 0; i < before.size() && i < after.size(); ++i) {
        if (before[i].timeMs != before.back().timeMs) {
            check(after[i].rawBytes == before[i].rawBytes, "a cue that stays keeps every byte");
            continue;
        }
        check(after[i].timeMs == before[i].timeMs + 1000 && after[i].rawBytes.size() == before[i].rawBytes.size()
                  && seek(after[i]).find_first_not_of('\0') == std::string::npos,
              "the moved cue has no seek data of its old place, at the same length");
        const std::size_t end = before[i].rawBytes.size() - seek(before[i]).size();
        check(after[i].rawBytes.substr(24, end - 24) == before[i].rawBytes.substr(24, end - 24),
              "its name and colour as they were");
    }
}

// Pad 1 "Intro"; Sync puts another cue on it, a minute on, Engine's and
// nameless; Analyse again moves that 5 ms and Restore original analysis
// back: it is not "Intro", though the record's one line went with it.
void replacedCueKeepsItsOwn()
{
    const std::vector<CuePoint> intro{hot(1, 1000.0, "#FF0000", "Intro")};
    std::vector<CuePoint> other{hot(1, 60000.0, "", "")};
    other.front().bareSeabassEntry = true;
    const std::vector<CuePoint> again = movedBy(other, 5.0);
    CueOrigins record = domain::withCueMoves(CueOrigins{"key", "/Contents/a.mp3", {}}, "rekordbox", intro, other, "sync", 100);
    record = domain::withCueMoves(record, "rekordbox", other, again, "analyse-again", 200);
    std::vector<CuePoint> back = other;
    check(domain::giveLostNamesBack(record, "rekordbox", again, back) == 0 && exactly(back, other),
          "the other cue gets nothing of Intro's: " + describe(back));
    std::vector<CuePoint> home = movedBy(other, -59000.0);
    check(domain::giveLostNamesBack(record, "rekordbox", again, home) == 1 && exactly(home, intro),
          "one that goes to Intro's place does: " + describe(home));

    // Black on an entry Seabass encoded is no colour, as the record's none
    // is: only the place is put back.
    const std::vector<CuePoint> plain{hot(1, 1000.0, "", "Intro")};
    std::vector<CuePoint> black = movedBy(plain, 5.0);
    record = domain::withCueMoves(CueOrigins{"key", "/Contents/a.mp3", {}}, "rekordbox", plain, black, "align-cues", 100);
    black.front().color = "#000000";
    black.front().bareSeabassEntry = true;
    check(domain::restoredCues(record, "rekordbox", black).cues.front().color == "#000000", "black is no other colour than none");
}

// Align 990 to 1000, the DJ moves the cue to 1020, Align to 1000 again: two
// lines end at 1000, and the second is the cue's. As the next save writes
// the record ahead of its move (to 1003), that is still so whether the cue
// moved or not.
void aheadOrder()
{
    const auto at = [](double ms) { return std::vector<CuePoint>{hot(1, ms)}; };
    CueOrigins was = domain::withCueMoves(CueOrigins{"key", "/Contents/a.mp3", {}}, "rekordbox", at(990.0), at(1000.0), "align", 100);
    was = domain::withCueMoves(was, "rekordbox", at(1020.0), at(1000.0), "align", 200);
    const CueOrigins updated = domain::withCueMoves(was, "rekordbox", at(1000.0), at(1003.0), "align", 300);
    const CueOrigins ahead = domain::cueOriginsAhead(was, updated);
    check(was.cues.size() == 2 && ahead.cues.size() == 3, "two lines, three ahead: " + std::to_string(ahead.cues.size()));
    const auto backFrom = [&](const std::string &what, const CueOrigins &record, double ms) {
        const domain::CueOriginsRestore back = domain::restoredCues(record, "rekordbox", at(ms));
        check(back.restored == 1 && back.cues.front().positionMs == 1020.0, what + ": back to 1020: " + describe(back.cues));
    };
    backFrom("before the save", was, 1000.0);
    backFrom("stopped before the cue moved", ahead, 1000.0);
    backFrom("stopped after", ahead, 1003.0);
    backFrom("saved", updated, 1003.0);

    const fs::path root = testing::scratchRoot() / "seabass_cue_origins_aside_names";
    const fs::path file = local::cueOriginsFile(root, "key");
    const local::StickCueOriginsStore store(root);
    const std::string first = store.asideNameFor(file, 5);
    check(store.asideNameFor(file, 5, {first}) == first + "-2", "a name given out is not given out again");
}

// Add Cue on a taken pad: the typed name is the cue's, in the analysis
// files and OneLibrary's table, and an empty one leaves it nameless; the
// other cues keep theirs.
void addCueName()
{
    for (const double off : {0.0, 40.0, 500.0}) {
        for (const std::string &typed : {std::string("TYPED \xc3\xbc"), std::string()}) {
            const Stick stick = freshStick("add_cue_name");
            const std::optional<Track> row = rekordboxRow(stick);
            if (!row) {
                return check(false, "the fixture's row");
            }
            dress(stick, *row);
            const SaveLoopResult result = save(
                stick, {std::make_shared<AddCueChange>(QStringLiteral("rekordbox"), stick.pioneerQ(),
                                                       QString::fromStdString(row->sourceId), 1000.0 + off,
                                                       QStringLiteral("hot"), 1, QStringLiteral("#ffcc00"),
                                                       QString::fromStdString(typed), false, 0.0, QStringLiteral("t"))});
            check(result.error.isEmpty(), "the cue is added");
            const std::vector<CuePoint> now = rekordboxRow(stick).value_or(Track{}).cues;
            const std::string at = "at +" + std::to_string(std::lround(off)) + " ms, typed '" + typed + "': " + describe(now);
            for (const CuePoint &cue : now) {
                if (cue.kind == CuePoint::Kind::Hot && cue.hotCueNumber == 1) {
                    check(cue.comment == typed && cue.color == "#FFCC00" && cue.positionMs == 1000.0 + off, at);
                } else if (cue.kind == CuePoint::Kind::Hot && cue.hotCueNumber == 4) {
                    check(cue.comment == LoopName, "the loop keeps its name, " + at);
                }
            }
            check(now.size() == 6, "six cues, " + at);
            for (const auto &[kind, comment] : oneLibraryCommentsOf(stick, File)) {
                check(kind != 1 || comment == typed, "OneLibrary's table says '" + comment + "', " + at);
            }
        }
    }
}

// A stick that lost its names to a build before #239, the cues back at
// their first place (Analyse again, then Restore original analysis, both
// the old ones): the record alone has the names. Put Back offers each and
// gives name and colour back.
void putBackLostName()
{
    const Stick stick = freshStick("put_back_lost_name");
    const std::optional<Track> found = rekordboxRow(stick);
    if (!found) {
        return check(false, "the fixture's row");
    }
    dress(stick, *found);
    const std::optional<Track> dj = rekordboxRow(stick);
    const std::string library = cueOriginsLibraryOf("rekordbox", dj->analysisFile);
    for (const double by : {3.0, -3.0}) {
        const std::optional<Track> now = rekordboxRow(stick);
        const SaveLoopResult moved = save(
            stick, {std::make_shared<AlignCuesChange>(stick.pioneerQ(), *now, movedBy(now->cues, by), 0.0, 5)});
        check(moved.error.isEmpty() && moved.skippedIds.isEmpty(), "moved");
    }
    testing::loseNames(rb::extAnlzPath(stick.pioneer(), dj->analysisFile), dressedCues());
    const std::optional<Track> nameless = rekordboxRow(stick);
    const std::optional<CueOrigins> record = recordOf(stick.pioneer(), *dj);
    if (!nameless || !record || !nameless->cues.front().comment.empty()) {
        return check(false, "the names are gone and the record is there");
    }
    const domain::CueOriginsRestore rest = domain::restoredCues(*record, library, nameless->cues);
    check(rest.restored == 5, "the five named cues are offered: " + std::to_string(rest.restored));
    const SaveLoopResult result =
        save(stick, {std::make_shared<PutBackCuesChange>(stick.pioneerQ(), *nameless, rest.cues, 0.0, rest.restored)});
    check(result.error.isEmpty() && result.skippedIds.isEmpty(), "the put-back saves");
    const std::optional<Track> home = rekordboxRow(stick);
    // Black is no colour either: which of the two a cue without one reads as
    // is up to its entry, and that is not put back.
    const auto blackAsNone = [](std::vector<CuePoint> cues) {
        for (CuePoint &cue : cues) {
            cue.color = domain::hasColour(cue.color) ? cue.color : std::string();
        }
        return cues;
    };
    check(home && exactly(blackAsNone(home->cues), blackAsNone(dj->cues)), "every name and colour back, the memory cue's too: "
                                                     + (home ? describe(home->cues) : std::string("unread")));
    check(home && domain::restoredCues(*record, library, home->cues).restored == 0, "nothing left to put back");
}

// The DJ renamed one cue in rekordbox and took another's name away after
// Seabass moved them: putting them back moves them and leaves both names
// as the DJ left them, and once they are back nothing is offered.
void putBackKeepsDjName()
{
    const Stick stick = freshStick("put_back_keeps_dj_name");
    const std::optional<Track> found = rekordboxRow(stick);
    if (!found) {
        return check(false, "the fixture's row");
    }
    dress(stick, *found);
    const std::optional<Track> dj = rekordboxRow(stick);
    const std::string library = cueOriginsLibraryOf("rekordbox", dj->analysisFile);
    save(stick, {std::make_shared<AlignCuesChange>(stick.pioneerQ(), *dj, movedBy(dj->cues, 3.0), 0.0, 5)});
    std::vector<DressedCue> since = dressedCues();
    for (DressedCue &cue : since) {
        cue.timeMs += 3;
        cue.endMs += cue.endMs ? 3 : 0;
        cue.name = cue.pad == 1 ? "Neu \xc3\xb6" : cue.pad == 4 ? "" : cue.name;
    }
    dress(stick, *dj, since);
    const std::optional<Track> now = rekordboxRow(stick);
    const std::optional<CueOrigins> record = recordOf(stick.pioneer(), *dj);
    if (!now || !record) {
        return check(false, "the row and the record");
    }
    const domain::CueOriginsRestore rest = domain::restoredCues(*record, library, now->cues);
    check(rest.restored == 6, "six to put back");
    const SaveLoopResult result =
        save(stick, {std::make_shared<PutBackCuesChange>(stick.pioneerQ(), *now, rest.cues, 0.0, rest.restored)});
    check(result.error.isEmpty() && result.skippedIds.isEmpty(), "the put-back saves");
    std::vector<CuePoint> expected = dj->cues;
    for (CuePoint &cue : expected) {
        if (cue.hotCueNumber == 1) {
            cue.comment = "Neu \xc3\xb6";
        } else if (cue.hotCueNumber == 4) {
            cue.comment.clear();
        }
    }
    const std::optional<Track> home = rekordboxRow(stick);
    check(home && exactly(home->cues, expected), "at their first places, named as the DJ left them: "
                                                     + (home ? describe(home->cues) : std::string("unread")));
    const std::optional<CueOrigins> after = recordOf(stick.pioneer(), *dj);
    check(home && after && domain::restoredCues(*after, library, home->cues).restored == 0, "nothing offered again");
}

// The same on Engine, whose rows say nothing of who wrote a label: paths
// that never write one (Align) leave a changed label the DJ's; Sync does
// write labels, so there the record's goes back when asked for.
void putBackEngineLabel()
{
    CueOrigins record{"k", "/k", {}};
    record = domain::withCueMoves(record, "engine", {hot(1, 1000.0, "", "DJ")}, {hot(1, 1003.0, "", "DJ")}, "align-cues", 1);
    auto back = domain::restoredCues(record, "engine", {hot(1, 1003.0, "", "renamed")});
    check(back.cues.front().comment == "renamed" && closeTo(back.cues.front().positionMs, 1000.0) && back.restored == 1,
          "moved by Align alone: the DJ's new label stays: " + describe(back.cues));
    record = domain::withCueMoves(record, "engine", {hot(1, 1003.0)}, {hot(1, 1010.0)}, "sync", 2);
    back = domain::restoredCues(record, "engine", {hot(1, 1010.0, "", "rekordbox's")});
    check(back.cues.front().comment == "rekordbox's", "written by Sync: the label stays: " + describe(back.cues));
    back = domain::restoredCues(record, "engine", {hot(1, 1010.0, "", "rekordbox's")}, {},
                                [](std::size_t) { return domain::CueOriginLook{true, false}; });
    check(back.cues.front().comment == "DJ", "and goes back when asked for: " + describe(back.cues));
}

// ---- the command line's sync ----------------------------------------------

// The fixture's file whose Engine hot cue Sync moves onto rekordbox's.
const char *const CliFile = "beats-B-lavc-44100.mp3";
// A copy of it, for a OneLibrary row of its own (cliSyncStartCue).
const char *const OwnCliFile = "beats-B-own-44100.mp3";

std::optional<Track> engineRowOf(const Stick &stick, const std::string &file)
{
    infrastructure::engine::LibdjinteropEngineReader reader(stick.engine());
    reader.setCorrectMp3CueTiming(false);
    return rowOf(reader.readAll(), file);
}

// Every Engine row but CliFile's taken away: Sync plans that one track
// onto Engine and nothing onto rekordbox (whose other rows name analysis
// files that are not on the fixture, which a copy onto them cannot write).
std::optional<Track> onlyCliFileOnEngine(const Stick &stick)
{
    const std::optional<Track> row = engineRowOf(stick, CliFile);
    if (!row) {
        return std::nullopt;
    }
    sqlite3 *db = nullptr;
    const std::string mdb = pathToUtf8(stick.root / "Engine Library" / "Database2" / "m.db");
    if (sqlite3_open(mdb.c_str(), &db) != SQLITE_OK) {
        sqlite3_close(db);
        return std::nullopt;
    }
    const std::string sql = "DELETE FROM Track WHERE id != " + row->sourceId + ";";
    const bool ok = sqlite3_exec(db, sql.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK;
    sqlite3_close(db);
    if (!ok || row->cues.empty()) {
        return ok ? row : std::nullopt;
    }
    // rekordbox's pad 2 as well, so that only its memory cue is missing and
    // the sync writes the row without a question: pad 1, in the first
    // second on Engine and just after it on rekordbox, is one cue.
    std::vector<CuePoint> cues = row->cues;
    cues.push_back(hot(2, 2026.0 - 1105 * 1000.0 / 44100));  // less the file's lead-in
    infrastructure::engine::LibdjinteropEngineCueWriter(stick.engine()).writeEngineStoredCues(row->sourceId, cues);
    return engineRowOf(stick, CliFile);
}

int lastExit = -1;

// This test's own path, for the probe below.
std::string selfPath;
constexpr const char *PrintRemovableMediaSetting = "--print-removable-media-setting";

// The environment the CLI runs in: this one, with removable media ignored,
// so a run never finds the developer's own sticks. Set on the process, not
// as a shell prefix: std::system() is cmd.exe on Windows, which took
// "SEABASS_IGNORE_REMOVABLE_MEDIA=1" for a command and never ran the CLI.
QProcessEnvironment cliEnvironment()
{
    QProcessEnvironment environment = QProcessEnvironment::systemEnvironment();
    environment.insert(QStringLiteral("SEABASS_IGNORE_REMOVABLE_MEDIA"), QStringLiteral("1"));
    return environment;
}

// Whether a process started that way really has the setting: this test,
// started again with the same environment, says what it was given, before
// the CLI is run at all.
bool settingReachesAStartedProcess()
{
    static int verdict = -1;
    if (verdict < 0) {
        QProcess probe;
        probe.setProcessEnvironment(cliEnvironment());
        probe.start(QString::fromStdString(selfPath), {QString::fromLatin1(PrintRemovableMediaSetting)});
        const bool finished = probe.waitForFinished(seabass::tests::HangLimitMs);
        const QString said = QString::fromUtf8(probe.readAllStandardOutput()).trimmed();
        verdict = finished && said == QStringLiteral("1") ? 1 : 0;
        if (verdict == 0) {
            std::cerr << "a started process was given SEABASS_IGNORE_REMOVABLE_MEDIA=[" << said.toStdString() << "]"
                      << std::endl;
        }
    }
    return verdict == 1;
}

std::string runCli(const Stick &stick, const std::string &name)
{
    if (!settingReachesAStartedProcess()) {
        // Never run the CLI where it could find a real stick.
        check(false, "SEABASS_IGNORE_REMOVABLE_MEDIA reaches the CLI");
        lastExit = -1;
        return {};
    }
    // An argument list, not a command line: no shell, no quoting rules.
    QProcess cli;
    cli.setProcessEnvironment(cliEnvironment());
    cli.setProcessChannelMode(QProcess::MergedChannels);
    cli.start(QString::fromUtf8(SEABASS_CLI),
              {QStringLiteral("sync"), QStringLiteral("--rekordbox"), QString::fromStdString(stick.pioneer()),
               QStringLiteral("--engine"), QString::fromStdString(stick.engine()), QStringLiteral("--auto")});
    const bool finished = cli.waitForFinished(seabass::tests::HangLimitMs);
    lastExit = finished && cli.exitStatus() == QProcess::NormalExit ? cli.exitCode() : -1;
    const std::string text = cli.readAll().toStdString();
    // Kept beside the stick as before, for a look after a failure.
    std::ofstream(stick.root.parent_path() / (name + ".txt"), std::ios::binary) << text;
    std::cout << text << "(exit " << lastExit << ")\n";
    return text;
}

// seabass-cli sync records where Engine's cue was before it moves it, and
// backs the new record up as absent; with a folder where the record goes,
// it leaves the track alone and says so.
void cliSyncRecords()
{
    {
        const Stick stick = freshStick("cli_sync");
        const std::optional<Track> before = onlyCliFileOnEngine(stick);
        if (!before || before->cues.empty()) {
            return check(false, "the fixture's Engine row of " + std::string(CliFile) + " with cues");
        }
        runCli(stick, "cli_sync");
        check(lastExit == 0, "the sync exits 0");
        const std::optional<Track> after = engineRowOf(stick, CliFile);
        check(after && !exactly(after->cues, before->cues),
              "Engine's cues moved: " + (after ? describe(after->cues) : std::string("unread")));
        const std::optional<CueOrigins> record = recordOf(stick.engine(), *before);
        bool held = false;
        if (record && after) {
            for (const CueOrigin &line : record->cues) {
                held = held || (line.library == "engine" && line.movedBy == "sync"
                                && closeTo(line.origin.positionMs, before->cues.front().positionMs));
            }
        }
        check(held, "the record holds where Engine's cue was, moved by sync: "
                        + (record ? describe(*record) : std::string("no record")));
        bool noted = false;
        const std::string recordFile = cueOriginsFileOf(stick.engine(), *before);
        for (const auto &entry : fs::directory_iterator(stick.root / "Seabass" / "backups")) {
            if (fs::exists(entry.path() / ".manifest")) {
                noted = noted || readAll(entry.path() / ".manifest").find(pathToGenericUtf8(fs::relative(pathFromUtf8(recordFile), stick.root)))
                                     != std::string::npos;
            }
        }
        check(noted, "the sync's backup notes the new record");
    }
    {
        const Stick stick = freshStick("cli_sync_refused");
        const std::optional<Track> before = onlyCliFileOnEngine(stick);
        if (!before) {
            return check(false, "the fixture's Engine row of " + std::string(CliFile));
        }
        const fs::path recordFile = pathFromUtf8(cueOriginsFileOf(stick.engine(), *before));
        fs::create_directories(recordFile);
        const std::string out = runCli(stick, "cli_sync_refused");
        check(lastExit == 0, "refused: the sync exits 0");
        check(out.find("where their cue points were first could not be recorded") != std::string::npos,
              "refused: the summary counts the track left alone");
        check(out.find("synced 0 track(s) to Engine") != std::string::npos, "refused: and does not count it synced");
        const std::optional<Track> after = engineRowOf(stick, CliFile);
        check(after && exactly(after->cues, before->cues), "refused: Engine's cues are untouched");
        check(fs::is_directory(recordFile), "refused: the folder is left as it was");
    }
}

// An earlier move left a line for Engine's first cue: the DJ's place
// 22 ms before where the cue is now. The sync moves the cue on (the line
// continued), but the write fails (another connection holds m.db's write
// lock): the record is put back byte for byte, the DJ's first place and
// the earlier last place with it, and the cue stays where it was.
void cliSyncWriteFails()
{
    const Stick stick = freshStick("cli_sync_write_fails");
    const std::optional<Track> before = onlyCliFileOnEngine(stick);
    if (!before || before->cues.empty()) {
        return check(false, "the fixture's Engine row of " + std::string(CliFile) + " with cues");
    }
    const std::string key = cueOriginsKeyOf(stick.engine(), *before);
    const CueOrigins earlier = domain::withCueMoves(CueOrigins{key, "/" + std::string(CliFile), {}}, "engine",
                                                    firstMoved(before->cues, -22.0), before->cues, "align-cues", 1);
    if (earlier.cues.size() != 1) {
        return check(false, "an earlier line: " + describe(earlier));
    }
    local::StickCueOriginsStore(stick.root).keep(earlier);
    const std::optional<Track> afterAlign = before;
    const fs::path recordFile = pathFromUtf8(cueOriginsFileOf(stick.engine(), *before));
    if (!fs::exists(recordFile)) {
        return check(false, "the earlier record on the stick");
    }
    const std::string recordBytes = readAll(recordFile);

    sqlite3 *db = nullptr;
    const std::string mdb = pathToUtf8(stick.root / "Engine Library" / "Database2" / "m.db");
    if (sqlite3_open(mdb.c_str(), &db) != SQLITE_OK
        || sqlite3_exec(db, "BEGIN IMMEDIATE;", nullptr, nullptr, nullptr) != SQLITE_OK) {
        sqlite3_close(db);
        return check(false, "the write lock on m.db");
    }
    const std::string out = runCli(stick, "cli_sync_write_fails");
    sqlite3_exec(db, "ROLLBACK;", nullptr, nullptr, nullptr);
    sqlite3_close(db);
    check(lastExit != 0, "the sync fails at the write");
    check(out.find("could not be recorded") == std::string::npos, "the record itself was written");
    check(readAll(recordFile) == recordBytes, "the record is put back byte for byte");
    const std::optional<Track> after = engineRowOf(stick, CliFile);
    check(after && exactly(after->cues, afterAlign->cues), "the cue stays where it was");

    // The same sync, the lock gone: it writes, and the record continues the
    // line (so the failed one above had something to put back).
    runCli(stick, "cli_sync_write_fails_again");
    check(lastExit == 0, "without the lock the sync goes through");
    const std::optional<CueOrigins> continued = recordOf(stick.engine(), *before);
    // The line as it was stays before it, for a sync that stops between
    // the record and the cue (#241); it says nothing once the cue moved.
    const std::optional<Track> synced = engineRowOf(stick, CliFile);
    check(continued && synced && continued->cues.back().movedBy == "align-cues" && continued->cues.back().lastBy == "sync"
              && domain::cueOriginStandings(*continued, "engine", synced->cues).size() == 1,
          "and the record continues the line then: " + (continued ? describe(*continued) : std::string("none")));
}

bool execOn(const fs::path &dbFile, const std::string &sql)
{
    sqlite3 *db = nullptr;
    const std::string path = pathToUtf8(dbFile);
    const bool ok = sqlite3_open(path.c_str(), &db) == SQLITE_OK
        && sqlite3_exec(db, sql.c_str(), nullptr, nullptr, nullptr) == SQLITE_OK;
    sqlite3_close(db);
    return ok;
}

// Engine's cue columns have no transaction over them: the sync's write
// fails after the hot cues are in (a trigger in m.db refuses the loops).
// The sync then puts everything back (#472): the cues are where they were,
// and no record says they moved.
void cliSyncEngineHalfLanded()
{
    const Stick stick = freshStick("cli_sync_engine_half");
    const std::optional<Track> before = onlyCliFileOnEngine(stick);
    if (!before || before->cues.empty()) {
        return check(false, "the fixture's Engine row of " + std::string(CliFile) + " with cues");
    }
    const fs::path mdb = stick.root / "Engine Library" / "Database2" / "m.db";
    if (!execOn(mdb, "CREATE TRIGGER seabass_test_no_loops BEFORE UPDATE OF loops ON PerformanceData "
                     "BEGIN SELECT RAISE(ABORT, 'loops refused by the test'); END;")) {
        return check(false, "the trigger in m.db");
    }
    const std::string out = runCli(stick, "cli_sync_engine_half");
    check(lastExit != 0, "the sync fails at the loops");
    const std::optional<Track> after = engineRowOf(stick, CliFile);
    if (!after) {
        return check(false, "the row after the sync");
    }
    check(out.find("everything was put back as it was") != std::string::npos, "the sync says it put everything back");
    check(exactly(after->cues, before->cues), "the hot cues that had landed are back where they were");
    const std::optional<CueOrigins> record = recordOf(stick.engine(), *before);
    check(!record, "and no record says they moved: " + (record ? describe(*record) : std::string("none")));
}

// writeWhole() refuses bytes that do not read as records, and a file on
// the stick damaged whole (as write() does), writing nothing.
void writeWhole()
{
    const fs::path root = testing::scratchRoot() / "seabass_cue_origins_write_whole";
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root);
    local::StickCueOriginsStore store(root);
    const std::vector<std::string> keys = keysOfOneShard(root, 2);
    const fs::path file = local::cueOriginsFile(root, keys[0]);
    store.write(file, {{oneLine(keys[0], 1000.0)}, {}, {}});
    const std::string good = readAll(file);
    const auto refused = [&](const std::string &bytes) {
        try {
            store.writeWhole(file, bytes);
        } catch (const std::exception &) {
            return true;
        }
        return false;
    };
    check(refused("not records of cue origins\n") && readAll(file) == good,
          "bytes that are not records are not written");

    const std::string damaged = "not records of cue origins either\n";
    std::ofstream(file, std::ios::binary | std::ios::trunc) << damaged;
    check(refused(local::serializeCueOriginsFile({oneLine(keys[1], 2000.0)})) && readAll(file) == damaged,
          "a file damaged whole is not written over");
}

// The aside file of write(): announced to the before-change hook (so
// Undo takes it away), and taken away again with a write that does not
// read back.
void asideHooks()
{
    const fs::path root = testing::scratchRoot() / "seabass_cue_origins_aside_hooks";
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root);
    const std::vector<std::string> keys = keysOfOneShard(root, 2);
    const fs::path file = local::cueOriginsFile(root, keys[0]);
    const auto damagedShard = [&]() {
        local::StickCueOriginsStore(root).write(file, {{oneLine(keys[0], 1000.0), oneLine(keys[1], 2000.0)}, {}, {}});
        std::string bytes = readAll(file);
        bytes[bytes.find("2003", bytes.find("record\t" + keys[1]))] = '7';
        std::ofstream(file, std::ios::binary | std::ios::trunc) << bytes;
        return bytes;
    };
    {
        damagedShard();
        local::StickCueOriginsStore store(root);
        std::vector<std::string> announced;
        store.setBeforeChange([&](const std::string &name) { announced.push_back(name); });
        const std::string aside = store.asideNameFor(file, 600);
        store.write(file, {{oneLine(keys[1], 2500.0)}, {keys[1]}, aside});
        check(fs::exists(pathFromUtf8(aside)), "the damaged record is set aside");
        check(std::find(announced.begin(), announced.end(), aside) != announced.end(),
              "the aside file is announced before it is written");
        fs::remove(pathFromUtf8(aside), ec);
    }
    {
        const std::string bytes = damagedShard();
        local::StickCueOriginsStore store(root);
        const std::string aside = store.asideNameFor(file, 700);
        local::setCueOriginsAfterWriteHookForTesting([&](const std::string &name) {
            if (pathFromUtf8(name) == file) {
                std::ofstream(file, std::ios::binary | std::ios::app) << "x";
            }
        });
        bool threw = false;
        try {
            store.write(file, {{oneLine(keys[1], 2500.0)}, {keys[1]}, aside});
        } catch (const std::exception &) {
            threw = true;
        }
        local::setCueOriginsAfterWriteHookForTesting(nullptr);
        check(threw && readAll(file) == bytes, "a write that does not read back is put back");
        check(!fs::exists(pathFromUtf8(aside)), "and its aside file is taken away again");
    }
}

// cueOriginsFileWith(), what a settle writes: the record's own block
// replaced, every other block of the shard byte for byte in its place,
// a damaged one too; a record the file lacks added after them.
void fileWith()
{
    const fs::path root = testing::scratchRoot() / "seabass_cue_origins_file_with";
    std::error_code ec;
    fs::remove_all(root, ec);
    fs::create_directories(root);
    const std::vector<std::string> keys = keysOfOneShard(root, 4);
    // Made without the store, which places records the same way.
    std::string bytes =
        local::serializeCueOriginsFile({oneLine(keys[0], 1000.0), oneLine(keys[1], 2000.0), oneLine(keys[2], 3000.0)});
    // The second record damaged.
    const std::size_t second = bytes.find("record\t" + keys[1]);
    bytes[bytes.find("2003", second)] = '7';
    const local::CueOriginsFileContent content = local::parseCueOriginsFile(bytes);
    if (content.damagedWhole || content.blocks.size() != 3 || content.blocks[1].record) {
        return check(false, "a shard of a good record, a damaged one and the track's own");
    }

    const std::string out = local::cueOriginsFileWith(bytes, oneLine(keys[2], 3500.0));
    std::string expected = bytes;
    expected.replace(expected.find(content.blocks[2].raw), content.blocks[2].raw.size(),
                     local::serializeCueOrigins(oneLine(keys[2], 3500.0)));
    check(out == expected, "the track's block replaced, the rest byte for byte");
    const local::CueOriginsFileContent back = local::parseCueOriginsFile(out);
    check(back.blocks.size() == 3 && back.blocks[0].raw == content.blocks[0].raw
              && back.blocks[1].raw == content.blocks[1].raw && !back.blocks[1].record,
          "the other record and the damaged one stay as they were");
    check(back.blocks.size() == 3 && back.blocks[2].record
              && closeTo(back.blocks[2].record->cues.front().origin.positionMs, 3500.0),
          "the track's own record is the new one");

    const std::string added = local::cueOriginsFileWith(bytes, oneLine(keys[3], 4000.0));
    check(added == bytes + local::serializeCueOrigins(oneLine(keys[3], 4000.0)),
          "a record the file lacks is added after the others, which stay byte for byte");
    check(local::cueOriginsFileWith({}, oneLine(keys[3], 4000.0))
              == local::serializeCueOriginsFile({oneLine(keys[3], 4000.0)}),
          "a new file holds the record alone");
}

// A failed write after its record, as seen through the writer that
// failed: an earlier line, the move recorded, the write failing with the
// row as it was, and the record settled with what the row holds. The
// command line settles each track's record this way
// (settleCueOriginsAfterFailedWrite()); a sync onto rekordbox or
// OneLibrary only adds cues there (merged, nothing overwritten), so no
// command line run moves one of theirs and these cases drive the writers
// themselves.
void settledAfterFailedWrite(const std::string &format)
{
    const Stick stick = freshStick("settle_" + format);
    const PathRow row = pathRow(stick, format);
    if (!row.stored || row.stored->cues.empty()) {
        return check(false, format + ": the fixture's row with cues");
    }
    const Track &dj = *row.stored;
    const std::string key = cueOriginsKeyOf(row.catalogPath, dj);
    local::StickCueOriginsStore(stick.root)
        .keep(domain::withCueMoves(CueOrigins{key, dj.filePath, {}}, format, firstMoved(dj.cues, -12.0), dj.cues,
                                   "align-cues", 1));
    const fs::path recordFile = pathFromUtf8(cueOriginsFileOf(row.catalogPath, dj));
    if (!fs::exists(recordFile)) {
        return check(false, format + ": the earlier record on the stick");
    }
    const std::string recordBytes = readAll(recordFile);
    const std::vector<CuePoint> after = firstMoved(dj.cues, 3.0);
    const local::CueOriginsWritten written = local::recordCueMovesNow(row.catalogPath, dj, dj.cues, after, "sync");
    check(readAll(recordFile) != recordBytes, format + ": the move is recorded before the write");

    bool failed = false;
    if (format == "rekordbox") {
        // The .EXT reads back wrong: the writer puts its files back and fails.
        rb::RekordboxCueWriter::setAfterWriteForTesting([](const std::string &path) {
            if (path.size() > 4 && path.substr(path.size() - 4) == ".EXT") {
                std::ofstream(pathFromUtf8(path), std::ios::binary | std::ios::trunc) << "not an analysis file";
            }
        });
        try {
            rb::RekordboxCueWriter(row.catalogPath).writeHotCues(dj.sourceId, after);
        } catch (const std::exception &) {
            failed = true;
        }
        rb::RekordboxCueWriter::setAfterWriteForTesting(nullptr);
    } else {
        // Another connection holds exportLibrary.db's write lock.
        namespace ol = infrastructure::onelibrary;
        const std::string db = ol::OneLibraryCueWriter::dbPathFor(row.catalogPath);
        ol::SqlCipherLibrary lib;
        ol::SqlCipherDb holder(lib, db, /*readOnly=*/false);
        holder.exec(ol::oneLibraryKeyPragma(db));
        holder.exec("BEGIN IMMEDIATE;");
        try {
            ol::OneLibraryCueWriter(row.catalogPath).writeCuesForContents({std::stoll(dj.sourceId)}, after);
        } catch (const std::exception &) {
            failed = true;
        }
        holder.exec("ROLLBACK;");
    }
    check(failed, format + ": the write fails");
    const std::optional<Track> landed = storedRow(stick, format);
    check(landed && exactly(landed->cues, dj.cues), format + ": the row holds its cues as they were");
    const std::string kept = local::settleCueOriginsAfterFailedWrite(
        written, row.catalogPath, dj, dj.cues,
        [&]() -> std::optional<std::vector<CuePoint>> {
            return landed ? std::optional(landed->cues) : std::nullopt;
        },
        "sync");
    check(kept.empty(), format + ": settled, not kept: " + kept);
    check(readAll(recordFile) == recordBytes, format + ": the record is put back byte for byte");
}

// A row that cannot be read again after its failed write: the record
// stays as written (the move it says may have landed).
void settleUnreadable()
{
    const Stick stick = freshStick("settle_unreadable");
    const PathRow row = pathRow(stick, "rekordbox");
    if (!row.stored || row.stored->cues.empty()) {
        return check(false, "the fixture's row with cues");
    }
    const Track &dj = *row.stored;
    const local::CueOriginsWritten written =
        local::recordCueMovesNow(row.catalogPath, dj, dj.cues, firstMoved(dj.cues, 3.0), "sync");
    const fs::path recordFile = pathFromUtf8(cueOriginsFileOf(row.catalogPath, dj));
    if (written.file.empty() || !fs::exists(recordFile)) {
        return check(false, "the move is recorded");
    }
    const std::string asWritten = readAll(recordFile);
    const std::string kept = local::settleCueOriginsAfterFailedWrite(
        written, row.catalogPath, dj, dj.cues,
        []() -> std::optional<std::vector<CuePoint>> { throw std::runtime_error("the test's read fails"); }, "sync");
    check(kept.find("the test's read fails") != std::string::npos, "it says why it kept the record: " + kept);
    check(fs::exists(recordFile) && readAll(recordFile) == asWritten, "the record stays as written");
    const std::string none = local::settleCueOriginsAfterFailedWrite(
        written, row.catalogPath, dj, dj.cues, []() -> std::optional<std::vector<CuePoint>> { return std::nullopt; },
        "sync");
    check(!none.empty() && readAll(recordFile) == asWritten, "no row read: the record stays as written too");
}

// rekordbox's export left a cue at 0:00 on pad 3, where Engine has a real
// cue: the sync writes Engine's cue onto rekordbox over it, a move of the
// 0:00 cue the record notes. The write fails (rekordbox: a folder where
// the .DAT's new bytes go; OneLibrary, a stick without export.pdb: another
// connection holds exportLibrary.db's write lock), and the record is byte
// for byte as it was; without the obstacle the same sync changes it.
void cliSyncStartCue(const std::string &format)
{
    const Stick stick = freshStick("cli_sync_start_cue_" + format);
    const std::optional<Track> engine = onlyCliFileOnEngine(stick);
    std::optional<Track> rbRow;
    {
        infrastructure::rekordbox::KaitaiRekordboxReader reader(stick.pioneer());
        std::vector<Track> rows = reader.readTracks();
        reader.fillCues(rows);
        rbRow = rowOf(rows, CliFile);
    }
    if (!engine || !rbRow || rbRow->cues.empty()) {
        return check(false, format + ": the fixture's rows of " + std::string(CliFile));
    }
    std::vector<CuePoint> engineCues = rbRow->cues;
    engineCues.push_back(hot(3, 6000.0));
    infrastructure::engine::LibdjinteropEngineCueWriter(stick.engine()).writeHotCues(engine->sourceId, engineCues);
    std::vector<CuePoint> withStartCue = rbRow->cues;
    std::string ownContent;
    withStartCue.push_back(hot(3, 0.0));
    if (format == "rekordbox") {
        rb::RekordboxCueWriter(stick.pioneer()).writeHotCues(rbRow->sourceId, withStartCue);
    } else {
        // A OneLibrary-only row: OneLibrary's row of the file given
        // analysis files and an audio file of its own (copies), Engine's
        // row pointed at that audio file, so Engine pairs with it alone.
        const auto rows = testing::giveOneLibraryItsOwnAnalysis(stick.str(), rbRow->sourceId, false);
        if (!rows || rows->own.empty()) {
            return check(false, "onelibrary: a row of its own");
        }
        ownContent = rows->own;
        const fs::path album = stick.root / "Contents" / "UnknownArtist" / "UnknownAlbum";
        fs::copy_file(album / CliFile, album / OwnCliFile);
        testing::execOnOneLibrary(stick.str(), std::string("UPDATE content SET path = REPLACE(path, '") + CliFile + "', '"
                                                   + OwnCliFile + "'), fileName = '" + OwnCliFile
                                                   + "' WHERE content_id = " + ownContent);
        execOn(stick.root / "Engine Library" / "Database2" / "m.db",
               std::string("UPDATE Track SET path = REPLACE(path, '") + CliFile + "', '" + OwnCliFile + "'), filename = '"
                   + OwnCliFile + "' WHERE id = " + engine->sourceId);
        infrastructure::onelibrary::OneLibraryCueWriter(stick.pioneer())
            .writeCuesForContents({std::stoll(ownContent)}, withStartCue);
    }
    // The row as the sync reads it, and an earlier line in its record.
    std::optional<Track> target;
    if (format == "rekordbox") {
        infrastructure::rekordbox::KaitaiRekordboxReader reader(stick.pioneer());
        std::vector<Track> rows = reader.readTracks();
        reader.fillCues(rows);
        target = rowOf(rows, CliFile);
    } else {
        for (const Track &row : infrastructure::onelibrary::OneLibraryReader(stick.pioneer()).readAll()) {
            if (row.sourceId == ownContent) {
                target = row;
            }
        }
    }
    if (!target) {
        return check(false, format + ": the row of " + std::string(CliFile));
    }
    const std::string key = cueOriginsKeyOf(stick.pioneer(), *target);
    const std::string library = local::cueOriginsLibraryOf(target->format, target->analysisFile);
    local::StickCueOriginsStore(stick.root)
        .keep(domain::withCueMoves(CueOrigins{key, "/" + pathToUtf8(pathFromUtf8(target->filePath).filename()), {}},
                                   library,
                                   firstMoved(target->cues, -12.0), target->cues, "align-cues", 1));
    const fs::path recordFile = pathFromUtf8(cueOriginsFileOf(stick.pioneer(), *target));
    if (!fs::exists(recordFile)) {
        return check(false, format + ": the earlier record on the stick");
    }
    const std::string recordBytes = readAll(recordFile);

    std::string out;
    if (format == "rekordbox") {
        const fs::path dat = pathFromUtf8(rb::datAnlzPath(stick.pioneer(), target->analysisFile));
        // Where the .DAT's new bytes go before they take its place: the
        // .DAT itself is read (backed up) before the record is written,
        // the write comes after it, the .EXT first (put back when the .DAT
        // fails).
        fs::path inTheWay = dat;
        inTheWay += ".tmp-seabass-write";
        fs::create_directories(inTheWay / "in-the-way");
        out = runCli(stick, "cli_sync_start_cue_rekordbox");
        fs::remove_all(inTheWay);
        check(lastExit != 0, "rekordbox: the sync fails at the .DAT");
        check(out.find("failed to durably write") != std::string::npos
                  && out.find("ANLZ0000.DAT") != std::string::npos,
              "rekordbox: it is the .DAT's write that fails");
        check(out.find("was put back as it was") != std::string::npos, "rekordbox: and the .EXT is put back");
    } else {
        namespace ol = infrastructure::onelibrary;
        const std::string db = ol::OneLibraryCueWriter::dbPathFor(stick.pioneer());
        ol::SqlCipherLibrary lib;
        ol::SqlCipherDb holder(lib, db, /*readOnly=*/false);
        holder.exec(ol::oneLibraryKeyPragma(db));
        holder.exec("BEGIN IMMEDIATE;");
        out = runCli(stick, "cli_sync_start_cue_onelibrary");
        holder.exec("ROLLBACK;");
        check(out.find("could not write cues to OneLibrary") != std::string::npos,
              "onelibrary: the sync fails at the write");
    }
    check(out.find("could not be recorded") == std::string::npos, format + ": the record itself was written");
    check(readAll(recordFile) == recordBytes, format + ": the record is put back byte for byte");

    runCli(stick, "cli_sync_start_cue_" + format + "_again");
    check(lastExit == 0, format + ": without the obstacle the sync goes through");
    check(readAll(recordFile) != recordBytes, format + ": and the record changes then (the failed one had a move)");
}

}  // namespace

int main(int argc, char **argv)
{
    // The probe of settingReachesAStartedProcess().
    if (argc == 2 && std::string(argv[1]) == PrintRemovableMediaSetting) {
        const char *value = std::getenv("SEABASS_IGNORE_REMOVABLE_MEDIA");
        std::cout << (value ? value : "") << std::endl;
        return 0;
    }
    selfPath = argv[0];
    // For QProcess (the CLI cases).
    QCoreApplication app(argc, argv);
    if (argc < 2) {
        std::cerr << "usage: cue_origins_test CASE\n";
        return 2;
    }
    const std::string which = argv[1];
    if (which == "first-wins") {
        firstWins();
    } else if (which == "player-edit") {
        playerEdit();
    } else if (which == "unmoved") {
        unmoved();
    } else if (which == "before-by-dat") {
        beforeByDat();
    } else if (which == "file") {
        file();
    } else if (which == "korean-old-key") {
        koreanOldKey();
    } else if (which == "korean-old-key-undo") {
        koreanOldKeyUndo();
    } else if (which == "align-rekordbox") {
        alignRekordbox();
    } else if (which == "align-engine") {
        alignEngine();
    } else if (which == "continue-only") {
        continueOnly();
    } else if (which == "kept-lines") {
        linesOfAnOldName();
        keptLines();
        joinedAtRestore();
    } else if (which == "backed-up-lines") {
        backedUpLines();
    } else if (which == "dj-look") {
        djLook();
    } else if (which == "align-onelibrary") {
        alignOneLibrary();
    } else if (which == "read-back") {
        readBack();
    } else if (which == "align-refused") {
        alignRefused();
    } else if (which == "align-damaged") {
        alignDamaged();
    } else if (which == "align-unreadable") {
        alignUnreadable();
    } else if (which == "shard") {
        shard();
    } else if (which == "put-back-rekordbox") {
        putBackRekordbox();
    } else if (which == "put-back-engine") {
        putBackEngine();
    } else if (which == "put-back-moved-since") {
        putBackMovedSince();
    } else if (which == "sync-records") {
        syncRecords();
    } else if (which == "sync-skip") {
        syncSkip();
    } else if (which == "copy-cues-records") {
        copyCuesRecords();
    } else if (which == "start-cues-now") {
        startCuesNow();
    } else if (which == "copy-cues-skip") {
        copyCuesSkip();
    } else if (which == "merge-cues-records") {
        mergeCuesRecords();
    } else if (which == "damaged-add-cue") {
        damagedAddCue();
    } else if (which == "damaged-copy-cues") {
        damagedCopyCues();
    } else if (which == "damaged-merge-cues") {
        damagedMergeCues();
    } else if (which == "damaged-junk-cue") {
        damagedJunkCue();
    } else if (which == "damaged-ext") {
        damagedExt();
    } else if (which == "damaged-onelibrary") {
        damagedOneLibrary();
    } else if (which == "damaged-cleanup-secondary") {
        damagedCleanupSecondary();
    } else if (which == "undo-after-left-alone") {
        undoAfterLeftAlone();
    } else if (which == "damaged-cleanup") {
        damagedCleanup();
    } else if (which == "missing-still-fails") {
        missingStillFails();
    } else if (which == "repair-records") {
        repairRecords();
    } else if (which == "restore-metadata-records") {
        restoreMetadataRecords();
    } else if (which == "restore-metadata-onelibrary-records") {
        restoreMetadataOneLibraryRecords();
    } else if (which == "restore-metadata-skip") {
        restoreMetadataSkip();
    } else if (which == "cleanup-records") {
        cleanupRecords();
    } else if (which == "cli-sync-engine-half") {
        cliSyncEngineHalfLanded();
    } else if (which == "write-whole") {
        writeWhole();
    } else if (which == "aside-hooks") {
        asideHooks();
    } else if (which == "file-with") {
        fileWith();
    } else if (which == "settle-unreadable") {
        settleUnreadable();
    } else if (which == "cli-sync-start-cue-rekordbox") {
        cliSyncStartCue("rekordbox");
    } else if (which == "cli-sync-start-cue-onelibrary") {
        cliSyncStartCue("onelibrary");
    } else if (which == "settle-rekordbox") {
        settledAfterFailedWrite("rekordbox");
    } else if (which == "settle-onelibrary") {
        settledAfterFailedWrite("onelibrary");
    } else if (which == "memory-inserted") {
        memoryInserted();
    } else if (which == "keyless-refused") {
        keylessRefused();
    } else if (which == "codec-name") {
        codecName();
    } else if (which == "put-back-name") {
        putBackName();
    } else if (which == "cli-sync-write-fails") {
        cliSyncWriteFails();
    } else if (which == "cli-sync") {
        cliSyncRecords();
    } else if (which.rfind("first-engine-", 0) == 0) {
        engineRecordedFirst(which.substr(13));
    } else if (which.rfind("first-on-", 0) == 0) {
        recordFirstOnly() = true;
        keepsOnPath(which.substr(9));
    } else if (which.rfind("keeps-on-", 0) == 0) {
        keepsOnPath(which.substr(9));
    } else if (which == "writer-rules") {
        writerRules();
    } else if (which == "legacy-memory-order") {
        legacyMemoryOrder();
    } else if (which == "flac-seek-data") {
        flacSeekData();
    } else if (which == "ahead-order") {
        aheadOrder();
    } else if (which == "replaced-cue") {
        replacedCueKeepsItsOwn();
    } else if (which == "add-cue-name") {
        addCueName();
    } else if (which == "keeps-engine-cues") {
        keepsEngineCues();
    } else if (which == "keeps-memory-step") {
        keepsMemoryStep();
    } else if (which == "put-back-lost-name") {
        putBackLostName();
    } else if (which == "put-back-keeps-dj-name") {
        putBackKeepsDjName();
    } else if (which == "put-back-engine-label") {
        putBackEngineLabel();
    } else if (which == "time-align" && argc > 2) {
        timeAlign(pathFromUtf8(argv[2]));
    } else {
        std::cerr << "no case " << which << "\n";
        return 2;
    }
    if (failures > 0) {
        std::cerr << which << ": " << failures << " failure(s)\n";
        return 1;
    }
    std::cout << which << ": OK\n";
    return 0;
}
