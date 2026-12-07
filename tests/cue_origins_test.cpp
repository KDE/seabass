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
#include "gui/edit/changes/align_cues_change.hpp"
#include "gui/edit/changes/cleanup_group_change.hpp"
#include "gui/edit/changes/copy_cues_change.hpp"
#include "gui/edit/changes/merge_cues_change.hpp"
#include "gui/edit/changes/repair_issue_change.hpp"
#include "gui/edit/changes/restore_metadata_change.hpp"
#include "gui/edit/changes/sync_plan_change.hpp"
#include "gui/edit/changes/cue_origins_save.hpp"
#include "gui/edit/changes/put_back_cues_change.hpp"
#include "gui/edit/changes/restore_backups_change.hpp"
#include "gui/edit/save_context.hpp"
#include "gui/edit/save_loop.hpp"
#include "gui/library_catalog_cache.hpp"
#include "gui/qt_path.hpp"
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
#include "infrastructure/rekordbox/rekordbox_cue_writer.hpp"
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

bool near(double a, double b)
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
    return a.kind == b.kind && a.hotCueNumber == b.hotCueNumber && near(a.positionMs, b.positionMs)
        && a.isLoop == b.isLoop && (!a.isLoop || near(a.loopEndMs, b.loopEndMs)) && a.color == b.color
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
    check(near(untouched.cues[0].positionMs, 1500.0),
          "a restore leaves the cue the DJ moved since: " + describe(untouched.cues));
    check(near(untouched.cues[1].positionMs, 2000.0), "and puts the other back: " + describe(untouched.cues));
    check(untouched.restored == 1, "one goes back: " + std::to_string(untouched.restored));

    const std::vector<CuePoint> again = movedBy(played, 3.0);
    const CueOrigins twice = domain::withCueMoves(once, "engine", played, again, "align-cues", 200);
    const domain::CueOriginsRestore back = domain::restoredCues(twice, "engine", again);
    check(near(back.cues[0].positionMs, 1500.0),
          "the player's place is the new first one: " + describe(back.cues) + " from " + describe(twice));
    check(back.cues[0].color == "#FF0000" && back.cues[0].comment == "Drop", "with its colour and name");
    check(near(back.cues[1].positionMs, 2000.0), "the memory cue keeps its first place: " + describe(back.cues));
    // The older line stays as history: nothing is lost.
    bool history = false;
    for (const CueOrigin &line : twice.cues) {
        history = history || (line.origin.kind == CuePoint::Kind::Hot && near(line.origin.positionMs, 1000.0));
    }
    check(history, "the first line of the hot cue is still in the record: " + describe(twice));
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
    check(back.cues.size() == 1 && near(back.cues[0].lastMs, 1000.0) && near(back.cues[0].origin.positionMs, 1000.0)
              && back.cues[0].movedBy == "analyse-again" && back.cues[0].lastUnix == 200,
          "pad 1's line: last place the first one again: " + describe(back));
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
    check(store.find(keys[1]).status == Status::Found && near(store.find(keys[1]).record.cues[0].origin.positionMs, 2500.0),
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

std::optional<Track> rekordboxRow(const Stick &stick)
{
    infrastructure::rekordbox::KaitaiRekordboxReader reader(stick.pioneer());
    std::vector<Track> rows = reader.readTracks();
    reader.fillCues(rows);
    return rowOf(rows, File);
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
    check(once && near(once->cues.front().positionMs, dj->cues.front().positionMs + 3.0),
          library + ": the cue moved: " + (once ? describe(once->cues) : std::string("unread")));
    const std::optional<CueOrigins> afterOnce = recordOf(catalogPath, *dj);
    check(afterOnce.has_value(), library + ": the first move wrote the record");
    if (afterOnce) {
        check(afterOnce->cues.size() == 1 && afterOnce->cues.front().library == library
                  && near(afterOnce->cues.front().origin.positionMs, dj->cues.front().positionMs)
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
              && near(afterTwice->cues.front().origin.positionMs, dj->cues.front().positionMs),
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
    if (!onPlayer || !near(onPlayer->cues.front().positionMs, played.front().positionMs)) {
        return check(false, library + ": the player's move is on the stick");
    }
    result = save(stick, {std::make_shared<AlignCuesChange>(catalog, *onPlayer, firstMoved(onPlayer->cues, 3.0), 0.0, 1)});
    check(result.error.isEmpty() && result.skippedIds.isEmpty(), library + ": the alignment after the player saves");
    const std::optional<Track> thrice = read();
    const std::optional<CueOrigins> afterPlayer = recordOf(catalogPath, *dj);
    if (thrice && afterPlayer) {
        const domain::CueOriginsRestore back = domain::restoredCues(*afterPlayer, library, thrice->cues);
        check(back.restored == 1 && near(back.cues.front().positionMs, played.front().positionMs),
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
    check(movedOne.cues.size() == 1 && near(movedOne.cues.front().origin.positionMs, 10000.0)
              && near(movedOne.cues.front().lastMs, 10012.0),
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
    check(a.before && a.after && near(a.after->cues.front().positionMs, a.before->cues.front().positionMs + 3.0),
          "the cue moved");
    const local::CueOriginsLookup now = local::parseCueOrigins(readAll(a.record));
    check(now.status == local::CueOriginsLookup::Status::Found && now.record.cues.size() == 1
              && a.before && near(now.record.cues.front().origin.positionMs, a.before->cues.front().positionMs),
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
            + (state.standing == CueOriginStanding::Away ? "away" : state.standing == CueOriginStanding::Back ? "back" : "moved-since")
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
        allAway = allAway && state.standing == CueOriginStanding::Away;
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
        check(near(now->cues.back().positionMs, dj->cues.back().positionMs + 3.0), library + ": the other stays aligned");
        check(afterOne->cues.size() == record->cues.size(), library + ": putting back starts no line");
        check(afterOne->cues.front().lastBy == "put-back" && afterOne->cues.front().movedBy == "align-cues"
                  && near(afterOne->cues.front().lastMs, dj->cues.front().positionMs),
              library + ": the first line continued by put-back: " + describe(*afterOne));
        check(afterOne->cues.back() == record->cues.back(), library + ": the other line untouched");
        states = domain::cueOriginStandings(*afterOne, library, now->cues);
        check(states.size() == dj->cues.size() && states.front().standing == CueOriginStanding::Back
                  && states.back().standing == CueOriginStanding::Away,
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
            allBack = allBack && state.standing == CueOriginStanding::Back;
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
        check(states.size() == 1 && states.front().standing == CueOriginStanding::MovedSince,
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

// Align moves the named hot cue, another writer then recolours it and
// its name goes with the fresh entry; Put Back puts place, colour AND
// name back, the line stands back, and nothing is left to put back. The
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
    const std::optional<Track> nameless = rekordboxRow(stick);
    check(nameless && !nameless->cues.empty() && nameless->cues.front().comment.empty(),
          "the recolouring lost the name: " + (nameless ? describe(nameless->cues) : std::string("unread")));
    const std::optional<CueOrigins> record = recordOf(stick.pioneer(), *dj);
    if (!nameless || !record) {
        return check(false, "the row and the record");
    }
    const domain::CueOriginsRestore rest = domain::restoredCues(*record, library, nameless->cues);
    result = save(stick, {std::make_shared<PutBackCuesChange>(stick.pioneerQ(), *nameless, rest.cues, 0.0, rest.restored)});
    check(result.error.isEmpty() && result.skippedIds.isEmpty(), "the put-back saves");
    const std::optional<Track> home = rekordboxRow(stick);
    check(home && exactly(home->cues, dj->cues),
          "place, colour and name back: " + (home ? describe(home->cues) : std::string("unread")) + " against "
              + describe(dj->cues));
    if (home) {
        const std::optional<CueOrigins> after = recordOf(stick.pioneer(), *dj);
        const auto states = after ? domain::cueOriginStandings(*after, library, home->cues)
                                  : std::vector<domain::CueOriginLineState>{};
        bool allBack = !states.empty();
        for (const auto &state : states) {
            allBack = allBack && state.standing == CueOriginStanding::Back;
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
std::optional<Track> engineRowAsRead(const Stick &stick)
{
    infrastructure::engine::LibdjinteropEngineReader reader(stick.engine());
    reader.setCorrectMp3CueTiming(true);
    return rowOf(reader.readAll(), File);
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
                  && near(after->cues.front().positionMs, row.stored->cues.front().positionMs + 3.0),
              name + ": the first cue moved: " + (after ? describe(after->cues) : std::string("unread")));
        const std::optional<CueOrigins> record = recordOf(row.catalogPath, *row.stored);
        bool held = false;
        if (record) {
            for (const CueOrigin &line : record->cues) {
                held = held
                    || (line.library == library && line.movedBy == movedBy && line.lastBy == movedBy
                        && near(line.origin.positionMs, row.stored->cues.front().positionMs));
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
}

DuplicatesCopyOp copyOnto(const PathRow &row, const std::vector<CuePoint> &cues, double shiftMs)
{
    DuplicatesCopyOp op;
    op.source = *row.asRead;
    op.source.sourceId = "999999";
    op.source.cues = cues;
    op.targets = {*row.asRead};
    op.targetShiftMs = {shiftMs};
    return op;
}

void copyCuesRecords()
{
    recordsAndRefuses("copy_cues", "rekordbox", "copy-cues", [](const Stick &, const PathRow &row, const auto &cues) {
        return std::make_shared<CopyCuesChange>(QStringLiteral("rekordbox"), row.catalog, QStringLiteral("group"),
                                                copyOnto(row, cues, 0.0));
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
                                                 copyOnto(row, firstMoved(row.asRead->cues, 3.0), 1.0e9))});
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
// DeviceLibrary row with no cues: the copy Clean Up removes.
std::optional<Track> deviceLibraryCopyOf(const Stick &stick, const Track &device)
{
    namespace rb = infrastructure::rekordbox;
    const fs::path audio = pathFromUtf8(device.filePath);
    const fs::path copy = audio.parent_path() / "removed copy" / audio.filename();
    fs::create_directories(copy.parent_path());
    fs::copy_file(audio, copy, fs::copy_options::overwrite_existing);
    std::uint32_t id = 0;
    {
        rb::PdbRowWriter rows(pathToUtf8(stick.root / "PIONEER" / "rekordbox" / "export.pdb"));
        rb::PdbRowWriter::NewTrack row;
        row.pathOnStick = "/" + pathToGenericUtf8(fs::relative(copy, stick.root));
        row.title = device.title.empty() ? pathToUtf8(audio.stem()) : device.title;
        row.durationSeconds = static_cast<int>(std::lround(device.durationSeconds));
        row.sampleRateHz = 44100;
        row.date = "2026-11-28";
        id = rows.addTrack(row);
        if (!rows.commit()) {
            return std::nullopt;
        }
    }
    return testing::deviceLibraryRowWithCues(stick.str(), std::to_string(id));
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
    recordsAndRefuses("cleanup", "rekordbox", "cleanup", [](const Stick &stick, const PathRow &row, const auto &cues) {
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
    return ok ? row : std::nullopt;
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
        const bool finished = probe.waitForFinished(60000);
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
    const bool finished = cli.waitForFinished(600000);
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
                                && near(line.origin.positionMs, before->cues.front().positionMs));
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
    check(continued && continued->cues.size() == 1 && continued->cues.front().movedBy == "align-cues"
              && continued->cues.front().lastBy == "sync",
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

// Whether `record` says, for every cue of `row` away from `before`, where
// it is now, and nothing else: the record matches the cues on the row.
bool recordMatchesRow(const std::optional<CueOrigins> &record, const std::string &library,
                      const std::vector<CuePoint> &before, const std::vector<CuePoint> &row)
{
    const CueOrigins expected = domain::withCueMoves(CueOrigins{"k", "/f", {}}, library, before, row, "sync", 1);
    const std::size_t lines = record ? record->cues.size() : 0;
    if (lines != expected.cues.size()) {
        return false;
    }
    for (const domain::CueOrigin &want : expected.cues) {
        bool found = false;
        for (const domain::CueOrigin &line : record->cues) {
            found = found
                || (line.library == want.library && line.origin.kind == want.origin.kind
                    && line.origin.hotCueNumber == want.origin.hotCueNumber
                    && near(line.origin.positionMs, want.origin.positionMs) && near(line.lastMs, want.lastMs));
        }
        if (!found) {
            return false;
        }
    }
    return true;
}

// Engine's cue columns have no transaction over them: the sync's write
// fails after the hot cues are in (a trigger in m.db refuses the loops).
// The record then says where the cues landed, not where they were before
// (put back) nor where they were meant to go.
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
    check(!exactly(after->cues, before->cues), "the hot cues landed");
    const std::optional<CueOrigins> record = recordOf(stick.engine(), *before);
    check(recordMatchesRow(record, "engine", before->cues, after->cues),
          "the record matches the cues on the row: " + (record ? describe(*record) : std::string("none")));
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
              && near(back.blocks[2].record->cues.front().origin.positionMs, 3500.0),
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
    } else if (which == "file") {
        file();
    } else if (which == "align-rekordbox") {
        alignRekordbox();
    } else if (which == "align-engine") {
        alignEngine();
    } else if (which == "continue-only") {
        continueOnly();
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
    } else if (which == "copy-cues-skip") {
        copyCuesSkip();
    } else if (which == "merge-cues-records") {
        mergeCuesRecords();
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
