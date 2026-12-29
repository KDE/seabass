// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Release rig checks A1 to A10 (#245): the analysis features and the DJ's
// cues, end to end, on a virtual stick (rig_virtual_stick.hpp). No stick,
// no person.
//
//   rig_analysis <tests/fixtures/testshark_t73> A1|A2|A3|A4|A5|A6|A7|A8|A9|A10
//
// The stick is made in a scratch folder under TMPDIR and goes with the
// process. tools/rig-analysis.sh runs them for the rig; ctest runs
// them as rig_analysis_A1 to A10, labelled "integration".
//
// A1  Analyse again on two playlists, saved; then Restore original
//     analysis, saved, cue points moved back. After the first: every cue
//     has moved with the clicks and kept its name, colour and loop, in the
//     analysis files' four lists, OneLibrary and Engine. After the second:
//     .DAT, .EXT and .2EX byte for byte as before, but for the FLAC seek
//     data of a cue that moved, which is zeros from then on; export.pdb,
//     exportLibrary.db and m.db row for row (what may differ is said at
//     each comparison). Engine keeps Seabass's grid where it had none of
//     its own, by design.
// A2  Analyse again in a process of its own, killed with SIGKILL
//     (TerminateProcess on Windows) in the middle of its save, at several
//     moments read off the stick (why a kill: tools/rig-interrupted-save.sh):
//     every cue that has moved, in rekordbox and in Engine, has its first
//     place in the cue-origins record (#241). A fresh process then reads
//     every library, is offered Undo Last Save, and takes it: everything
//     as before the save.
// A3  Sync Cue Points with one conflict, pad 5 of one track a second apart,
//     settled in Engine's favour. Engine has every other pad 0.02 ms off,
//     pad 3 in another colour and pad 8 in none. Pad 5 gets Engine's place, in the
//     analysis files and OneLibrary's cue table; every other cue keeps its
//     place, name and loop, with Engine's colour where Engine has one, and
//     Engine stays as it was.
//
// A4  Cues 6 to 15 ms off their beat: Align Cue Points, saved, then "Cue
//     points Seabass moved" puts them all back, saved. After the first:
//     each on its beat with its name, colour and loop, in every library
//     with a grid. After the second: everything as before, as in A1.
// A5  Metadata Backup of two sticks with the same tracks in the same places
//     and other beat grids (#149). One then loses whole sets of analysis
//     files, single ones and an Engine analysis: Restore Metadata with "Beat
//     grids and waveforms" and Select All brings its own back, with every
//     byte of every cue, and leaves a grid that changed since. The other, asked for the
//     first one's, gets them only for the track that lost its own.
// A6  Grids as the players read them after Analyse again (#242): a steady
//     track has one tempo; one played by hand does not jump from beat to
//     beat, and starts at its usual tempo in Engine; a real change of tempo
//     is followed.
// A8  Sync Cue Points with a hot cue in the first second of every track,
//     in both libraries, on the pad a memory cue would get. One
//     track is written onto rekordbox, for a pad only Engine has, and the
//     others onto Engine. The early cue stays in both, as it was stored, and a
//     sync after that offers nothing.
// A9  Analyse again where Engine does not hold rekordbox's cues (#260):
//     each cue on a beat moves in the library that has it, with its own
//     name and colour, the others stay, and Restore original analysis
//     brings them back. A cue moved, deleted or added in Engine after the
//     review: no cue of that track moves. Nor where Engine's cues cannot
//     be read: the save ends, and their blobs stay byte for byte. Restore
//     leaves those two grids, named, unless "Restore the beat grid anyway"
//     is ticked (#453).
// A10 Metadata Backup after a Sync, then rekordbox loses its cues: Restore
//     Metadata brings them back with their names and colours. One still
//     there keeps the name and colour the DJ gave it since, and a pad set
//     on a player does not take the name the player made up. Clean Up and
//     Cues on Duplicate Copies bring names and colours along too.
//
// What is expected comes from the stick before the operation, or from the
// audio this tool wrote, never from what Seabass wrote.
//
// One "RIG RESULT: A1 <what>: PASS|FAIL" line for each thing asked, all
// named up front: one that was not reached is a FAIL. The last line is
// "RIG RESULT: PASS" or "RIG RESULT: FAIL", and the exit code matches.

#include <QCoreApplication>
#include <QElapsedTimer>
#include <QProcess>
#include <QProcessEnvironment>
#include <QThread>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <tuple>
#include <vector>

#include "application/path_key.hpp"
#include "domain/cue_origins.hpp"
#include "engine_change_fixture.hpp"
#include "gui/cue_alignment_controller.hpp"
#include "gui/cue_origins_controller.hpp"
#include "gui/edit/edit_session_registry.hpp"
#include "gui/edit/library_edit_session.hpp"
#include "gui/metadata_backup_controller.hpp"
#include "gui/cleanup_controller.hpp"
#include "gui/library_catalog_cache.hpp"
#include "gui/duplicates_controller.hpp"
#include "gui/metadata_restore_controller.hpp"
#include "gui/original_analysis_controller.hpp"
#include "gui/process_end.hpp"
#include "gui/qt_path.hpp"
#include "gui/rekordbox_export_sync_controller.hpp"
#include "gui/sync_controller.hpp"
#include "gui/track_import_controller.hpp"
#include "infrastructure/engine/engine_blob_check.hpp"
#include "infrastructure/local/cue_origins_file.hpp"
#include "infrastructure/local/metadata_store.hpp"
#include "infrastructure/onelibrary/onelibrary_reader.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"
#include "nothing_else_running.hpp"
#include "rig_check.hpp"
#include "rig_virtual_stick.hpp"
#include "scratch_path.hpp"

using namespace seabass;
using namespace seabass::gui;
using rig::add;
using rig::Check;
using rig::need;
using rig::Problems;
using rig::StickTrack;
using rig::VirtualStick;
using rig::waitUntil;
namespace fs = std::filesystem;

namespace
{

std::string text(double value)
{
    std::ostringstream out;
    out.precision(10);
    out << value;
    return out.str();
}

// ---- the stick as it is ---------------------------------------------------------

// A pad of Engine's, as libdjinterop reads it: in samples.
struct EnginePad
{
    std::string said;  // name and colour
    double start = 0.0;
    double end = 0.0;
};

struct StickState
{
    std::map<std::string, std::string> anlz;  // every file under USBANLZ, by its path there
    std::string pdb;
    std::map<std::string, std::string> deviceRows;    // a row as the app's reader gives it, by file name
    std::map<std::string, std::string> oneLibraryRows;
    testing::DatabaseDump oneLibrary;
    testing::DatabaseDump engine;
    // The same without what every save of both libraries changes: a row's
    // time of the last edit, and how far Engine has read rekordbox's
    // library (#42). Without the cues too, which samePads() compares: one
    // moved away and back can differ in the last bit of its double.
    testing::DatabaseDump engineRows;
    // OneLibrary's cue table: file name, pad, colour, name, loop, in, out.
    std::vector<std::vector<std::string>> cueTable;
    std::map<std::string, std::map<std::string, EnginePad>> pads;  // by track, then "pad 1", "loop 2", "main"
};

std::string hex(const std::string &bytes)
{
    static const char *const Digits = "0123456789abcdef";
    std::string out;
    for (const char c : bytes) {
        out += Digits[static_cast<std::uint8_t>(c) >> 4];
        out += Digits[static_cast<std::uint8_t>(c) & 0xf];
    }
    return out;
}

// The rows of one of the two rekordbox libraries, cue places included.
template <typename Reader>
std::map<std::string, std::string> rowsSaid(Reader &&reader)
{
    std::map<std::string, std::string> out;
    for (const domain::Track &track : reader.readAll()) {
        std::string said = track.sourceId + " \"" + track.title + "\" by \"" + track.artist + "\" " + track.analysisFile
            + " " + text(track.bpm) + " BPM, key \"" + track.key + "\", rating " + std::to_string(track.rating.value_or(-1));
        for (const auto &playlist : track.playlists) {
            said += ", in " + playlist.name + " at " + std::to_string(playlist.position);
        }
        // By pad and place: the order in a list is not the DJ's.
        std::vector<domain::CuePoint> cues = track.cues;
        std::stable_sort(cues.begin(), cues.end(), [](const domain::CuePoint &a, const domain::CuePoint &b) {
            return std::tuple(a.kind, a.hotCueNumber, a.positionMs) < std::tuple(b.kind, b.hotCueNumber, b.positionMs);
        });
        for (const domain::CuePoint &cue : cues) {
            said += (cue.kind == domain::CuePoint::Kind::Hot ? "; pad " + std::to_string(cue.hotCueNumber)
                                                             : std::string("; memory"))
                + " " + text(cue.positionMs) + (cue.isLoop ? "-" + text(cue.loopEndMs) : "") + " \"" + cue.comment + "\" "
                + cue.color;
        }
        out[pathToUtf8(pathFromUtf8(track.filePath).filename())] = said;
    }
    return out;
}

// Everything the checks compare, read from a copy of the stick's
// libraries: a database a killed save left is rolled back in the copy,
// and stays as it is on the stick.
StickState stateOf(const VirtualStick &stick)
{
    StickState state;
    const VirtualStick copy{testing::scratchRoot() / "look"};
    fs::remove_all(copy.root);
    fs::create_directories(copy.root);
    fs::copy(stick.pioneer(), copy.pioneer(), fs::copy_options::recursive);
    fs::copy(stick.engine(), copy.engine(), fs::copy_options::recursive);

    const fs::path anlz = copy.pioneer() / "USBANLZ";
    for (const auto &entry : fs::recursive_directory_iterator(anlz)) {
        if (entry.is_regular_file()) {
            state.anlz[pathToGenericUtf8(entry.path().lexically_relative(anlz))] = rig::readFile(entry.path());
        }
    }
    state.pdb = rig::readFile(copy.pioneer() / "rekordbox" / "export.pdb");
    state.deviceRows = rowsSaid(infrastructure::rekordbox::KaitaiRekordboxReader(pathToUtf8(copy.pioneer())));
    state.oneLibraryRows = rowsSaid(infrastructure::onelibrary::OneLibraryReader(pathToUtf8(copy.pioneer())));
    rig::writePlainOneLibrary(copy, copy.root / "plain.db");
    state.oneLibrary = testing::dumpDatabase(pathToUtf8(copy.root / "plain.db"));
    state.cueTable = testing::sqlRows(pathToUtf8(copy.root / "plain.db"),
                                      "SELECT content.path, cue.kind, colorTableIndex, ifnull(cueComment, ''), isActiveLoop, inUsec, "
                                      "outUsec FROM cue JOIN content USING (content_id) ORDER BY content.path, cue.kind, inUsec;");
    {
        auto database = djinterop::engine::load_database(pathToUtf8(copy.engine()));
        const auto said = [](const std::string &label, const djinterop::pad_color &colour) {
            return "\"" + label + "\" #" + hex({static_cast<char>(colour.r), static_cast<char>(colour.g),
                                                 static_cast<char>(colour.b), static_cast<char>(colour.a)});
        };
        for (const StickTrack &track : rig::stickTracks()) {
            const auto row = database.track_by_id(track.engineId);
            need(row.has_value(), track.name + " has a row in m.db");
            auto &pads = state.pads[track.name];
            // libdjinterop does not come back from some damaged blobs; a
            // check that damages one compares its bytes.
            std::string error;
            const auto damaged = infrastructure::engine::EngineBlobGuard(pathToUtf8(copy.engine())).damaged(track.engineId, &error);
            need(damaged.has_value(), track.name + "'s blobs can be checked: " + error);
            if (*damaged != 0) {
                continue;
            }
            const auto hot = row->hot_cues();
            for (std::size_t i = 0; i < hot.size(); ++i) {
                if (hot[i]) {
                    pads["pad " + std::to_string(i + 1)] = {said(hot[i]->label, hot[i]->color), hot[i]->sample_offset, 0.0};
                }
            }
            const auto loops = row->loops();
            for (std::size_t i = 0; i < loops.size(); ++i) {
                if (loops[i]) {
                    pads["loop " + std::to_string(i + 1)] = {said(loops[i]->label, loops[i]->color),
                                                             loops[i]->start_sample_offset, loops[i]->end_sample_offset};
                }
            }
            if (const auto main = row->main_cue()) {
                pads["main"] = {"", *main, 0.0};
            }
        }
    }
    state.engine = testing::dumpDatabase(pathToUtf8(copy.mdb()));
    need(testing::sqlExec(pathToUtf8(copy.mdb()), "UPDATE PerformanceData SET quickCues = NULL, loops = NULL; "
                                                  "UPDATE Track SET lastEditTime = NULL; "
                                                  "UPDATE Information SET lastRekordBoxLibraryImportReadCounter = NULL;"),
         "the copy of m.db takes the changes for the comparison");
    state.engineRows = testing::dumpDatabase(pathToUtf8(copy.mdb()));
    fs::remove_all(copy.root);
    return state;
}

// ---- comparing -------------------------------------------------------------------

const std::string &anlzOf(const StickState &state, const StickTrack &track, const std::string &extension)
{
    const auto it = state.anlz.find(track.anlz + "/ANLZ0000." + extension);
    need(it != state.anlz.end(), track.name + " has its ." + extension);
    return it->second;
}

std::string padOf(const rig::CueEntry &entry)
{
    return entry.list + (entry.pad ? " pad " + std::to_string(entry.pad) : std::string()) + (entry.loop ? " loop" : "");
}

std::string placeOf(const rig::CueEntry &entry)
{
    return std::to_string(entry.timeMs) + (entry.loop ? "-" + std::to_string(entry.endMs) : std::string());
}

// A track's cue in one list of one file, before and now.
struct CuePair
{
    std::string name;  // "B07 .EXT PCO2 hot pad 3"
    rig::CueEntry was;
    rig::CueEntry is;
};

// Every cue of both lists of both files, by its list and pad: the order
// within a list is not the cue's (the stick has one memory cue and one
// memory loop on a track). One that is gone or new goes to `problems`.
std::vector<CuePair> cuePairs(const StickState &before, const StickState &after, const StickTrack &track, Problems &problems)
{
    std::vector<CuePair> out;
    for (const char *extension : {"DAT", "EXT"}) {
        const auto was = rig::cueEntries(anlzOf(before, track, extension));
        auto is = rig::cueEntries(anlzOf(after, track, extension));
        for (const rig::CueEntry &cue : was) {
            const std::string name = track.name + " ." + extension + " " + padOf(cue);
            const auto it = std::find_if(is.begin(), is.end(),
                                         [&](const rig::CueEntry &other) { return padOf(other) == padOf(cue); });
            if (it == is.end()) {
                problems.push_back(name + " at " + placeOf(cue) + " is gone");
                continue;
            }
            out.push_back({name, cue, *it});
            is.erase(it);
        }
        for (const rig::CueEntry &cue : is) {
            problems.push_back(track.name + " ." + extension + " " + padOf(cue) + " at " + placeOf(cue) + " is new");
        }
    }
    return out;
}

Problems sameMap(const std::map<std::string, std::string> &before, const std::map<std::string, std::string> &after)
{
    Problems out;
    for (const auto &[name, said] : before) {
        const auto it = after.find(name);
        if (it == after.end()) {
            out.push_back(name + " is gone");
        } else if (it->second != said) {
            out.push_back(name + " was: " + said);
            out.push_back(name + " is:  " + it->second);
        }
    }
    for (const auto &[name, said] : after) {
        if (!before.count(name)) {
            out.push_back(name + " is new: " + said);
        }
    }
    return out;
}

// Byte for byte; a file that differs says which of its cues do.
Problems sameAnalysisFiles(const StickState &before, const StickState &after)
{
    Problems out;
    for (const auto &[name, bytes] : before.anlz) {
        const auto it = after.anlz.find(name);
        if (it == after.anlz.end()) {
            out.push_back(name + " is gone");
            continue;
        }
        if (it->second == bytes) {
            continue;
        }
        out.push_back(name + " differs: " + std::to_string(bytes.size()) + " bytes before, "
                      + std::to_string(it->second.size()) + " now");
        const auto was = rig::cueEntries(bytes);
        const auto is = rig::cueEntries(it->second);
        for (std::size_t i = 0; i < std::max(was.size(), is.size()); ++i) {
            if (i >= was.size() || i >= is.size()) {
                out.push_back("  its lists hold " + std::to_string(was.size()) + " cues before, " + std::to_string(is.size())
                              + " now");
                break;
            }
            if (was[i].bytes != is[i].bytes) {
                out.push_back("  " + padOf(was[i]) + " at " + placeOf(was[i]) + " was " + hex(was[i].bytes));
                out.push_back("  " + padOf(is[i]) + " at " + placeOf(is[i]) + " is  " + hex(is[i].bytes));
            }
        }
    }
    for (const auto &[name, bytes] : after.anlz) {
        if (!before.anlz.count(name)) {
            out.push_back(name + " is new, " + std::to_string(bytes.size()) + " bytes");
        }
    }
    return out;
}

// Row for row, every table of the database but those in `besides`.
Problems sameRows(const testing::DatabaseDump &before, const testing::DatabaseDump &after,
                  const std::set<std::string> &besides = {})
{
    Problems out;
    for (const auto &difference : testing::differences(before, after)) {
        if (besides.count(difference.table)) {
            continue;
        }
        const auto columnsOf = [](const std::string &row) {
            std::vector<std::string> columns;
            std::istringstream in(row);
            for (std::string column; std::getline(in, column, '\x1f');) {
                columns.push_back(column);
            }
            return columns;
        };
        // A row that is still there says which of its columns differ.
        const std::size_t rows = std::max(difference.onlyBefore.size(), difference.onlyAfter.size());
        for (std::size_t i = 0; i < rows; ++i) {
            const auto was = columnsOf(i < difference.onlyBefore.size() ? difference.onlyBefore[i] : std::string());
            const auto is = columnsOf(i < difference.onlyAfter.size() ? difference.onlyAfter[i] : std::string());
            const std::string row = difference.table + " row " + (was.empty() ? (is.empty() ? "" : is[0]) : was[0]);
            for (std::size_t column = 0; column < std::max(was.size(), is.size()); ++column) {
                const std::string a = column < was.size() ? was[column] : "nothing";
                const std::string b = column < is.size() ? is[column] : "nothing";
                if (a != b) {
                    out.push_back(row + " column " + std::to_string(column) + " was " + a.substr(0, 300));
                    out.push_back(row + " column " + std::to_string(column) + " is  " + b.substr(0, 300));
                }
            }
        }
    }
    return out;
}

// `dump` without the tracks `ids` in Track and PerformanceData.
testing::DatabaseDump withoutRows(testing::DatabaseDump dump, const std::set<std::string> &ids)
{
    for (const char *table : {"Track", "PerformanceData"}) {
        std::erase_if(dump[table], [&](const std::string &row) { return ids.count(row.substr(0, row.find('\x1f'))) > 0; });
    }
    return dump;
}

// A track's rows in OneLibrary's cue table against those before: pad,
// colour, name and loop, the place to the ms. Where there were none, the
// cues of the track's analysis file, in no colour of the table's. The row
// of `besidesPad` may differ.
Problems cueTableAsBefore(const StickState &before, const StickState &after, const StickTrack &track,
                          const std::string &besidesPad = {},
                          std::vector<rig::DjCue> (*cuesOn)(const std::vector<std::uint32_t> &) = rig::djCues)
{
    const auto rowsOf = [&](const StickState &state) {
        std::vector<std::vector<std::string>> rows;
        std::copy_if(state.cueTable.begin(), state.cueTable.end(), std::back_inserter(rows),
                     [&](const std::vector<std::string> &row) { return row[0] == "/" + track.path; });
        return rows;
    };
    auto was = rowsOf(before);
    const auto is = rowsOf(after);
    if (was.empty() && !is.empty()) {
        std::vector<rig::DjCue> cues = cuesOn(rig::beatsOf(anlzOf(before, track, "DAT")));
        std::stable_sort(cues.begin(), cues.end(), [](const rig::DjCue &a, const rig::DjCue &b) { return a.pad < b.pad; });
        for (const rig::DjCue &cue : cues) {
            const std::string in = std::to_string(std::llround(cue.ms * 1000.0));
            was.push_back({"/" + track.path, std::to_string(cue.pad), "0", cue.nameUtf8, cue.endMs ? "1" : "0", in,
                           cue.endMs ? std::to_string(cue.endMs) + "000" : in});
        }
    }
    Problems out;
    if (was.size() != is.size()) {
        out.push_back(track.name + " has " + std::to_string(is.size()) + " rows in the cue table, expected "
                      + std::to_string(was.size()));
        return out;
    }
    for (std::size_t i = 0; i < was.size(); ++i) {
        const bool same = std::equal(was[i].begin(), was[i].begin() + 5, is[i].begin())
            && std::abs(std::stoll(was[i][5]) - std::stoll(is[i][5])) < 1000
            && std::abs(std::stoll(was[i][6]) - std::stoll(is[i][6])) < 1000;
        if (!same && was[i][1] != besidesPad) {
            const auto said = [](const std::vector<std::string> &row) {
                return "pad " + row[1] + " colour " + row[2] + " \"" + row[3] + "\" loop " + row[4] + " " + row[5] + "-" + row[6];
            };
            out.push_back(track.name + " in the cue table was: " + said(was[i]));
            out.push_back(track.name + " in the cue table is:  " + said(is[i]));
        }
    }
    return out;
}

// Every byte of every cue kept but its place.
Problems sameButPlaces(const StickState &before, const StickState &after, const StickTrack &track)
{
    Problems out;
    for (const CuePair &cue : cuePairs(before, after, track, out)) {
        if (cue.was.dressed != cue.is.dressed) {
            out.push_back(cue.name + " was " + hex(cue.was.bytes));
            out.push_back(cue.name + " is  " + hex(cue.is.bytes));
        }
    }
    return out;
}

// Every byte of every cue, wherever it is in its list.
Problems sameCues(const StickState &before, const StickState &after, const StickTrack &track)
{
    Problems out;
    for (const CuePair &cue : cuePairs(before, after, track, out)) {
        if (cue.was.bytes != cue.is.bytes) {
            out.push_back(cue.name + " at " + placeOf(cue.was) + " was " + hex(cue.was.bytes));
            out.push_back(cue.name + " at " + placeOf(cue.is) + " is  " + hex(cue.is.bytes));
        }
    }
    return out;
}

// How far a pad goes with the new grid, 3 ms either way: Seabass measures
// its grid from the audio.
constexpr double GridWithinMs = 3.0;
double movesBy(const StickTrack &track, std::uint32_t pad)
{
    return pad == rig::OffBeatPad ? 0.0 : track.cuesMoveMs;
}

Problems movedWithTheGrid(const StickState &before, const StickState &after, const StickTrack &track)
{
    Problems out;
    for (const CuePair &cue : cuePairs(before, after, track, out)) {
        const double wanted = movesBy(track, cue.was.pad);
        const double moved = double(cue.is.timeMs) - cue.was.timeMs;
        const double endMoved = cue.was.loop ? double(cue.is.endMs) - cue.was.endMs : moved;
        if (std::abs(moved - wanted) > (wanted > 0.0 ? GridWithinMs : 0.0) || std::abs(endMoved - moved) > 1.0) {
            out.push_back(cue.name + " went from " + placeOf(cue.was) + " to " + placeOf(cue.is) + ", expected by "
                          + text(wanted));
        }
    }
    return out;
}

// "pad 3" and "loop 3" are 3, "main" is 0.
std::uint32_t enginePadNumber(const std::string &pad)
{
    return pad == "main" ? 0 : static_cast<std::uint32_t>(pad.back() - '0');
}

// Engine's pads of one track: the same ones with the same names and
// colours, each moved with the new grid, or where it was.
constexpr double SamePlaceMs = 0.01;
Problems samePads(const StickState &before, const StickState &after, const StickTrack &track, bool moved,
                  double samePlaceMs = SamePlaceMs)
{
    Problems out;
    const auto &was = before.pads.at(track.name);
    const auto &is = after.pads.at(track.name);
    const auto ms = [&](double samples) { return samples * 1000.0 / track.rate; };
    for (const auto &[pad, cue] : was) {
        const auto it = is.find(pad);
        if (it == is.end()) {
            out.push_back(track.name + " Engine " + pad + " is gone");
            continue;
        }
        if (it->second.said != cue.said) {
            out.push_back(track.name + " Engine " + pad + " was " + cue.said + ", is " + it->second.said);
        }
        const double wanted = moved ? movesBy(track, enginePadNumber(pad)) : 0.0;
        const double within = wanted > 0.0 ? GridWithinMs : samePlaceMs;
        const double by = ms(it->second.start - cue.start);
        const double endBy = cue.end > 0.0 ? ms(it->second.end - cue.end) : by;
        if (std::abs(by - wanted) > within || std::abs(endBy - wanted) > within) {
            out.push_back(track.name + " Engine " + pad + " went from " + text(ms(cue.start)) + " to "
                          + text(ms(it->second.start)) + " ms (its end by " + text(endBy) + "), expected by " + text(wanted));
        }
    }
    for (const auto &[pad, cue] : is) {
        if (!was.count(pad)) {
            out.push_back(track.name + " Engine " + pad + " is new: " + cue.said);
        }
    }
    return out;
}

// ---- the app ---------------------------------------------------------------------

// The pages' controllers and the stick's edit session.
struct App
{
    explicit App(const VirtualStick &stick) : pioneer(pathToQString(stick.pioneer())), engine(pathToQString(stick.engine()))
    {
        auto *registry = EditSessionRegistry::instance();
        session = registry->openSession(registry->libraryIdForPath(pioneer), QStringLiteral("VIRTUAL"), pioneer, engine);
        need(session != nullptr, "the stick has an edit session");
        QObject::connect(session, &LibraryEditSession::saveFinished, &alive, [this] { ++finished; });
        importer.setExperimentalEnabled(true);
    }

    // Save, or Undo Last Save; what it said that was not all well.
    // `overAsked`: the yes to the question that undo ended on.
    std::string write(bool undo, bool overAsked = false)
    {
        const int before = finished;
        if (overAsked) {
            session->undoLastSaveOverAsked();
        } else if (undo) {
            session->undoLastSave();
        } else {
            session->save();
        }
        need(waitUntil([&] { return finished > before; }), "the save ends");
        const QVariantMap summary = session->lastSummary();
        const std::string said = summary.value("error").toString().toStdString() + summary.value("warning").toString().toStdString();
        std::cout << "  " << (undo ? "undone" : "saved") << ": " << summary.value("written").toInt() << " of "
                  << summary.value("total").toInt() << (said.empty() ? "" : ", but: " + said) << std::endl;
        return said.empty() && summary.value("written").toInt() == 0 ? "nothing was written" : said;
    }

    // Analyse again with every track's cues to follow its new grid;
    // the number of tracks staged.
    int analyseAgain(const QString &playlist)
    {
        need(importer.analyseAgain(pioneer, engine, playlist), "Analyse again starts: " + importer.errorMessage().toStdString());
        need(waitUntil([&] { return !importer.busy(); }), "Analyse again ends");
        need(importer.errorMessage().isEmpty(), "Analyse again: " + importer.errorMessage().toStdString());
        importer.setMoveCuesForAll(true);
        const QVariantMap again = importer.lastReanalysis();
        for (const char *what : {"analysed", "leftAlone", "cuesToMove", "autoCues", "askedCues", "gridChangedTooMuch"}) {
            std::cout << "  " << what << " " << again.value(QLatin1String(what)).toInt();
        }
        std::cout << std::endl;
        return importer.lastReanalysis().value("analysed").toInt();
    }

    int restoreOriginal(const QString &playlist)
    {
        need(restorer.restoreOriginalAnalysis(pioneer, engine, playlist),
             "the restore starts: " + restorer.errorMessage().toStdString());
        need(waitUntil([&] { return !restorer.busy(); }), "the restore is prepared");
        need(restorer.errorMessage().isEmpty(), "the restore: " + restorer.errorMessage().toStdString());
        restorer.setMoveCuesBackForAll(true);
        return restorer.lastRestore().value("staged").toInt();
    }

    void scan(SyncController &sync)
    {
        sync.analyze(pioneer, engine, QString());
        need(waitUntil([&] { return !sync.busy(); }), "the scan ends");
        need(sync.errorMessage().isEmpty(), "the scan: " + sync.errorMessage().toStdString());
    }

    QString pioneer;
    QString engine;
    LibraryEditSession *session = nullptr;
    TrackImportController importer;
    OriginalAnalysisController restorer;
    int finished = 0;
    QObject alive;  // the session outlives this: a stick opened again has the same one
};

// The tracks of "T73 Order" that have audio: B11 is in it too, and left
// alone, its file not being the one its rows describe.
std::vector<StickTrack> orderTracks()
{
    std::vector<StickTrack> out;
    for (const StickTrack &track : rig::stickTracks()) {
        if (track.name[0] == 'B') {
            out.push_back(track);
        }
    }
    return out;
}

// ---- A1 ----------------------------------------------------------------------------

void analyseAndRestore(Check &check, const fs::path &fixture)
{
    const VirtualStick stick = rig::makeVirtualStick(fixture, testing::scratchRoot() / "stick");
    const StickState before = stateOf(stick);
    const auto &tracks = rig::stickTracks();
    App app(stick);

    // Two that a player analysed, three it did not.
    const int analysed = app.analyseAgain(QStringLiteral("T73 Folder/T73 New")) + app.analyseAgain(QStringLiteral("T73 Order"));
    check.is("analysed-again", analysed == static_cast<int>(tracks.size()));
    if (!check.is("analyse-again-saved", app.write(false).empty())) {
        return;
    }
    // The files as they were, but for the seek data of every cue the new
    // grid moves: for its old place, so gone for good, Restore or not.
    StickState expected = before;
    for (const StickTrack &track : tracks) {
        std::string &ext = expected.anlz.at(track.anlz + "/ANLZ0000.EXT");
        ext = rig::withoutSeekData(ext, [&](const rig::CueEntry &cue) { return movesBy(track, cue.pad) > 0.0; });
    }
    const StickState between = stateOf(stick);
    Problems dressed;
    Problems places;
    Problems engine;
    for (const StickTrack &track : tracks) {
        add(dressed, sameButPlaces(expected, between, track));
        add(places, movedWithTheGrid(before, between, track));
        add(engine, samePads(before, between, track, true));
    }
    check.none("rekordbox-cues-keep-names-colours-loops", dressed);
    check.none("rekordbox-cues-moved-with-the-grid", places);
    check.none("engine-cues-moved-and-nothing-else", engine);

    int restored = app.restoreOriginal(QStringLiteral("T73 Folder/T73 New"));
    restored += app.restoreOriginal(QStringLiteral("T73 Order"));
    check.is("restore-staged", restored == static_cast<int>(tracks.size()));
    if (!check.is("restore-saved", app.write(false).empty())) {
        return;
    }
    const StickState after = stateOf(stick);
    Problems cues;
    for (const StickTrack &track : tracks) {
        add(cues, sameCues(expected, after, track));
    }
    check.none("rekordbox-cues-as-before", cues);
    // And the rest of those files, with the order of their lists.
    check.none("analysis-files-byte-for-byte", sameAnalysisFiles(expected, after));
    check.none("export-pdb-as-before", sameMap(before.deviceRows, after.deviceRows));
    Problems oneLibrary = sameMap(before.oneLibraryRows, after.oneLibraryRows);
    // Its cue table apart: a save writes a track's rows anew, and fills
    // the table where rekordbox had left it empty.
    add(oneLibrary, sameRows(before.oneLibrary, after.oneLibrary, {"cue", "sqlite_sequence"}));
    for (const StickTrack &track : tracks) {
        add(oneLibrary, cueTableAsBefore(before, after, track));
    }
    check.none("onelibrary-as-before", oneLibrary);

    // Where Engine had no analysis of its own it keeps Seabass's grid, and
    // its cues stay on that grid (restore_analysis_change.hpp): as they
    // were after Analyse again, then.
    Problems pads;
    std::set<std::string> keepSeabass;
    for (const StickTrack &track : tracks) {
        add(pads, samePads(track.playerAnalysed ? before : between, after, track, false));
        if (!track.playerAnalysed) {
            keepSeabass.insert(std::to_string(track.engineId));
        }
    }
    check.none("engine-cues-as-before", pads);
    // Everything else in m.db, the player's grids and waveforms with it.
    check.none("engine-as-before", sameRows(withoutRows(before.engineRows, keepSeabass), withoutRows(after.engineRows, keepSeabass)));
}

// ---- A2 ----------------------------------------------------------------------------

// The process that is killed.
int saveToBeKilled(const VirtualStick &stick)
{
    App app(stick);
    need(app.analyseAgain(QStringLiteral("T73 Order")) == static_cast<int>(orderTracks().size()), "every track is analysed");
    std::cout << "saving" << std::endl;
    app.write(false);
    std::cout << "the save was over before the kill" << std::endl;
    return 0;
}

// The session a person opens next. `mustAsk`: the save had written before
// it was cut off, so the undo has to ask.
int recover(const VirtualStick &stick, bool mustAsk)
{
    App app(stick);
    SyncController sync;
    app.scan(sync);
    std::cout << "  read: rekordbox " << sync.rekordboxTrackCount() << ", OneLibrary " << sync.oneLibraryTrackCount()
              << ", Engine " << sync.engineTrackCount() << " tracks" << std::endl;
    need(sync.rekordboxTrackCount() == 11 && sync.oneLibraryTrackCount() == 11 && sync.engineTrackCount() == 11,
         "all 11 tracks of every library are read");
    need(waitUntil([&] { return app.session->interruptedSave(); }, 10), "the session knows the last save did not finish");
    need(app.session->canUndo(), "Undo Last Save is offered");
    // Nothing proves in a new process that the files are as the cut-off save
    // left them: the undo asks once, with nothing put back yet (#413).
    const StickState cutOff = stateOf(stick);
    std::string said = app.write(true);
    const bool asked = !app.session->lastSummary().value("undoQuestion").toString().isEmpty();
    need(asked || !mustAsk, "the undo asks before it puts files back");
    if (asked) {
        const StickState now = stateOf(stick);
        Problems touched = sameAnalysisFiles(cutOff, now);
        if (now.pdb != cutOff.pdb) {
            touched.push_back("export.pdb differs");
        }
        add(touched, sameRows(cutOff.oneLibrary, now.oneLibrary));
        add(touched, sameRows(cutOff.engine, now.engine));
        need(touched.empty(), "the question comes with nothing changed" + (touched.empty() ? "" : ": " + touched.front()));
        std::cout << "  answered: Put back" << std::endl;
        said = app.write(true, true);
    }
    need(said.empty(), "the undo: " + said);
    need(!app.session->interruptedSave(), "the last save no longer counts as unfinished");
    return 0;
}

// Which cues of `now` are not where they were and have no line in the
// cue-origins record that says where that was. `moved` counts all that
// are not where they were, by library.
Problems movedUnrecorded(const VirtualStick &stick, const StickState &before, const StickState &now,
                         std::map<std::string, int> &moved)
{
    Problems out;
    for (const StickTrack &track : orderTracks()) {
        const auto found =
            infrastructure::local::StickCueOriginsStore(stick.root).find(application::normalizedPathKey(track.path));
        const auto recorded = [&](const std::string &library, bool hot, std::uint32_t pad, bool loop, double ms, double within) {
            return found.status == infrastructure::local::CueOriginsLookup::Status::Found
                && std::any_of(found.record.cues.begin(), found.record.cues.end(), [&](const domain::CueOrigin &line) {
                       return line.library.rfind(library, 0) == 0
                           && (line.origin.kind == domain::CuePoint::Kind::Hot) == hot
                           && (!hot || line.origin.hotCueNumber == static_cast<int>(pad)) && line.origin.isLoop == loop
                           && std::abs(line.origin.positionMs - ms) < within;
                   });
        };
        for (const char *extension : {"DAT", "EXT"}) {
            const auto was = rig::cueEntries(anlzOf(before, track, extension));
            const auto is = rig::cueEntries(anlzOf(now, track, extension));
            for (const rig::CueEntry &cue : was) {
                const bool there = std::any_of(is.begin(), is.end(), [&](const rig::CueEntry &other) {
                    return other.list == cue.list && other.pad == cue.pad && other.loop == cue.loop
                        && other.timeMs == cue.timeMs && other.endMs == cue.endMs;
                });
                if (there) {
                    continue;
                }
                ++moved["rekordbox"];
                if (!recorded("rekordbox:", cue.pad != 0, cue.pad, cue.loop, cue.timeMs, 1.0)) {
                    out.push_back(track.name + " ." + extension + " " + padOf(cue) + " has left " + placeOf(cue)
                                  + " ms, and no record says so");
                }
            }
        }
        for (const auto &[pad, cue] : before.pads.at(track.name)) {
            const auto &pads = now.pads.at(track.name);
            const auto it = pads.find(pad);
            const double within = SamePlaceMs * track.rate / 1000.0;
            if (it != pads.end() && std::abs(it->second.start - cue.start) < within
                && std::abs(it->second.end - cue.end) < within) {
                continue;
            }
            ++moved["Engine"];
            const double ms = cue.start * 1000.0 / track.rate;
            if (!recorded("engine", pad != "main", enginePadNumber(pad), pad[0] == 'l', ms, 0.1)) {
                out.push_back(track.name + " Engine " + pad + " has left " + text(ms) + " ms, and no record says so");
            }
        }
    }
    return out;
}

void killedMidSave(Check &check, const fs::path &fixture, const std::vector<std::string> &names)
{
    const VirtualStick made = rig::makeVirtualStick(fixture, testing::scratchRoot() / "made");
    const StickState before = stateOf(made);
    const VirtualStick stick{testing::scratchRoot() / "stick"};
    const fs::path note = infrastructure::paths::stickBackupsDir(stick.root) / ".save-in-progress";

    const auto stamp = [](const fs::path &file) {
        std::error_code ec;
        const auto time = fs::last_write_time(file, ec);
        return ec ? fs::file_time_type::min() : time;
    };
    std::map<fs::path, fs::file_time_type> stamps;  // the analysis files, and m.db, before the save
    const auto analysisFilesChanged = [&] {
        int changed = 0;
        for (const auto &[file, time] : stamps) {
            changed += file != stick.mdb() && stamp(file) != time ? 1 : 0;
        }
        return changed;
    };
    const std::map<std::string, std::function<bool()>> moments{
        // With the record first, no cue has moved here: that must read as
        // not moved, and be undone like any other.
        {"record", [&] { return fs::exists(infrastructure::paths::stickCueOriginsDir(stick.root)); }},
        {"first-analysis-file", [&] { return analysisFilesChanged() >= 1; }},
        {"fourth-analysis-file", [&] { return analysisFilesChanged() >= 4; }},
        {"engine", [&] { return stamp(stick.mdb()) != stamps.at(stick.mdb()); }},
    };

    // A killed process leaves its own temporary files: they go with this
    // check's scratch folder.
    const fs::path temporary = testing::scratchRoot() / "tmp";
    fs::create_directories(temporary);
    QProcessEnvironment environment = QProcessEnvironment::systemEnvironment();
    for (const char *variable : {"TMPDIR", "TMP", "TEMP"}) {
        environment.insert(QString::fromLatin1(variable), pathToQString(temporary));
    }

    std::map<std::string, int> moved;
    for (const std::string &name : names) {
        const auto &reached = moments.at(name);
        bool cut = false;
        // A save that is over before the kill lands proves nothing, and is
        // made again.
        for (int attempt = 1; attempt <= 5 && !cut; ++attempt) {
            fs::remove_all(stick.root);
            fs::copy(made.root, stick.root, fs::copy_options::recursive);
            stamps.clear();
            stamps[stick.mdb()] = stamp(stick.mdb());
            for (const StickTrack &track : orderTracks()) {
                for (const char *extension : {"DAT", "EXT"}) {
                    stamps[stick.anlz(track, extension)] = stamp(stick.anlz(track, extension));
                }
            }
            QProcess process;
            process.setProcessChannelMode(QProcess::MergedChannels);
            process.setProcessEnvironment(environment);
            process.start(QCoreApplication::applicationFilePath(), {QStringLiteral("--save"), pathToQString(stick.root)});
            need(process.waitForStarted(), "the process to kill starts");
            QByteArray said;
            while (!said.contains("saving") && process.state() == QProcess::Running) {
                process.waitForReadyRead(1000);
                said += process.readAll();
            }
            QElapsedTimer clock;
            clock.start();
            bool seen = false;
            // The stick is looked at as fast as it goes; the process only
            // now and then.
            for (int i = 0; !(seen = reached()) && clock.elapsed() < 120000; ++i) {
                if (i % 200 == 0 && (process.state() == QProcess::NotRunning || process.waitForFinished(0))) {
                    break;
                }
                QThread::usleep(20);
            }
            process.kill();
            process.waitForFinished(30000);
            said += process.readAll();
            cut = seen && process.exitStatus() == QProcess::CrashExit && fs::exists(note);
            std::cout << "  " << name << ", attempt " << attempt << ": "
                      << (cut ? "killed in the middle of the save, " + std::to_string(clock.elapsed()) + " ms into it"
                              : "no save cut short: " + said.trimmed().toStdString())
                      << std::endl;
        }
        if (!check.is(name + ":save-cut-short", cut)) {
            continue;
        }
        check.none(name + ":moved-cues-are-on-record", movedUnrecorded(stick, before, stateOf(stick), moved));

        QProcess fresh;
        fresh.setProcessChannelMode(QProcess::ForwardedChannels);
        fresh.start(QCoreApplication::applicationFilePath(), {QStringLiteral("--recover"), pathToQString(stick.root),
                                                             name == "record" ? QStringLiteral("may-ask")
                                                                              : QStringLiteral("must-ask")});
        fresh.waitForFinished(300000);
        if (!check.is(name + ":fresh-process-reads-and-undoes",
                      fresh.exitStatus() == QProcess::NormalExit && fresh.exitCode() == 0 && !fs::exists(note))) {
            continue;
        }
        const StickState after = stateOf(stick);
        Problems back = sameAnalysisFiles(before, after);
        if (after.pdb != before.pdb) {
            back.push_back("export.pdb differs");
        }
        add(back, sameRows(before.oneLibrary, after.oneLibrary));
        add(back, sameRows(before.engine, after.engine));
        check.none(name + ":everything-as-before", back);
    }
    std::cout << "  cues found moved after a kill: " << moved["rekordbox"] << " in rekordbox's lists, " << moved["Engine"]
              << " in Engine" << std::endl;
    // Or the record was never asked about.
    check.is("a-cue-had-moved-in-both-libraries", moved["rekordbox"] > 0 && moved["Engine"] > 0);
}

// ---- A3 ----------------------------------------------------------------------------

// A hot cue's colour in a PCO2 entry: the palette code and RGB after the
// name. Nothing for the others; a memory cue's is in its fixed part.
std::string colourOf(const rig::CueEntry &cue)
{
    return cue.list == "PCO2 hot" ? cue.bytes.substr(44 + rig::getBE(cue.bytes, 40), 4) : std::string();
}

// The entry but for its place and a hot cue's colour.
std::string withoutColour(const rig::CueEntry &cue)
{
    std::string out = cue.dressed;
    if (cue.list == "PCO2 hot") {
        out.replace(44 + rig::getBE(cue.bytes, 40), 4, 4, '.');
    }
    return out;
}

void engineWins(Check &check, const fs::path &fixture)
{
    const VirtualStick stick = rig::makeVirtualStick(fixture, testing::scratchRoot() / "stick");
    const StickTrack track = orderTracks().front();
    constexpr std::uint32_t Disputed = 5;
    const auto cues = rig::djCues(rig::beatsOf(rig::readFile(stick.anlz(track, "DAT"))));
    rig::setEnginePads(stick, track, cues, {{0, 0.02}, {1, 0.02}, {2, -0.02}, {3, -0.02}, {Disputed, 1000.0}, {8, 0.02}},
                       {{3, 0x00A0FF}, {8, rig::NoColour}});
    const StickState before = stateOf(stick);
    App app(stick);
    SyncController sync;
    app.scan(sync);
    // The other tracks' memory cues, which Sync would put on Engine's free
    // pads, are offered too, and not taken.
    std::cout << "  " << sync.conflictCount() << " conflict(s), " << sync.planCount() << " track(s) ready to sync" << std::endl;
    if (!check.is("one-conflict", sync.conflictCount() == 1 && app.session->pendingCount() == 0)) {
        return;
    }
    sync.resolveConflict(0, false);
    check.is("engine-picked", sync.conflictCount() == 0 && app.session->pendingCount() == 1);
    if (!check.is("saved", app.write(false).empty())) {
        return;
    }
    need(waitUntil([&] { return !sync.busy(); }), "the scan after the save ends");
    const StickState after = stateOf(stick);

    const double enginePlace = before.pads.at(track.name).at("pad 5").start * 1000.0 / track.rate;
    Problems disputed;
    Problems others;
    Problems colours;
    Problems places;
    for (const CuePair &cue : cuePairs(before, after, track, others)) {
        if (cue.was.pad == Disputed) {
            if (std::abs(cue.is.timeMs - enginePlace) > 1.0) {
                disputed.push_back(cue.name + " is at " + placeOf(cue.is) + ", in Engine at " + text(enginePlace));
            }
            continue;
        }
        if (cue.was.timeMs != cue.is.timeMs || cue.was.endMs != cue.is.endMs) {
            places.push_back(cue.name + " was at " + placeOf(cue.was) + ", is at " + placeOf(cue.is));
        }
        // A colour goes along when cues are written and is never compared
        // (Sebastian): Engine's where Engine has one, else the one stored.
        if (cue.was.list == "PCO2 hot") {
            const std::string said = before.pads.at(track.name).at((cue.was.loop ? "loop " : "pad ") + std::to_string(cue.was.pad)).said;
            const std::string engine = said.substr(said.size() - 8);  // rrggbbaa
            const std::string stored = hex(colourOf(cue.was));        // code, then rrggbb
            const std::string is = hex(colourOf(cue.is));
            const bool none = engine.substr(6) == "00";
            const bool same = none || engine.substr(0, 6) == stored.substr(2);
            if (same ? is != stored : is.substr(2) != engine.substr(0, 6)) {
                colours.push_back(cue.name + " was " + stored + ", in Engine " + engine + ", is " + is);
            }
        }
        if (withoutColour(cue.was) != withoutColour(cue.is)) {
            others.push_back(cue.name + " was " + hex(cue.was.bytes));
            others.push_back(cue.name + " is  " + hex(cue.is.bytes));
        }
    }
    check.none("disputed-pad-has-engines-place", disputed);
    Problems table;
    int rows = 0;
    for (const auto &row : after.cueTable) {
        if (row[0] == "/" + track.path && row[1] == std::to_string(Disputed)) {
            ++rows;
            if (std::abs(std::stoll(row[5]) / 1000.0 - enginePlace) > 1.0) {
                table.push_back(track.name + " pad " + row[1] + " in the cue table is at " + row[5] + " us, in Engine at "
                                + text(enginePlace) + " ms");
            }
        }
    }
    if (rows != 1) {
        table.push_back(track.name + " has " + std::to_string(rows) + " rows for the pad in the cue table");
    }
    check.none("disputed-pad-has-engines-place-in-onelibrary", table);
    check.none("other-cues-keep-names-and-loops", others);
    check.none("other-cues-colours-carried", colours);
    check.none("other-cues-keep-places", places);
    check.none("other-cues-as-before-in-onelibrary", cueTableAsBefore(before, after, track, std::to_string(Disputed)));
    Problems rest;
    for (const char *extension : {"DAT", "EXT"}) {
        if (rig::withoutCueLists(anlzOf(before, track, extension)) != rig::withoutCueLists(anlzOf(after, track, extension))) {
            rest.push_back(track.name + " ." + extension + " differs outside its cue lists");
        }
    }
    check.none("grid-and-waveforms-as-before", rest);
    StickState besides = after;
    for (const char *extension : {"/ANLZ0000.DAT", "/ANLZ0000.EXT"}) {
        besides.anlz[track.anlz + extension] = before.anlz.at(track.anlz + extension);
    }
    check.none("other-tracks-as-before", sameAnalysisFiles(before, besides));
    check.none("engine-as-before", sameRows(before.engine, after.engine));
}

// ---- A4 ----------------------------------------------------------------------------

void alignAndPutBack(Check &check, const fs::path &fixture)
{
    const VirtualStick stick = rig::makeVirtualStick(fixture, testing::scratchRoot() / "stick", rig::handSetCues);
    const StickState before = stateOf(stick);
    const auto &tracks = rig::stickTracks();
    App app(stick);

    // Where every cue belongs: on the beat of djCues(), but for pad 8 and
    // pad 5, which stay. Engine has a grid on the tracks a player analysed.
    const auto stays = [](std::uint32_t pad) { return pad == 5 || pad == rig::OffBeatPad; };
    StickState expected = before;
    for (const StickTrack &track : tracks) {
        std::string &ext = expected.anlz.at(track.anlz + "/ANLZ0000.EXT");
        ext = rig::withoutSeekData(ext, [&](const rig::CueEntry &cue) { return !stays(cue.pad); });
    }

    CueAlignmentController align;
    align.scan(app.pioneer, app.engine);
    need(waitUntil([&] { return !align.busy(); }), "the scan for cues off their beat ends");
    need(align.errorMessage().isEmpty(), "Align Cue Points: " + align.errorMessage().toStdString());
    std::cout << "  " << align.tracks()->count() << " rows with cues off their beat, " << align.tickableCount()
              << " to tick, " << align.cuePointCount() << " points" << std::endl;
    // The five in rekordbox, and the two with a grid of Engine's own.
    check.is("off-beat-cues-found", align.tracks()->count() == 7 && align.tickableCount() == 7);
    align.tickAll(true);
    // Ticking stages the moves (#225).
    if (!check.is("align-saved", app.session->pendingCount() > 0 && app.write(false).empty())) {
        return;
    }
    const StickState between = stateOf(stick);
    Problems dressed;
    Problems places;
    Problems engine;
    Problems ends;
    for (const StickTrack &track : tracks) {
        add(dressed, sameButPlaces(expected, between, track));
        const auto beats = rig::beatsOf(anlzOf(before, track, "DAT"));
        const auto onBeat = [&](double ms) {
            return std::any_of(beats.begin(), beats.end(), [&](std::uint32_t beat) { return std::abs(beat - ms) <= 1.0; });
        };
        for (const CuePair &cue : cuePairs(before, between, track, places)) {
            const bool right = stays(cue.was.pad)
                ? cue.was.bytes == cue.is.bytes
                : std::abs(double(cue.is.timeMs) - cue.was.timeMs) <= 16.0 && onBeat(cue.is.timeMs);
            if (!right) {
                places.push_back(cue.name + " went from " + placeOf(cue.was) + " to " + placeOf(cue.is));
            }
            if (cue.was.loop && (std::abs(double(cue.is.endMs) - cue.was.endMs) > 7.0 || !onBeat(cue.is.endMs))) {
                ends.push_back(cue.name + " went from " + placeOf(cue.was) + " to " + placeOf(cue.is));
            }
        }
        if (!track.playerAnalysed) {
            add(engine, samePads(before, between, track, false));
            continue;
        }
        for (const auto &[pad, cue] : before.pads.at(track.name)) {
            const EnginePad &is = between.pads.at(track.name).at(pad);
            const double was = cue.start * 1000.0 / track.rate;
            const double now = is.start * 1000.0 / track.rate;
            const bool right = is.said == cue.said
                && (stays(enginePadNumber(pad)) ? std::abs(now - was) <= SamePlaceMs : std::abs(now - was) <= 17.0 && onBeat(now));
            if (!right) {
                engine.push_back(track.name + " Engine " + pad + " " + cue.said + " went from " + text(was) + " to " + text(now)
                                 + " " + is.said);
            }
            const double end = is.end * 1000.0 / track.rate;
            if (cue.end > 0.0 && !onBeat(end)) {
                ends.push_back(track.name + " Engine " + pad + " ended at " + text(cue.end * 1000.0 / track.rate) + ", now at "
                               + text(end));
            }
        }
    }
    check.none("rekordbox-cues-keep-names-colours-loops", dressed);
    check.none("rekordbox-cues-on-their-beat", places);
    check.none("engine-cues-on-their-beat", engine);
    // Pad 2's was on its beat, the memory loop's was not.
    check.none("loop-ends-on-their-beat", ends);

    CueOriginsController origins;
    const auto look = [&] {
        origins.scan(app.pioneer, app.engine);
        need(waitUntil([&] { return !origins.busy(); }), "the scan for moved cues ends");
        need(origins.errorMessage().isEmpty(), "Cue points Seabass moved: " + origins.errorMessage().toStdString());
    };
    look();
    std::cout << "  moved by Seabass: " << origins.awayCount() << " cues on " << origins.awayTrackCount() << " tracks" << std::endl;
    check.is("moved-cues-listed", origins.awayTrackCount() == static_cast<int>(tracks.size()) && origins.movedSinceCount() == 0);
    origins.selectAll(true);
    origins.stage();
    if (!check.is("put-back-saved", app.session->pendingCount() > 0 && app.write(false).empty())) {
        return;
    }
    const StickState after = stateOf(stick);
    Problems cues;
    Problems pads;
    for (const StickTrack &track : tracks) {
        add(cues, sameCues(expected, after, track));
        add(pads, samePads(before, after, track, false));
    }
    check.none("rekordbox-cues-as-before", cues);
    check.none("analysis-files-byte-for-byte", sameAnalysisFiles(expected, after));
    check.none("export-pdb-as-before", sameMap(before.deviceRows, after.deviceRows));
    Problems oneLibrary = sameMap(before.oneLibraryRows, after.oneLibraryRows);
    add(oneLibrary, sameRows(before.oneLibrary, after.oneLibrary, {"cue", "sqlite_sequence"}));
    for (const StickTrack &track : tracks) {
        add(oneLibrary, cueTableAsBefore(before, after, track, {}, rig::handSetCues));
    }
    check.none("onelibrary-as-before", oneLibrary);
    check.none("engine-cues-as-before", pads);
    check.none("engine-as-before", sameRows(before.engineRows, after.engineRows));
    look();
    check.is("nothing-left-to-put-back", origins.awayTrackCount() == 0);
}

// ---- A5 ----------------------------------------------------------------------------

// `dat` with every beat of its grid `ms` later.
std::string withGridLater(std::string dat, std::uint32_t ms)
{
    for (const rig::AnlzSection &section : rig::sectionsOf(dat)) {
        if (section.tag == "PQTZ") {
            for (std::size_t at = section.at + rig::getBE(dat, section.at + 4); at < section.at + section.size; at += 8) {
                std::string time;
                rig::addBE(time, rig::getBE(dat, at + 4) + ms);
                dat.replace(at + 4, 4, time);
            }
        }
    }
    return dat;
}

// Every analysis file there with every byte outside its cue lists, and
// every byte of every cue: cues written back may be in another order.
// `besides` names a file whose cues are asked about elsewhere.
Problems sameAnalysesAndCues(const StickState &before, const StickState &after, const std::string &besides = {})
{
    Problems out;
    if (before.anlz.size() != after.anlz.size()) {
        out.push_back(std::to_string(before.anlz.size()) + " analysis files before, " + std::to_string(after.anlz.size()) + " now");
    }
    for (const auto &[name, bytes] : before.anlz) {
        const auto it = after.anlz.find(name);
        if (it == after.anlz.end()) {
            out.push_back(name + " is gone");
            continue;
        }
        if (rig::withoutCueLists(bytes) != rig::withoutCueLists(it->second)) {
            out.push_back(name + " has another grid or other waveforms");
        }
        const auto cuesOf = [](const std::string &file) {
            std::multiset<std::string> cues;
            for (const rig::CueEntry &cue : rig::cueEntries(file)) {
                cues.insert(cue.list + " " + hex(cue.bytes));
            }
            return cues;
        };
        const auto was = cuesOf(bytes);
        const auto is = cuesOf(it->second);
        if (name != besides && was != is) {
            out.push_back(name + " has other cues: " + std::to_string(was.size()) + " before, " + std::to_string(is.size()) + " now");
        }
    }
    return out;
}

void backUpMetadata(const VirtualStick &stick, const QString &label)
{
    MetadataBackupController backup;
    const QString pioneer = pathToQString(stick.pioneer());
    need(backup.selectStick(pioneer, EditSessionRegistry::instance()->libraryIdForPath(pioneer), label), "Metadata Backup reads the stick");
    need(waitUntil([&] { return !backup.busy(); }), "Metadata Backup's scan ends");
    backup.stageAllForAdd();
    backup.save();
    need(waitUntil([&] { return !backup.busy() && backup.hasResult(); }), "the backup ends");
    need(backup.errorMessage().isEmpty(), "Metadata Backup: " + backup.errorMessage().toStdString());
    const QVariantMap run = backup.lastRun();
    std::cout << "  " << label.toStdString() << ": " << run.value("analysesAdded").toInt() << " analyses backed up, "
              << run.value("analysisFilesAdded").toInt() << " files" << std::endl;
    need(run.value("analysesAdded").toInt() > 0 && run.value("analysisProblemCount").toInt() == 0 && backup.analysesToKeep() == 0,
         "every analysis is backed up: " + run.value("analysisProblems").toStringList().join(QStringLiteral("; ")).toStdString()
             + run.value("analysisError").toString().toStdString());
}

void lostAnalyses(Check &check, const fs::path &fixture)
{
    // The same tracks in the same places, with grids 17 ms apart. A folder
    // goes by its name, as it has no filesystem of its own.
    const VirtualStick one = rig::makeVirtualStick(fixture, testing::scratchRoot() / "ONE");
    const VirtualStick two = rig::makeVirtualStick(fixture, testing::scratchRoot() / "TWO");
    need(EditSessionRegistry::instance()->libraryIdForPath(pathToQString(one.pioneer()))
             != EditSessionRegistry::instance()->libraryIdForPath(pathToQString(two.pioneer())),
         "the two folders are two sticks to Seabass");
    std::map<std::string, StickTrack> named;
    for (const StickTrack &track : rig::stickTracks()) {
        named.emplace(track.name, track);
        rig::writeFile(two.anlz(track, "DAT"), withGridLater(rig::readFile(two.anlz(track, "DAT")), 17));
        if (track.playerAnalysed) {
            auto database = djinterop::engine::load_database(pathToUtf8(two.engine()));
            const auto row = database.track_by_id(track.engineId);
            auto markers = row->beatgrid();
            for (auto &marker : markers) {
                marker.sample_offset += 0.017 * track.rate;
            }
            row->set_beatgrid(markers);
        }
    }
    const StickState before = stateOf(one);
    const StickState beforeTwo = stateOf(two);
    backUpMetadata(one, QStringLiteral("ONE"));
    backUpMetadata(two, QStringLiteral("TWO"));
    check.none("backup-leaves-the-sticks-alone", [&] {
        Problems out = sameAnalysisFiles(before, stateOf(one));
        add(out, sameAnalysisFiles(beforeTwo, stateOf(two)));
        return out;
    }());

    // ONE loses whole sets, single files and an Engine analysis. B12 gets
    // another grid, which Select All must leave alone.
    const auto lose = [](const VirtualStick &stick, const StickTrack &track, const std::vector<const char *> &extensions) {
        for (const char *extension : extensions) {
            need(fs::remove(stick.anlz(track, extension)), track.name + " had its ." + extension);
        }
    };
    lose(one, named.at("N1"), {"DAT", "EXT", "2EX"});
    lose(one, named.at("B07"), {"DAT", "EXT", "2EX"});
    lose(one, named.at("B08"), {"EXT"});
    lose(one, named.at("N3"), {"DAT"});
    need(testing::sqlExec(pathToUtf8(one.mdb()), "UPDATE PerformanceData SET trackData = NULL, overviewWaveFormData = NULL, "
                                                 "beatData = NULL WHERE trackId = " + std::to_string(named.at("N1").engineId) + ";"),
         "N1's Engine analysis goes");
    const StickTrack &other = named.at("B12");
    StickState expected = before;
    std::string &otherDat = expected.anlz.at(other.anlz + "/ANLZ0000.DAT");
    otherDat = withGridLater(otherDat, 9);
    rig::writeFile(one.anlz(other, "DAT"), otherDat);

    // Restore Metadata with "Beat grids and waveforms", every track ticked.
    const auto restore = [](const VirtualStick &stick, const QString &from) {
        App app(stick);
        MetadataRestoreController page;
        const auto idle = [&] { return !page.busy(); };
        page.scan(app.pioneer);
        need(waitUntil(idle) && page.hasScanned(), "Restore Metadata reads the stick: " + page.errorMessage().toStdString());
        page.setAnalysesChosen(true);
        need(waitUntil(idle) && page.analysesChosen(), "the beat grids are compared: " + page.errorMessage().toStdString());
        if (!from.isEmpty()) {
            const int index = static_cast<int>(page.analysisSticks().indexOf(from));
            need(index > 0, from.toStdString() + " is in the picker: " + page.analysisSticks().join(QStringLiteral(", ")).toStdString());
            page.setAnalysisStickIndex(index);
            need(waitUntil(idle) && page.analysisStickIndex() == index, "the other stick's are compared");
        }
        page.stageAll();
        std::cout << "  " << page.stagedCount() << " tracks ticked, " << page.analysesRefusedCount() << " refused "
                  << page.analysesRefused().join(QStringLiteral("; ")).toStdString() << std::endl;
        // "saved: 4 of 4" counts tracks: these say whether the cues are in it.
        for (const auto &change : app.session->pendingChanges()) {
            std::cout << "  pending " << change->id().toStdString() << std::endl;
        }
        return app.session->pendingCount() > 0 && app.write(false).empty() && app.session->lastSkippedIds().isEmpty();
    };
    if (check.is("restore-saved", restore(one, {}))) {
        const StickState after = stateOf(one);
        // N3 lost its .DAT alone, with pads 1 to 3 and the memory cues as
        // older players read them.
        check.none("own-analyses-and-cues-back",
                   sameAnalysesAndCues(expected, after, named.at("N3").anlz + "/ANLZ0000.DAT"));
        check.none("a-lost-dat-comes-back-with-its-cues", sameCues(expected, after, named.at("N3")));
        check.none("export-pdb-as-before", sameMap(before.deviceRows, after.deviceRows));
        Problems oneLibrary = sameMap(before.oneLibraryRows, after.oneLibraryRows);
        add(oneLibrary, sameRows(before.oneLibrary, after.oneLibrary, {"cue", "sqlite_sequence"}));
        for (const StickTrack &track : rig::stickTracks()) {
            add(oneLibrary, cueTableAsBefore(before, after, track));
        }
        check.none("onelibrary-as-before", oneLibrary);
        Problems pads;
        for (const StickTrack &track : rig::stickTracks()) {
            // Written from the backup, which has rekordbox's whole ms: they
            // stay all the same.
            add(pads, samePads(before, after, track, false));
        }
        check.none("engine-cues-as-before", pads);
        check.none("engine-as-before", sameRows(before.engineRows, after.engineRows));
    }

    // TWO, asked to take ONE's: its lost track gets them, the others keep
    // the grids they have.
    lose(two, named.at("B07"), {"DAT", "EXT", "2EX"});
    StickState wanted = beforeTwo;
    for (const char *extension : {"DAT", "EXT", "2EX"}) {
        const std::string file = named.at("B07").anlz + "/ANLZ0000." + extension;
        wanted.anlz.at(file) = before.anlz.at(file);
    }
    if (check.is("other-sticks-restore-saved", restore(two, QStringLiteral("ONE")))) {
        const StickState after = stateOf(two);
        check.none("other-sticks-analysis-only-where-lost", sameAnalysesAndCues(wanted, after));
        check.none("second-engine-as-before", sameRows(beforeTwo.engineRows, after.engineRows));
    }
}

// ---- A6 ----------------------------------------------------------------------------

// The tempo of every beat as a player shows it, and where the beat is.
struct ShownGrid
{
    std::vector<double> bpm;
    std::vector<double> ms;
};

ShownGrid rekordboxGrid(const std::string &dat)
{
    ShownGrid grid;
    for (const rig::AnlzSection &section : rig::sectionsOf(dat)) {
        if (section.tag == "PQTZ") {
            for (std::size_t at = section.at + rig::getBE(dat, section.at + 4); at < section.at + section.size; at += 8) {
                grid.bpm.push_back(rig::getBE(dat, at + 2, 2) / 100.0);
                grid.ms.push_back(rig::getBE(dat, at + 4));
            }
        }
    }
    return grid;
}

// Engine's markers, with every beat between two of them; its first beats
// are before the track starts.
ShownGrid engineGrid(const VirtualStick &stick, const StickTrack &track)
{
    ShownGrid grid;
    auto database = djinterop::engine::load_database(pathToUtf8(stick.engine()));
    const auto markers = database.track_by_id(track.engineId)->beatgrid();
    for (std::size_t i = 1; i < markers.size(); ++i) {
        const int beats = markers[i].index - markers[i - 1].index;
        const double from = markers[i - 1].sample_offset * 1000.0 / track.rate;
        const double length = (markers[i].sample_offset * 1000.0 / track.rate - from) / beats;
        for (int beat = 0; beat < beats; ++beat) {
            grid.bpm.push_back(60000.0 / length);
            grid.ms.push_back(from + beat * length);
        }
    }
    return grid;
}

double atShare(std::vector<double> values, double share)
{
    need(!values.empty(), "there is something to measure");
    std::sort(values.begin(), values.end());
    return values[static_cast<std::size_t>(share * static_cast<double>(values.size() - 1))];
}

void calmGrids(Check &check, const fs::path &fixture)
{
    const VirtualStick stick = rig::makeVirtualStick(fixture, testing::scratchRoot() / "stick");
    constexpr int Seconds = 180;
    // Played by hand (B07): the tempo swings by 2 percent around 104, every
    // hit up to 12 ms early or late. Two tempos (B12): 120, then 126.
    std::map<std::string, std::vector<double>> clicks;
    std::uint32_t random = 7;
    for (double at = 400.0; at < Seconds * 1000.0 - 600.0;) {
        random = random * 1664525u + 1013904223u;
        clicks["B07"].push_back(at + 12.0 * ((random >> 16) / 32767.5 - 1.0));
        at += 60000.0 / (104.0 * (1.0 + 0.02 * std::sin(2.0 * 3.14159265358979 * at / 23000.0)));
    }
    constexpr double StepMs = 90400.0;
    for (double at = 400.0; at < Seconds * 1000.0 - 600.0; at += 60000.0 / (at < StepMs - 1.0 ? 120.0 : 126.0)) {
        clicks["B12"].push_back(at);
    }
    for (const StickTrack &track : rig::stickTracks()) {
        if (clicks.count(track.name)) {
            rig::writeClickFlac(stick.root / pathFromUtf8(track.path), track.rate, Seconds, track.bpm, 0.0, track.fileBytes,
                                clicks.at(track.name));
        }
    }
    {
        App app(stick);
        const int analysed = app.analyseAgain(QStringLiteral("T73 Folder/T73 New")) + app.analyseAgain(QStringLiteral("T73 Order"));
        check.is("analysed-again", analysed == static_cast<int>(rig::stickTracks().size()));
        if (!check.is("saved", app.write(false).empty())) {
            return;
        }
    }
    Problems straight;
    Problems calm;
    Problems first;
    Problems steps;
    Problems on;
    for (const StickTrack &track : rig::stickTracks()) {
        for (const bool engine : {false, true}) {
            const ShownGrid grid = engine ? engineGrid(stick, track) : rekordboxGrid(rig::readFile(stick.anlz(track, "DAT")));
            const std::string name = track.name + (engine ? " in Engine: " : " in rekordbox: ");
            need(grid.bpm.size() > 60, name + "a grid of over 60 beats");
            std::vector<double> jumps;
            for (std::size_t i = 1; i < grid.bpm.size(); ++i) {
                jumps.push_back(std::abs(grid.bpm[i] - grid.bpm[i - 1]));
            }
            const double half = atShare(jumps, 0.5);
            const double most = atShare(jumps, 0.95);
            const double largest = atShare(jumps, 1.0);
            std::cout << "  " << name << grid.bpm.size() << " beats, the first at " << text(grid.bpm.front())
                      << " BPM; from beat to beat " << text(half) << " at half of them, up to " << text(most) << " at 95 of 100, "
                      << text(largest) << " at most" << std::endl;
            if (!clicks.count(track.name)) {
                if (largest > 0.02 || std::abs(grid.bpm.front() - track.bpm) > 0.05) {
                    straight.push_back(name + "a steady " + text(track.bpm) + " BPM starts at " + text(grid.bpm.front())
                                       + " and jumps by " + text(largest));
                }
                continue;
            }
            const std::vector<double> &played = clicks.at(track.name);
            std::size_t withBeat = 0;
            for (const double click : played) {
                withBeat += std::any_of(grid.ms.begin(), grid.ms.end(), [&](double ms) { return std::abs(ms - click) <= 25.0; });
            }
            if (withBeat * 100 < played.size() * 95) {
                on.push_back(name + std::to_string(withBeat) + " of " + std::to_string(played.size()) + " clicks have a beat within 25 ms");
            }
            if (track.name == "B07") {
                if (half > 0.05 || most > 5.0) {
                    calm.push_back(name + "the tempo jumps by " + text(half) + " BPM at half the beats, " + text(most) + " at 95 of 100");
                }
                // A Denon player takes the track's tempo from here.
                if (engine && std::abs(grid.bpm.front() - 104.0) > 1.0) {
                    first.push_back(name + "starts at " + text(grid.bpm.front()) + " BPM, played at 104");
                }
                continue;
            }
            // A few beats about the step, and after the last clicks, may be
            // at neither: as many as musicanalyze_test allows.
            Problems neither;
            for (std::size_t i = 0; i < grid.ms.size(); ++i) {
                const double tempo = grid.ms[i] < StepMs ? 120.0 : 126.0;
                if (std::abs(grid.bpm[i] - tempo) > 0.4) {
                    neither.push_back(name + text(grid.bpm[i]) + " BPM at " + text(grid.ms[i]) + " ms, played at " + text(tempo));
                }
            }
            if (neither.size() > 12) {
                add(steps, neither);
            }
        }
    }
    check.none("steady-tracks-hold-one-tempo", straight);
    check.none("no-tempo-jumps-from-beat-to-beat", calm);
    check.none("engine-starts-at-the-tracks-tempo", first);
    check.none("a-real-tempo-change-is-followed", steps);
    check.none("beats-on-the-clicks", on);
}

// ---- A7 ----------------------------------------------------------------------------

// `file` with the first entry of `list` ("PCO2 hot") damaged: its magic
// overwritten, or with `length` the length it says.
std::string withDamagedEntry(std::string file, const std::string &list, std::uint32_t length = 0)
{
    for (const rig::CueEntry &cue : rig::cueEntries(file)) {
        if (cue.list == list) {
            if (length) {
                std::string size;
                rig::addBE(size, length);
                file.replace(cue.at + 8, 4, size);
            } else {
                file.replace(cue.at, 4, 4, '\xff');
            }
            return file;
        }
    }
    throw std::runtime_error("no entry in " + list + " to damage");
}

// `ext` as an older rekordbox leaves it: its cues in the PCOB lists only.
std::string withoutModernCues(const std::string &ext)
{
    std::string out = ext.substr(0, rig::getBE(ext, 4));
    for (const rig::AnlzSection &section : rig::sectionsOf(ext)) {
        if (section.tag != "PCO2") {
            out += ext.substr(section.at, section.size);
            continue;
        }
        out += "PCO2";
        rig::addBE(out, 20);
        rig::addBE(out, 20);
        rig::addBE(out, rig::getBE(ext, section.at + 12));
        rig::addBE(out, 0);
    }
    std::string size;
    rig::addBE(size, static_cast<std::uint32_t>(out.size()));
    return out.replace(8, 4, size);
}

// `from` in export.pdb written as `to`, of the same length.
void renameInPdb(const VirtualStick &stick, const std::string &from, const std::string &to)
{
    const fs::path pdb = stick.pioneer() / "rekordbox" / "export.pdb";
    std::string bytes = rig::readFile(pdb);
    std::size_t at = bytes.find(from);
    need(at != std::string::npos && from.size() == to.size(), from + " is in export.pdb");
    for (; at != std::string::npos; at = bytes.find(from, at + 1)) {
        bytes.replace(at, from.size(), to);
    }
    rig::writeFile(pdb, bytes);
}

// Every cue of `was` that is not in `is`, at its place: the damaged one,
// the first of `damagedList`, is not asked about.
Problems lostCues(const std::string &name, const std::string &was, const std::string &is, const std::string &damagedList)
{
    Problems out;
    // A file left alone holds what it held.
    if (was == is) {
        return out;
    }
    std::vector<rig::CueEntry> now;
    try {
        now = rig::cueEntries(is);
    } catch (const std::exception &e) {
        return {name + " cannot be read: " + e.what()};
    }
    bool skipped = false;
    for (const rig::CueEntry &cue : rig::cueEntries(was)) {
        if (!skipped && cue.list == damagedList) {
            skipped = true;
            continue;
        }
        if (std::none_of(now.begin(), now.end(), [&](const rig::CueEntry &other) {
                return padOf(other) == padOf(cue) && placeOf(other) == placeOf(cue);
            })) {
            out.push_back(name + " " + padOf(cue) + " at " + placeOf(cue) + " is lost");
        }
    }
    return out;
}

// `copy`'s title made `track`'s in export.pdb, and the same audio in both.
void makeCopies(const VirtualStick &stick, const StickTrack &track, const StickTrack &copy)
{
    renameInPdb(stick, "T73 B08 Click 116", "T73 B07 Click 114");
    // The same audio in both, with no beat: copies of a steady click
    // cannot be lined up.
    std::vector<double> clicks;
    std::uint32_t random = 3;
    for (double at = 300.0; at < copy.seconds * 1000.0 - 500.0; at += 150.0 + (random >> 16) / 100.0) {
        clicks.push_back(at);
        random = random * 1664525u + 1013904223u;
    }
    for (const StickTrack &one : {track, copy}) {
        rig::writeClickFlac(stick.root / pathFromUtf8(one.path), one.rate, one.seconds, one.bpm, 0.0, one.fileBytes, clicks);
    }
}

// A stick whose Engine has rekordbox's cues, put there by Sync.
VirtualStick syncedStickNamed(const fs::path &fixture, const std::string &name,
                              std::vector<rig::DjCue> (*cuesOn)(const std::vector<std::uint32_t> &) = rig::djCues)
{
    const VirtualStick stick = rig::makeVirtualStick(fixture, testing::scratchRoot() / name, cuesOn);
    App app(stick);
    SyncController sync;
    app.scan(sync);
    sync.setAllIncluded(true);
    need(app.write(false).empty(), "Sync copies rekordbox's cues to Engine");
    need(waitUntil([&] { return !sync.busy(); }), "the scan after the save ends");
    return stick;
}

// The app looks at the analysis files again after a while; here at once.
void lookAgain(const VirtualStick &stick, int unreadTracks)
{
    auto &cache = LibraryCatalogCache::instance();
    cache.invalidateWithOneLibraryMirror("rekordbox", pathToUtf8(stick.pioneer()));
    cache.invalidate("engine", pathToUtf8(stick.engine()));
    const auto rows = cache.tracksFor("rekordbox", pathToUtf8(stick.pioneer()), application::NullProgressReporter::instance());
    need(std::count_if(rows.begin(), rows.end(), [](const domain::Track &row) { return row.cuesDamaged; }) == unreadTracks,
         std::to_string(unreadTracks) + " track(s) with cues that cannot be read");
}

void damagedCueLists(Check &check, const fs::path &fixture)
{
    const StickTrack track = orderTracks().front();
    struct Damage
    {
        std::string name;
        const char *extension;  // of the damaged file; null for Engine's
        std::string list;
        bool oneLibraryOnly = false;
        bool olderListsOnly = false;
        bool gone = false;        // the file, not an entry
        bool engineLoop = false;  // one only Engine has, in a blob that is whole
        bool noLoops = false;     // Engine has none
        std::uint32_t length = 0;  // what the entry says, instead of a broken magic
    };
    const std::vector<Damage> damages{{"ext-pco2", "EXT", "PCO2 hot"},
                                      {"ext-pcob", "EXT", "PCOB hot"},
                                      {"dat-pcob", "DAT", "PCOB hot"},
                                      {"dat-pcob-memory", "DAT", "PCOB memory"},
                                      {"onelibrary-ext-pco2", "EXT", "PCO2 hot", true},
                                      {"dat-pcob-older-export", "DAT", "PCOB hot", false, true},
                                      {"ext-pco2-length", "EXT", "PCO2 hot", false, false, false, false, false, 40},
                                      {"ext-empty", "EXT", ""},
                                      {"ext-gone", "EXT", "", false, false, true},
                                      {"engine-quickcues", nullptr, ""},
                                      {"engine-all", nullptr, "", false, false, false, false, true},
                                      {"engine-quickcues-loop", nullptr, "", false, false, false, true}};
    for (const bool afterExport : {false, true}) {
        for (const Damage &damage : damages) {
            const std::string name = (afterExport ? "after-export:" : "sync:") + damage.name;
            if (afterExport && damage.oneLibraryOnly) {
                continue;  // that page compares export.pdb alone
            }
            // A folder of its own, so a session of its own: what a save
            // left pending stays out of the next case.
            const VirtualStick stick =
                rig::makeVirtualStick(fixture, testing::scratchRoot() / ((afterExport ? "after-" : "sync-") + damage.name));
            if (damage.oneLibraryOnly) {
                // export.pdb's row is another track to Sync.
                renameInPdb(stick, "T73 B07 Click 114", "T73 X07 Click 114");
                renameInPdb(stick, "T73-B07-click", "T73-X07-click");
                renameInPdb(stick, "P01E/00009ECC", "P01F/00009ECC");
            }
            if (damage.olderListsOnly) {
                rig::writeFile(stick.anlz(track, "EXT"), withoutModernCues(rig::readFile(stick.anlz(track, "EXT"))));
            }
            std::map<std::string, std::string> was;
            for (const char *extension : {"DAT", "EXT"}) {
                was[extension] = rig::readFile(stick.anlz(track, extension));
            }
            std::map<std::string, std::string> planted = was;
            if (damage.gone) {
                fs::remove(stick.anlz(track, damage.extension));
            } else if (damage.name == "ext-empty") {
                // What a pulled stick leaves.
                planted["EXT"].clear();
                rig::writeFile(stick.anlz(track, "EXT"), {});
            } else if (damage.extension) {
                planted[damage.extension] = withDamagedEntry(was[damage.extension], damage.list, damage.length);
                rig::writeFile(stick.anlz(track, damage.extension), planted[damage.extension]);
            } else {
                if (damage.noLoops) {
                    djinterop::engine::load_database(pathToUtf8(stick.engine()))
                        .track_by_id(track.engineId)
                        ->set_loops(std::vector<std::optional<djinterop::loop>>(8));
                }
                if (damage.engineLoop) {
                    auto database = djinterop::engine::load_database(pathToUtf8(stick.engine()));
                    auto row = database.track_by_id(track.engineId);
                    auto loops = row->loops();
                    loops.at(5) = djinterop::loop{"Engine", 441000.0, 529200.0, djinterop::pad_color{1, 2, 3, 255}};
                    row->set_loops(loops);
                }
                need(testing::sqlExec(pathToUtf8(stick.mdb()), "UPDATE PerformanceData SET quickCues = substr(quickCues, 1, 30) WHERE trackId = "
                                                                   + std::to_string(track.engineId) + ";"),
                     "Engine's quickCues are damaged");
            }
            Problems lost;
            {
                App app(stick);
                SyncController sync;
                RekordboxExportSyncController update;
                if (afterExport) {
                    update.analyze(QStringLiteral("VIRTUAL"), app.pioneer, app.engine);
                    need(waitUntil([&] { return !update.busy(); }), "the comparison ends");
                    need(update.errorMessage().isEmpty(), "Sync after Rekordbox Export: " + update.errorMessage().toStdString());
                    update.stageSelected();
                } else {
                    app.scan(sync);
                    std::cout << "  " << name << ": " << sync.planCount() << " offered, " << sync.conflictCount() << " conflict(s)" << std::endl;
                    sync.setAllIncluded(true);
                }
                // Left alone, and said by name, unless the modern lists hold
                // what the damaged one does.
                const bool named = (afterExport ? update.introText() : sync.unreadCuesText()).contains(QStringLiteral("T73 B07 Click 114"));
                if (named == (damage.name == "dat-pcob" || damage.name == "dat-pcob-memory")) {
                    lost.push_back(named ? "the page says its cues could not be read" : "the page does not name the track");
                }
                if (app.session->pendingCount() > 0) {
                    const std::string said = app.write(false);
                    if (!said.empty()) {
                        lost.push_back("the save stopped: " + said);
                    }
                    need(waitUntil([&] { return !sync.busy() && !update.busy(); }), "the scan after the save ends");
                }
            }
            for (const char *extension : {"DAT", "EXT"}) {
                if (!fs::exists(stick.anlz(track, extension))) {
                    continue;
                }
                const std::string is = rig::readFile(stick.anlz(track, extension));
                // A file left as it was lost nothing.
                if (is != planted[extension]) {
                    add(lost, lostCues(track.name + " ." + extension, was[extension], is,
                                       damage.extension && std::string(extension) == damage.extension ? damage.list : ""));
                }
            }
            if (!damage.extension) {
                const auto blob = testing::sqlRows(pathToUtf8(stick.mdb()), "SELECT length(quickCues) FROM PerformanceData WHERE trackId = "
                                                                                + std::to_string(track.engineId) + ";");
                std::cout << "  " << name << ": quickCues of 30 bytes, now " << blob.at(0).at(0) << std::endl;
            }
            if (damage.engineLoop) {
                auto database = djinterop::engine::load_database(pathToUtf8(stick.engine()));
                const auto loops = database.track_by_id(track.engineId)->loops();
                if (!loops.at(5)) {
                    lost.push_back(track.name + " Engine's own loop on pad 6 is lost");
                }
            }
            check.none(name, lost);
        }
    }

    // Two copies of one track to Cues on Duplicate Copies: export.pdb's
    // title of B08 made B07's. B08's list is damaged.
    {
        const StickTrack copy = orderTracks().at(1);
        const VirtualStick stick = rig::makeVirtualStick(fixture, testing::scratchRoot() / "copies");
        makeCopies(stick, track, copy);
        const std::string dat = rig::readFile(stick.anlz(copy, "DAT"));
        const std::string ext = rig::readFile(stick.anlz(copy, "EXT"));
        const std::string damaged = withDamagedEntry(ext, "PCO2 hot");
        rig::writeFile(stick.anlz(copy, "EXT"), damaged);
        App app(stick);
        DuplicatesController duplicates;
        duplicates.scan(QStringLiteral("rekordbox"), app.pioneer);
        need(waitUntil([&] { return !duplicates.busy(); }), "the scan for copies ends");
        need(duplicates.errorMessage().isEmpty(), "Cues on Duplicate Copies: " + duplicates.errorMessage().toStdString());
        std::cout << "  duplicate-copies: " << duplicates.plansModel()->planCount() << " group(s)" << std::endl;
        duplicates.applyAllUnambiguous();
        std::cout << "  " << app.session->pendingCount() << " to copy" << std::endl;
        if (app.session->pendingCount() > 0) {
            const std::string said = app.write(false);
            need(said.empty(), "the save: " + said);
        }
        Problems lost;
        const std::string isDat = rig::readFile(stick.anlz(copy, "DAT"));
        const std::string isExt = rig::readFile(stick.anlz(copy, "EXT"));
        add(lost, lostCues("B08 .DAT", dat, isDat, ""));
        if (isExt != damaged) {
            add(lost, lostCues("B08 .EXT", ext, isExt, "PCO2 hot"));
        }
        if (!duplicates.audioComparisonNote().contains(QStringLiteral("could not be read, so it was left"))) {
            lost.push_back("the page does not say so");
        }
        check.none("duplicate-copies", lost);
    }

    // Clean Up Duplicates reads all three libraries and may not remove a
    // copy whose cues one of them could not read: Engine's, B08's here.
    for (const bool damaged : {false, true}) {
        const StickTrack copy = orderTracks().at(1);
        const VirtualStick stick = rig::makeVirtualStick(fixture, testing::scratchRoot() / (damaged ? "cleanup" : "cleanup-whole"));
        makeCopies(stick, track, copy);
        if (damaged) {
            need(testing::sqlExec(pathToUtf8(stick.mdb()), "UPDATE PerformanceData SET quickCues = substr(quickCues, 1, 30) WHERE trackId = "
                                                               + std::to_string(copy.engineId) + ";"),
                 "Engine's quickCues are damaged");
        }
        App app(stick);
        CleanupController cleanup;
        cleanup.scan(QStringLiteral("rekordbox"), app.pioneer);
        need(waitUntil([&] { return !cleanup.busy(); }), "Clean Up's scan ends");
        need(cleanup.errorMessage().isEmpty(), "Clean Up Duplicates: " + cleanup.errorMessage().toStdString());
        const bool named = cleanup.audioComparisonNote().contains(QStringLiteral("The Engine cues of 1 track could not be read"));
        const int groups = cleanup.plansModel()->rowCount();
        std::cout << "  " << groups << " group(s) to clean up" << std::endl;
        if (damaged) {
            check.is("cleanup:engine-quickcues", groups == 0 && named);
        } else {
            need(groups == 1 && !named, "undamaged, the two copies are offered");
        }
    }

    // Metadata Backup and Restore. A stick whose Engine has rekordbox's cues.
    const StickTrack other = orderTracks().at(1);
    const auto syncedStick = [&](const std::string &name) { return syncedStickNamed(fixture, name); };
    const auto damageExt = [](const VirtualStick &stick, const StickTrack &which) {
        rig::writeFile(stick.anlz(which, "EXT"), withDamagedEntry(rig::readFile(stick.anlz(which, "EXT")), "PCO2 hot"));
    };
    const auto enginePads = [&](const VirtualStick &stick) {
        std::vector<std::string> pads;
        const auto row = djinterop::engine::load_database(pathToUtf8(stick.engine())).track_by_id(track.engineId);
        for (const auto &cue : row->hot_cues()) {
            pads.push_back(cue ? cue->label + "@" + std::to_string(std::lround(cue->sample_offset)) : "-");
        }
        for (const auto &loop : row->loops()) {
            pads.push_back(loop ? loop->label + "@" + std::to_string(std::lround(loop->start_sample_offset)) : "-");
        }
        return pads;
    };
    const auto stored = [&](const char *title = "T73 B07 Click 114") {
        std::vector<std::pair<int, long>> cues;
        infrastructure::local::MetadataStore store;
        for (const domain::Track &row : store.readAll()) {
            if (row.title == title) {
                for (const domain::CuePoint &cue : row.cues) {
                    cues.emplace_back(cue.hotCueNumber, std::lround(cue.positionMs));
                }
            }
        }
        return cues;
    };
    // A backup of what there is to add; what the page says of unread cues.
    const auto backUpAgain = [&](const VirtualStick &stick) {
        MetadataBackupController backup;
        const QString pioneer = pathToQString(stick.pioneer());
        need(backup.selectStick(pioneer, EditSessionRegistry::instance()->libraryIdForPath(pioneer), QStringLiteral("ONE")), "the backup reads the stick");
        need(waitUntil([&] { return !backup.busy(); }), "its scan ends");
        const QString note = backup.property("unreadCuesNote").toString();
        std::cout << "  " << note.toStdString() << std::endl;
        backup.stageAllForAdd();
        if (backup.dirty()) {
            backup.save();
            need(waitUntil([&] { return !backup.busy() && backup.hasResult(); }), "it ends");
        }
        return note;
    };
    // The very first backup. B07's list in rekordbox is damaged: not
    // Engine's cues alone. B08's in Engine: all of rekordbox's.
    {
        const VirtualStick stick = syncedStick("first-backup");
        const auto wanted = rig::cueEntries(rig::readFile(stick.anlz(other, "EXT")));
        damageExt(stick, track);
        need(testing::sqlExec(pathToUtf8(stick.mdb()), "UPDATE PerformanceData SET quickCues = substr(quickCues, 1, 30) WHERE trackId = "
                                                           + std::to_string(other.engineId) + ";"),
             "Engine's quickCues are damaged");
        lookAgain(stick, 1);
        const QString note = backUpAgain(stick);
        const auto ofOther = stored("T73 B08 Click 116");
        std::cout << "  first backup: " << stored().size() << " cues of B07, " << ofOther.size() << " of B08" << std::endl;
        // Engine keeps its loops apart from its cues, so its copy of
        // rekordbox's memory loop can be read and is stored beside it.
        Problems wrong;
        const auto at = [](const rig::CueEntry &cue, long ms) { return std::labs(static_cast<long>(cue.timeMs) - ms) <= 1; };
        for (const rig::CueEntry &cue : wanted) {
            if (cue.list.rfind("PCO2", 0) == 0 && std::none_of(ofOther.begin(), ofOther.end(), [&](const auto &kept) {
                    return kept.first == static_cast<int>(cue.pad) && at(cue, kept.second);
                })) {
                wrong.push_back("B08 " + padOf(cue) + " at " + placeOf(cue) + " is not in the backup");
            }
        }
        for (const auto &[pad, ms] : ofOther) {
            const bool known = std::any_of(wanted.begin(), wanted.end(), [&, ms = ms](const rig::CueEntry &cue) { return at(cue, ms); });
            const bool same = std::any_of(wanted.begin(), wanted.end(), [&, ms = ms, pad = pad](const rig::CueEntry &cue) {
                return at(cue, ms) && static_cast<int>(cue.pad) == pad;
            });
            if (!same) {
                std::cout << "  Engine's: pad " << pad << " at " << ms << std::endl;
            }
            if (!known) {
                wrong.push_back("B08 has a cue at " + std::to_string(ms) + " that rekordbox has not");
            }
        }
        if (wanted.empty() || note.contains(QStringLiteral("B08"))) {
            wrong.push_back("B08 is named as not backed up");
        }
        check.is("first-backup:ext-pco2", stored().empty() && note.contains(QStringLiteral("not in the backup yet: T73 B07")));
        check.none("first-backup:engine-quickcues", wrong);
    }
    const VirtualStick stick = syncedStick("backup");
    const std::map<std::string, std::string> whole{{"DAT", rig::readFile(stick.anlz(track, "DAT"))},
                                                   {"EXT", rig::readFile(stick.anlz(track, "EXT"))}};

    lookAgain(stick, 0);
    need(backUpAgain(stick).isEmpty(), "undamaged, no track is named");
    const auto good = stored();

    // Select All leaves a track whose unread cue list the backup's cues would
    // replace, and says so (#446). There is one, ticked by hand here.
    const auto tickAll = [](MetadataRestoreController &page, Problems &wrong) {
        QStringList said;
        const auto listening = QObject::connect(&page, &MetadataRestoreController::actionFeedback, &page,
                                                [&said](const QString &message, bool) { said << message; });
        page.stageAll();
        QObject::disconnect(listening);
        const auto *model = page.proposals();
        std::vector<int> unread;
        for (int index = 0; index < model->totalCount(); ++index) {
            if (model->proposals()[static_cast<std::size_t>(index)].replacesUnreadCues(false)) {
                unread.push_back(index);
            }
        }
        if (unread.size() != 1 || model->isMetadataStaged(unread.front()) || page.stagedCount() != 0 || said.size() != 1
            || !said.front().startsWith(QStringLiteral("1 track was left as it is"))) {
            wrong.push_back("Select All does not leave the one track with an unread cue list: "
                            + said.join(QStringLiteral(" | ")).toStdString());
        }
        for (const int index : unread) {
            page.stage(model->rowOfSourceIndex(index));
        }
    };

    enum class EngineHas { AsSynced, OneMoreLoop, OneNewCue };
    bool backupKept = !good.empty();
    for (const auto &[name, engineHas] : std::map<std::string, EngineHas>{{"as-synced", EngineHas::AsSynced},
                                                                          {"one-more-loop", EngineHas::OneMoreLoop},
                                                                          {"one-new-cue", EngineHas::OneNewCue}}) {
        const VirtualStick stick = syncedStick("restore-" + name);
        if (engineHas != EngineHas::AsSynced) {
            auto database = djinterop::engine::load_database(pathToUtf8(stick.engine()));
            auto row = database.track_by_id(track.engineId);
            auto loops = row->loops();
            auto cues = row->hot_cues();
            if (engineHas == EngineHas::OneNewCue) {
                for (std::size_t pad = 0; pad < 8; ++pad) {
                    loops.at(pad).reset();
                    cues.at(pad).reset();
                }
                cues.at(6) = djinterop::hot_cue{"New", 661500.0, djinterop::pad_color{1, 2, 3, 255}};
            } else {
                std::size_t pad = 0;
                while (pad < 8 && (loops.at(pad) || cues.at(pad))) {
                    ++pad;
                }
                need(pad < 8, "Engine has a free pad");
                loops.at(pad) = djinterop::loop{"Engine", 441000.0, 529200.0, djinterop::pad_color{1, 2, 3, 255}};
            }
            row->set_hot_cues(cues);
            row->set_loops(loops);
        }
        damageExt(stick, track);
        lookAgain(stick, 1);
        const bool named = backUpAgain(stick).contains(QStringLiteral("B07"));
        std::cout << "  " << name << ": " << good.size() << " cues kept, then " << stored().size() << std::endl;
        backupKept = backupKept && named && stored() == good;

        // rekordbox gets its own back, and Engine's stay.
        const auto padsBefore = enginePads(stick);
        Problems lost;
        {
            App app(stick);
            MetadataRestoreController page;
            page.scan(app.pioneer);
            need(waitUntil([&] { return !page.busy(); }) && page.hasScanned(), "Restore Metadata reads the stick: " + page.errorMessage().toStdString());
            tickAll(page, lost);
            for (const auto &proposal : page.proposals()->proposals()) {
                std::cout << "  " << restoreSummaryFor(proposal, 1, false).toStdString() << std::endl;
            }
            if (page.stagedCount() != 1 || !app.write(false).empty() || !app.session->lastSkippedIds().isEmpty()) {
                lost.push_back("B07 is not restored");
            }
            if (app.session->lastSummary().value("total").toInt() != 1) {
                lost.push_back("more than rekordbox's side of B07 is written");
            }
        }
        add(lost, lostCues("B07 .EXT", whole.at("EXT"), rig::readFile(stick.anlz(track, "EXT")), ""));
        add(lost, lostCues("B07 .DAT", whole.at("DAT"), rig::readFile(stick.anlz(track, "DAT")), ""));
        if (withDamagedEntry(whole.at("EXT"), "PCO2 hot") == rig::readFile(stick.anlz(track, "EXT"))) {
            lost.push_back("B07 .EXT is still damaged");
        }
        if (enginePads(stick) != padsBefore) {
            lost.push_back("B07 Engine's own cues are not as they were");
        }
        check.none("restore:engine-" + name, lost);
    }
    check.is("metadata-backup", backupKept);

    // A .DAT cut short, which no writer takes: that track is left alone and
    // named, and B08 gets its cues back.
    {
        const VirtualStick stick = syncedStick("restore-dat-short");
        const std::string ext = rig::readFile(stick.anlz(other, "EXT"));
        const std::string cut = whole.at("DAT").substr(0, whole.at("DAT").size() - 5);
        rig::writeFile(stick.anlz(track, "DAT"), cut);
        damageExt(stick, other);
        lookAgain(stick, 2);
        App app(stick);
        MetadataRestoreController page;
        page.scan(app.pioneer);
        need(waitUntil([&] { return !page.busy(); }) && page.hasScanned(), "Restore Metadata reads the stick: " + page.errorMessage().toStdString());
        Problems lost;
        tickAll(page, lost);
        bool named = false;
        for (const auto &proposal : page.proposals()->proposals()) {
            const QString text = restoreSummaryFor(proposal, 1, false);
            std::cout << "  " << text.toStdString() << std::endl;
            named = named || (proposal.stickTrack.title == "T73 B07 Click 114" && text.contains(QStringLiteral("is damaged")));
        }
        if (!named) {
            lost.push_back("the page does not say so of B07");
        }
        if (const std::string said = app.write(false); !said.empty()) {
            lost.push_back("the save: " + said);
        }
        if (rig::readFile(stick.anlz(track, "DAT")) != cut || rig::readFile(stick.anlz(track, "EXT")) != whole.at("EXT")) {
            lost.push_back("B07 is not left alone");
        }
        add(lost, lostCues("B08 .EXT", ext, rig::readFile(stick.anlz(other, "EXT")), ""));
        check.none("restore:dat-cut-short", lost);
    }

    // The .EXT gone or of 0 bytes, and a new cue in Engine: that one stays,
    // and with the beat grids chosen rekordbox's cues come back (#274).
    for (const bool empty : {false, true}) {
        const std::string name = empty ? "restore:ext-empty" : "restore:ext-gone";
        const VirtualStick stick = syncedStick(empty ? "restore-ext-empty" : "restore-ext-gone");
        backUpMetadata(stick, QStringLiteral("ONE"));
        {
            auto database = djinterop::engine::load_database(pathToUtf8(stick.engine()));
            auto row = database.track_by_id(track.engineId);
            std::vector<std::optional<djinterop::hot_cue>> cues(8);
            cues.at(6) = djinterop::hot_cue{"New", 661500.0, djinterop::pad_color{1, 2, 3, 255}};
            row->set_hot_cues(cues);
            row->set_loops(std::vector<std::optional<djinterop::loop>>(8));
        }
        const std::string ext = rig::readFile(stick.anlz(track, "EXT"));
        const std::string dat = rig::readFile(stick.anlz(track, "DAT"));
        if (empty) {
            rig::writeFile(stick.anlz(track, "EXT"), {});
        } else {
            fs::remove(stick.anlz(track, "EXT"));
        }
        lookAgain(stick, 0);
        const auto padsBefore = enginePads(stick);
        Problems lost;
        for (const bool withGrids : {false, true}) {
            App app(stick);
            MetadataRestoreController page;
            page.scan(app.pioneer);
            need(waitUntil([&] { return !page.busy(); }) && page.hasScanned(), "Restore Metadata reads the stick: " + page.errorMessage().toStdString());
            if (withGrids) {
                page.setAnalysesChosen(true);
                need(waitUntil([&] { return !page.busy(); }) && page.analysesChosen(), "the beat grids are compared: " + page.errorMessage().toStdString());
            }
            page.stageAll();
            for (const auto &proposal : page.proposals()->proposals()) {
                std::cout << "  " << restoreSummaryFor(proposal, 1, withGrids).toStdString() << std::endl;
            }
            if (app.session->pendingCount() > 0) {
                if (const std::string said = app.write(false); !said.empty()) {
                    lost.push_back("the save: " + said);
                }
            } else if (withGrids) {
                lost.push_back("nothing is offered with the beat grids");
            }
            if (enginePads(stick) != padsBefore) {
                lost.push_back(std::string("B07 Engine's new cue is replaced, ") + (withGrids ? "with" : "without") + " the beat grids");
            }
        }
        if (!fs::exists(stick.anlz(track, "EXT")) || rig::readFile(stick.anlz(track, "EXT")).empty()) {
            lost.push_back("B07 .EXT is not back");
        } else {
            add(lost, lostCues("B07 .EXT", ext, rig::readFile(stick.anlz(track, "EXT")), ""));
            add(lost, lostCues("B07 .DAT", dat, rig::readFile(stick.anlz(track, "DAT")), ""));
        }
        check.none(name, lost);
    }
}

// ---- A8 ----------------------------------------------------------------------------

constexpr std::uint32_t EarlyPad = 4;  // the first one djCues() leaves free

std::vector<rig::DjCue> cuesWithAnEarlyOne(const std::vector<std::uint32_t> &beats)
{
    auto cues = rig::djCues(beats);
    cues.push_back({EarlyPad, 173.0, 0, 0, u"Los ü", "Los \xc3\xbc", 0, 42, 0x305AFF});
    return cues;
}

void earlyCuesStay(Check &check, const fs::path &fixture)
{
    const VirtualStick stick = rig::makeVirtualStick(fixture, testing::scratchRoot() / "stick", cuesWithAnEarlyOne);
    constexpr std::uint32_t OnlyInEngine = 7;
    const StickTrack extra = orderTracks().front();
    auto cues = cuesWithAnEarlyOne(rig::beatsOf(rig::readFile(stick.anlz(extra, "DAT"))));
    cues.push_back({OnlyInEngine, 20000.0, 0, 0, u"", "", 0, 42, 0x305AFF});
    rig::setEnginePads(stick, extra, cues);
    const StickState before = stateOf(stick);

    App app(stick);
    SyncController sync;
    app.scan(sync);
    check.is("offered-without-a-question", sync.conflictCount() == 0 && sync.planCount() > 0);
    // One track has cues to give in both directions: rekordbox's memory
    // loop goes to Engine first, Engine's pad to rekordbox with the next sync.
    bool saved = true;
    for (int syncs = 0; syncs < 2 && saved && sync.planCount() > 0; ++syncs) {
        sync.setAllIncluded(true);
        saved = app.session->pendingCount() > 0 && app.write(false).empty();
        need(waitUntil([&] { return !sync.busy(); }), "the scan after the save ends");
        app.scan(sync);
    }
    if (!check.is("saved", saved)) {
        return;
    }
    check.is("nothing-left-to-sync", sync.planCount() == 0 && sync.conflictCount() == 0);

    const StickState after = stateOf(stick);
    const auto early = [](const StickState &state, const StickTrack &track) {
        std::vector<std::string> out;
        for (const char *extension : {"DAT", "EXT"}) {
            for (const rig::CueEntry &cue : rig::cueEntries(anlzOf(state, track, extension))) {
                if (cue.pad == EarlyPad) {
                    out.push_back(cue.list + " " + placeOf(cue) + " " + hex(cue.dressed));
                }
            }
        }
        return out;
    };
    const auto tableRow = [](const StickState &state, const StickTrack &track) {
        std::vector<std::vector<std::string>> out;
        for (const auto &row : state.cueTable) {
            if (row[0] == "/" + track.path && row[1] == std::to_string(EarlyPad)) {
                out.push_back(row);
            }
        }
        return out;
    };
    Problems rekordbox;
    Problems table;
    Problems engine;
    Problems written;
    for (const StickTrack &track : rig::stickTracks()) {
        if (early(before, track).empty() || early(before, track) != early(after, track)) {
            rekordbox.push_back(track.name + " pad 4 is not as it was in the analysis files");
        }
        if (track.twoEx && (tableRow(before, track).size() != 1 || tableRow(before, track) != tableRow(after, track))) {
            table.push_back(track.name + " pad 4 is not as it was in the cue table");
        }
        const auto &was = before.pads.at(track.name);
        const auto &is = after.pads.at(track.name);
        const std::string pad = "pad " + std::to_string(EarlyPad);
        if (!is.count(pad) || is.at(pad).said != was.at(pad).said || std::abs(is.at(pad).start - was.at(pad).start) > 0.001) {
            engine.push_back(track.name + " pad 4 is not as it was in Engine");
        }
        if (track.name != extra.name && is.size() <= was.size()) {
            written.push_back(track.name + " got no cue in Engine");
        }
    }
    const auto onRekordbox = rig::cueEntries(anlzOf(after, extra, "EXT"));
    if (std::none_of(onRekordbox.begin(), onRekordbox.end(), [](const rig::CueEntry &cue) { return cue.pad == OnlyInEngine; })) {
        written.push_back(extra.name + " did not get Engine's pad 7 in rekordbox");
    }
    check.none("both-libraries-were-written", written);
    check.none("early-cue-as-before-in-rekordbox", rekordbox);
    check.none("early-cue-as-before-in-onelibrary", table);
    check.none("early-cue-as-before-in-engine", engine);
}

// ---- A9 ----------------------------------------------------------------------------

void cueOneLibraryLacks(Check &check, const fs::path &fixture)
{
    const VirtualStick stick = rig::makeVirtualStick(fixture, testing::scratchRoot() / "stick");
    // Restore brings Engine's cues back only where the player's analysis
    // was kept, so the two cases with a Restore are player-analysed tracks.
    std::vector<StickTrack> player;
    std::vector<StickTrack> others;
    for (const StickTrack &track : rig::stickTracks()) {
        need(track.cuesMoveMs > 0.0, track.name + "'s cues move");
        (track.playerAnalysed ? player : others).push_back(track);
    }
    need(player.size() == 2 && others.size() == 3, "two tracks a player analysed, three it did not");
    const auto beatsIn = [&](const StickTrack &track) { return rig::beatsOf(rig::readFile(stick.anlz(track, "DAT"))); };
    const auto cuesOf = [&](const StickTrack &track) { return rig::djCues(beatsIn(track)); };
    const auto without = [](std::vector<rig::DjCue> cues, std::uint32_t pad) {
        std::erase_if(cues, [&](const rig::DjCue &cue) { return cue.pad == pad; });
        return cues;
    };
    const auto withPad6 = [&](const StickTrack &track) {
        std::vector<rig::DjCue> cues = cuesOf(track);
        rig::DjCue more = cues.front();
        more.pad = 6;
        more.ms = beatsIn(track).at(72);
        more.nameUtf8 = "Nur Engine \xc3\xb6";
        more.rgb = 0x24FF8C;
        cues.push_back(more);
        return cues;
    };
    const StickTrack &lacks = player[0];
    const StickTrack &own = player[1];
    const StickTrack &moved = others[0];
    const StickTrack &deleted = others[1];
    const StickTrack &added = others[2];
    rig::setEnginePads(stick, lacks, without(cuesOf(lacks), 1));
    // Engine's own: pad 6, pad 3 twelve beats after rekordbox's, and pad 8
    // off the beat at another place than rekordbox's.
    const std::vector<std::uint32_t> ownBeats = beatsIn(own);
    rig::setEnginePads(stick, own, withPad6(own), {{3, double(ownBeats.at(36)) - ownBeats.at(24)}, {rig::OffBeatPad, 40.0}});
    const StickState first = stateOf(stick);

    App app(stick);
    const int analysed = app.analyseAgain(QStringLiteral("T73 Folder/T73 New")) + app.analyseAgain(QStringLiteral("T73 Order"));
    check.is("analysed-again", analysed == static_cast<int>(rig::stickTracks().size()));
    int only = 0;
    int stay = 0;
    for (const QVariant &track : app.importer.cueReview()) {
        for (const QVariant &row : track.toMap().value("rows").toList()) {
            only += row.toMap().value("label").toString().contains(QStringLiteral("only in Engine")) ? 1 : 0;
        }
        const QStringList stays = track.toMap().value("engineStays").toStringList();
        stay += static_cast<int>(stays.size());
        std::cout << "  " << track.toMap().value("title").toString().toStdString() << ": stays "
                  << stays.join(QStringLiteral("; ")).toStdString() << std::endl;
    }
    std::cout << "  only in Engine: " << only << " move, " << stay << " stay" << std::endl;
    check.is("review-names-what-only-engine-has", only == 2 && stay == 1);
    // On a player, between the review and the save.
    rig::setEnginePads(stick, moved, cuesOf(moved), {{1, 1000.0}});
    rig::setEnginePads(stick, deleted, without(cuesOf(deleted), 1));
    rig::setEnginePads(stick, added, withPad6(added));
    const StickState before = stateOf(stick);
    if (!check.is("saved", app.write(false).empty())) {
        return;
    }
    const StickState after = stateOf(stick);
    const auto follows = [&](const StickTrack &track) {
        Problems out = movedWithTheGrid(before, after, track);
        add(out, samePads(before, after, track, true));
        return out;
    };
    const auto stays = [&](const StickTrack &track) {
        Problems out = sameCues(before, after, track);
        add(out, samePads(before, after, track, false));
        return out;
    };
    check.none("cue-engine-lacks:the-others-follow", follows(lacks));
    check.none("cues-only-engine-has:each-follows-its-own-beat", follows(own));
    check.none("moved-in-engine-since-the-review:nothing-moves", stays(moved));
    check.none("deleted-in-engine-since-the-review:nothing-moves", stays(deleted));
    check.none("added-in-engine-since-the-review:nothing-moves", stays(added));

    int restored = app.restoreOriginal(QStringLiteral("T73 Folder/T73 New"));
    restored += app.restoreOriginal(QStringLiteral("T73 Order"));
    check.is("restore-staged", restored == static_cast<int>(rig::stickTracks().size()));
    if (!check.is("restore-saved", app.write(false).empty())) {
        return;
    }
    const StickState back = stateOf(stick);
    // Without the seek data of the cues that moved, as in A1.
    StickState expected = first;
    Problems cues;
    for (const StickTrack &track : player) {
        std::string &ext = expected.anlz.at(track.anlz + "/ANLZ0000.EXT");
        ext = rig::withoutSeekData(ext, [&](const rig::CueEntry &cue) { return movesBy(track, cue.pad) > 0.0; });
        add(cues, sameCues(expected, back, track));
        add(cues, samePads(first, back, track, false));
    }
    check.none("restore-brings-every-cue-back", cues);
}

// Engine's cues that cannot be read (#263), one track's quickCues and one's
// loops cut in half after the review: the save ends, and nothing is written
// over them. Analysed again with the damage there, they are left out.
void damagedEngineCues(Check &check, const fs::path &fixture)
{
    const VirtualStick stick = rig::makeVirtualStick(fixture, testing::scratchRoot() / "damaged");
    std::vector<StickTrack> damaged;
    for (const StickTrack &track : rig::stickTracks()) {
        if (track.playerAnalysed) {
            damaged.push_back(track);
        }
    }
    need(damaged.size() == 2, "two tracks a player analysed");
    App app(stick);
    app.analyseAgain(QStringLiteral("T73 Folder/T73 New"));
    const std::string mdb = pathToUtf8(stick.mdb());
    const char *const columns[] = {"quickCues", "loops"};
    for (std::size_t i = 0; i < damaged.size(); ++i) {
        const std::string column = columns[i];
        need(testing::sqlExec(mdb, "UPDATE PerformanceData SET " + column + " = substr(" + column + ", 1, length(" + column
                                       + ") / 2) WHERE trackId = " + std::to_string(damaged[i].engineId) + ";"),
             column + " cut in half");
    }
    const auto blobs = [&](const StickTrack &track, const std::string &what) {
        const auto rows = testing::sqlRows(mdb, "SELECT " + what + " FROM PerformanceData WHERE trackId = "
                                                    + std::to_string(track.engineId) + ";");
        need(rows.size() == 1, track.name + " has its row");
        return rows.front();
    };
    const std::string cueBlobs = "hex(quickCues), hex(loops)";
    const StickState before = stateOf(stick);
    std::vector<std::vector<std::string>> cuesBefore;
    std::vector<std::vector<std::string>> gridBefore;
    for (const StickTrack &track : damaged) {
        cuesBefore.push_back(blobs(track, cueBlobs));
        gridBefore.push_back(blobs(track, "hex(beatData)"));
    }

    const bool saved = app.write(false).empty();
    const std::string notes = app.session->lastSummary().value("notes").toString().toStdString();
    std::cout << "  notes: " << notes << std::endl;
    check.is("engine-cues-damaged:saved", saved);
    check.is("engine-cues-damaged:the-save-says-so",
             notes.find("The cue points of 2 tracks analysed again were left where they are") != std::string::npos);
    const StickState after = stateOf(stick);
    Problems cues;
    Problems grids;
    const auto compareBlobs = [&](Problems &out) {
        for (std::size_t i = 0; i < damaged.size(); ++i) {
            if (blobs(damaged[i], cueBlobs) != cuesBefore[i]) {
                out.push_back(damaged[i].name + ": quickCues or loops were written");
            }
        }
    };
    compareBlobs(cues);
    for (std::size_t i = 0; i < damaged.size(); ++i) {
        add(cues, sameCues(before, after, damaged[i]));
        if (rig::beatsOf(anlzOf(before, damaged[i], "DAT")) == rig::beatsOf(anlzOf(after, damaged[i], "DAT"))) {
            grids.push_back(damaged[i].name + ": rekordbox's grid is the old one");
        }
        if (blobs(damaged[i], "hex(beatData)") == gridBefore[i]) {
            grids.push_back(damaged[i].name + ": Engine's grid is the old one");
        }
    }
    check.none("engine-cues-damaged:no-cue-moves", cues);
    check.none("engine-cues-damaged:the-grids-are-written", grids);

    // Restore original analysis cannot compare the grid going back with cue
    // points it cannot read (#453): the dialog asks, the save leaves both
    // tracks as they are and names each, and "Restore the beat grid anyway"
    // puts the grids back.
    const StickState beforeRestore = stateOf(stick);
    const int restored = app.restoreOriginal(QStringLiteral("T73 Folder/T73 New"));
    const auto asked = [&] {
        QStringList ids;
        for (const QVariant &row : app.restorer.gridOverCuesReview()) {
            const QVariantMap track = row.toMap();
            if (track.value("offBeat").toInt() == 0 && !track.value("anyway").toBool()) {
                ids << track.value("changeId").toString();
            }
        }
        return ids;
    };
    check.is("engine-cues-damaged:restore-asks",
             restored == static_cast<int>(damaged.size())
                 && app.restorer.lastRestore().value("gridOverCuesTracks").toInt() == static_cast<int>(damaged.size())
                 && asked().size() == static_cast<int>(damaged.size()));
    const std::string said = app.write(false);
    const QVariantMap summary = app.session->lastSummary();
    check.is("engine-cues-damaged:restore-saves-none",
             said == "nothing was written" && summary.value("written").toInt() == 0
                 && summary.value("skipped").toInt() == static_cast<int>(damaged.size()));
    const QStringList lines = summary.value("notes").toString().split(QLatin1Char('\n'));
    Problems unsaid;
    for (const StickTrack &track : damaged) {
        const auto rows = testing::sqlRows(mdb, "SELECT title || ', ' || artist FROM Track WHERE id = "
                                                    + std::to_string(track.engineId) + ";");
        need(rows.size() == 1 && rows.front().size() == 1, track.name + " has its title");
        const QString start =
            QStringLiteral("\"%1\" kept the analysis it has: ").arg(QString::fromStdString(rows.front().front()));
        const bool named = std::any_of(lines.begin(), lines.end(), [&](const QString &line) {
            return line.startsWith(start)
                && line.contains(QStringLiteral("could not be compared with the cue points on the track"))
                && line.contains(QStringLiteral("tick \"Restore the beat grid anyway\""));
        });
        if (!named) {
            unsaid.push_back(track.name + ": no note \"" + start.toStdString()
                             + "... could not be compared with the cue points\"");
        }
    }
    check.none("engine-cues-damaged:restore-says-why", unsaid);
    {
        const StickState now = stateOf(stick);
        Problems touched = sameAnalysisFiles(beforeRestore, now);
        if (now.pdb != beforeRestore.pdb) {
            touched.push_back("export.pdb differs");
        }
        add(touched, sameRows(beforeRestore.oneLibrary, now.oneLibrary));
        add(touched, sameRows(beforeRestore.engine, now.engine));
        check.none("engine-cues-damaged:restore-leaves-the-stick", touched);
    }

    const int restagedAnyway = app.restoreOriginal(QStringLiteral("T73 Folder/T73 New"));
    const QStringList ids = asked();
    for (const QString &id : ids) {
        need(app.restorer.setRestoreGridAnyway(id, true), "the anyway tick is taken");
    }
    const int two = static_cast<int>(damaged.size());
    const bool anyway = restagedAnyway == two && ids.size() == two && app.write(false).empty()
        && app.session->lastSummary().value("written").toInt() == two;
    check.is("engine-cues-damaged:restore-anyway-saved", anyway);
    Problems last;
    compareBlobs(last);
    const StickState end = stateOf(stick);
    Problems gridsBack;
    for (std::size_t i = 0; i < damaged.size(); ++i) {
        add(last, sameCues(before, end, damaged[i]));
        if (rig::beatsOf(anlzOf(before, damaged[i], "DAT")) != rig::beatsOf(anlzOf(end, damaged[i], "DAT"))) {
            gridsBack.push_back(damaged[i].name + ": rekordbox's grid is not the original");
        }
        if (blobs(damaged[i], "hex(beatData)") != gridBefore[i]) {
            gridsBack.push_back(damaged[i].name + ": Engine's grid is not the original");
        }
    }
    check.none("engine-cues-damaged:restore-anyway-puts-the-grids-back", gridsBack);
    check.none("engine-cues-damaged:restore-leaves-them", last);

    app.analyseAgain(QStringLiteral("T73 Folder/T73 New"));
    // Not only pendingCount() == 0: a prepare that failed passes that too.
    // Each damaged track is left out, named, with the cue reason (#288).
    const QVariantMap again = app.importer.lastReanalysis();
    QStringList left;
    for (const QVariant &line : again.value("leftAloneTracks").toList()) {
        left << line.toMap().value("name").toString() + QStringLiteral(": ") + line.toMap().value("why").toString();
    }
    left.sort();
    for (const QString &line : std::as_const(left)) {
        std::cout << "  left out: " << line.toStdString() << std::endl;
    }
    QStringList expected;
    for (const StickTrack &track : damaged) {
        // A damaged Engine row: Seabass has no way to bring those back, so
        // the reason names no hint (unread_cues_text.hpp).
        expected << QString::fromStdString(pathToUtf8(fs::path(track.path).filename()))
                        + QStringLiteral(": its cue points could not be read.");
    }
    expected.sort();
    check.is("engine-cues-damaged:analysing-again-leaves-them-out",
             app.session->pendingCount() == 0 && again.value("analysed").toInt() == 0
                 && left.filter(QStringLiteral("its cue points could not be read")) == expected);
}

// ---- A10 ---------------------------------------------------------------------------

// A PCO2 entry's name, colour id and RGB, as its bytes have them. Not the
// palette code before the RGB, which only rekordbox knows. An RGB of zeros
// and an entry that ends before it are both a cue without a colour.
std::string wordsOf(const rig::CueEntry &cue)
{
    const std::string &raw = cue.bytes;
    const std::size_t name = rig::getBE(raw, 40);
    const std::size_t colour = 44 + name + 1;
    const std::string rgb = raw.size() >= colour + 3 ? raw.substr(colour, 3) : std::string();
    return "name " + hex(raw.substr(44, name)) + " colour id " + hex(raw.substr(28, 1)) + " RGB "
        + (rgb.find_first_not_of('\0') == std::string::npos ? std::string("none") : hex(rgb));
}

std::vector<rig::CueEntry> modernCues(const VirtualStick &stick, const StickTrack &track)
{
    auto cues = rig::cueEntries(rig::readFile(stick.anlz(track, "EXT")));
    std::erase_if(cues, [](const rig::CueEntry &cue) { return cue.list.rfind("PCO2", 0) != 0; });
    return cues;
}

void setRekordboxCues(const VirtualStick &stick, const StickTrack &track, const std::vector<rig::DjCue> &cues)
{
    for (const bool ext : {false, true}) {
        const fs::path file = stick.anlz(track, ext ? "EXT" : "DAT");
        rig::writeFile(file, rig::withCues(rig::readFile(file), cues, ext));
    }
}

// One of Engine's cues, loops or main cue: what it is (kind, pad, label,
// colour) and where, unrounded.
struct EngineCue
{
    std::string what;
    double fromMs = 0.0;
    double toMs = 0.0;

    std::string text() const
    {
        return what + " " + std::to_string(std::lround(fromMs)) + "-" + std::to_string(std::lround(toMs)) + " ms";
    }
};

// Engine's cues, loops and main cue of a track.
std::vector<EngineCue> engineCues(const VirtualStick &stick, const StickTrack &track)
{
    const auto row = djinterop::engine::load_database(pathToUtf8(stick.engine())).track_by_id(track.engineId);
    std::vector<EngineCue> out;
    const auto add = [&](const std::string &kind, std::size_t pad, const std::string &label, double from, double to,
                         const djinterop::pad_color &colour) {
        out.push_back({kind + " " + std::to_string(pad + 1) + " \"" + label + "\", " + std::to_string(colour.r) + "/"
                           + std::to_string(colour.g) + "/" + std::to_string(colour.b),
                       from / 44.1, to / 44.1});
    };
    const auto cues = row->hot_cues();
    const auto loops = row->loops();
    for (std::size_t pad = 0; pad < cues.size(); ++pad) {
        if (cues[pad]) {
            add("pad", pad, cues[pad]->label, cues[pad]->sample_offset, 0, cues[pad]->color);
        }
    }
    for (std::size_t pad = 0; pad < loops.size(); ++pad) {
        if (loops[pad]) {
            add("loop", pad, loops[pad]->label, loops[pad]->start_sample_offset, loops[pad]->end_sample_offset, loops[pad]->color);
        }
    }
    out.push_back({"main cue", row->main_cue().value_or(0.0) / 44.1, 0.0});
    return out;
}

// The one place the rig allows a difference. A cue that rekordbox has too
// comes back at rekordbox's position, which it keeps in whole milliseconds,
// not at Engine's sample position. rekordbox cuts the rest off, so that is
// up to just under 1 ms. Everything else stays exact.
constexpr double EngineCueSlackMs = 1.0;

bool sameEngineCue(const EngineCue &a, const EngineCue &b)
{
    return a.what == b.what && std::abs(a.fromMs - b.fromMs) <= EngineCueSlackMs && std::abs(a.toMs - b.toMs) <= EngineCueSlackMs;
}

// What `have` lacks of `wanted`, one for one: each cue there is used once.
std::vector<std::string> engineCuesMissing(const std::vector<EngineCue> &wanted, std::vector<EngineCue> have)
{
    std::vector<std::string> out;
    for (const EngineCue &cue : wanted) {
        const auto it = std::find_if(have.begin(), have.end(), [&](const EngineCue &other) { return sameEngineCue(cue, other); });
        if (it == have.end()) {
            out.push_back(cue.text());
        } else {
            have.erase(it);
        }
    }
    return out;
}

void restoreEverything(const VirtualStick &stick, bool offers = true)
{
    App app(stick);
    MetadataRestoreController page;
    page.scan(app.pioneer);
    need(waitUntil([&] { return !page.busy(); }) && page.hasScanned(), "Restore Metadata reads the stick: " + page.errorMessage().toStdString());
    // What was lost is taken whole: nothing on the stick is replaced (#463).
    QStringList leftOut;
    QObject::connect(&page, &MetadataRestoreController::actionFeedback, &page,
                     [&leftOut](const QString &message, bool) { leftOut << message; });
    page.stageAll();
    need(leftOut.isEmpty(), "Select All leaves no track out: " + leftOut.join(QStringLiteral(" | ")).toStdString());
    for (const auto &proposal : page.proposals()->proposals()) {
        std::cout << "  " << proposal.stickTrack.title << ": " << restoreSummaryFor(proposal, 1, false).toStdString() << std::endl;
    }
    need(!offers || page.stagedCount() > 0, "something is offered");
    if (page.stagedCount() == 0) {
        return;
    }
    const std::string said = app.write(false);
    need(said.empty(), "the save: " + said);
}

// rekordbox loses B07's cues and all but two of B08's. The DJ names and
// colours one anew, and takes the colour off the other. Engine has a pad
// only a player set, on B07, a main cue of its own there, and Sync's pads
// for rekordbox's memory cues. On B08 the DJ has one of those pads in
// rekordbox too.
void metadataComesBack(Check &check, const fs::path &fixture)
{
    const StickTrack lost = orderTracks().at(0);
    const StickTrack typed = orderTracks().at(1);
    constexpr std::uint32_t PlayersPad = 7;
    const VirtualStick stick = syncedStickNamed(fixture, "metadata");
    {
        auto database = djinterop::engine::load_database(pathToUtf8(stick.engine()));
        auto row = database.track_by_id(lost.engineId);
        auto cues = row->hot_cues();
        need(!cues.at(PlayersPad - 1) && !row->loops().at(PlayersPad - 1), "pad 7 is free in Engine");
        cues.at(PlayersPad - 1) = djinterop::hot_cue{"Cue 7", 661500.0, djinterop::pad_color{1, 2, 3, 255}};
        row->set_hot_cues(cues);
        row->set_main_cue(882000.0);
    }
    const std::vector<EngineCue> engineBefore = engineCues(stick, lost);
    {
        auto cues = rig::djCues(rig::beatsOf(rig::readFile(stick.anlz(typed, "DAT"))));
        const auto memory = std::find_if(cues.begin(), cues.end(), [](const rig::DjCue &cue) { return cue.pad == 0 && cue.endMs == 0; });
        need(memory != cues.end(), "B08 has a memory cue");
        rig::DjCue onPad = *memory;
        const auto pads = djinterop::engine::load_database(pathToUtf8(stick.engine())).track_by_id(typed.engineId)->hot_cues();
        for (std::size_t pad = 0; pad < pads.size(); ++pad) {
            if (pads[pad] && std::abs(pads[pad]->sample_offset * 1000.0 / typed.rate - memory->ms) < 60.0) {
                onPad.pad = static_cast<std::uint32_t>(pad + 1);
            }
        }
        need(onPad.pad != 0, "Sync put the memory cue on a pad in Engine");
        onPad.colourId = 0;
        cues.push_back(onPad);
        setRekordboxCues(stick, typed, cues);
        std::cout << "  B08 has its memory cue on pad " << onPad.pad << " in rekordbox too" << std::endl;
    }
    lookAgain(stick, 0);
    const std::map<std::string, std::vector<rig::CueEntry>> before{{lost.name, modernCues(stick, lost)},
                                                                   {typed.name, modernCues(stick, typed)}};
    backUpMetadata(stick, QStringLiteral("ONE"));

    setRekordboxCues(stick, lost, {});
    const auto typedCues = rig::djCues(rig::beatsOf(rig::readFile(stick.anlz(typed, "DAT"))));
    rig::DjCue renamed = typedCues.front();
    renamed.name = u"Getippt";
    renamed.rgb = 0x123456;
    const auto coloured = std::find_if(typedCues.begin(), typedCues.end(), [&](const rig::DjCue &cue) {
        return cue.pad != 0 && cue.pad != renamed.pad && cue.rgb != 0;
    });
    need(renamed.pad != 0 && coloured != typedCues.end(), "B08 has two coloured pads");
    rig::DjCue plain = *coloured;
    plain.name = u"Ohne Farbe";
    plain.noColour = true;
    setRekordboxCues(stick, typed, {renamed, plain});
    std::map<std::uint32_t, std::string> typedWords;
    for (const rig::CueEntry &cue : modernCues(stick, typed)) {
        typedWords[cue.pad] = wordsOf(cue);
    }
    lookAgain(stick, 0);
    restoreEverything(stick);

    Problems words;
    Problems typedSince;
    for (const StickTrack &track : {lost, typed}) {
        const auto now = modernCues(stick, track);
        for (const rig::CueEntry &cue : before.at(track.name)) {
            const auto it = std::find_if(now.begin(), now.end(), [&](const rig::CueEntry &other) {
                return padOf(other) == padOf(cue) && placeOf(other) == placeOf(cue);
            });
            const std::string name = track.name + " " + padOf(cue);
            const bool isTyped = track.name == typed.name && typedWords.count(cue.pad);
            const std::string wanted = isTyped ? typedWords.at(cue.pad) : wordsOf(cue);
            const std::string is = it == now.end() ? "gone" : wordsOf(*it);
            if (is != wanted) {
                (isTyped ? typedSince : words).push_back(name + " was " + wanted + ", is " + is);
            }
        }
    }
    check.none("names-and-colours-back", words);
    check.none("a-name-typed-since-stays", typedSince);
    const auto now = modernCues(stick, lost);
    const auto players = std::find_if(now.begin(), now.end(), [](const rig::CueEntry &cue) { return cue.pad == PlayersPad; });
    check.is("no-name-the-player-made-up", players != now.end() && rig::getBE(players->bytes, 40) == 0);

    // Each cue on its pad: nothing of Engine's alone but the player's pad,
    // and nothing of rekordbox's missing.
    Problems others;
    for (const StickTrack &track : {lost, typed}) {
        std::multiset<std::string> was;
        std::multiset<std::string> is;
        for (const rig::CueEntry &cue : before.at(track.name)) {
            was.insert(padOf(cue) + " at " + placeOf(cue));
        }
        for (const rig::CueEntry &cue : modernCues(stick, track)) {
            if (track.name != lost.name || cue.pad != PlayersPad) {
                is.insert(padOf(cue) + " at " + placeOf(cue));
            }
        }
        for (const std::string &cue : is) {
            if (!was.count(cue)) {
                others.push_back(track.name + " has " + cue + " in rekordbox, which it never had there");
            }
        }
        for (const std::string &cue : was) {
            if (!is.count(cue)) {
                others.push_back(track.name + " lost " + cue);
            }
        }
    }
    check.none("only-rekordboxs-own-cues", others);

    const auto engineLosesItsCues = [&] {
        auto database = djinterop::engine::load_database(pathToUtf8(stick.engine()));
        auto row = database.track_by_id(lost.engineId);
        row->set_hot_cues(std::vector<std::optional<djinterop::hot_cue>>(8));
        row->set_loops(std::vector<std::optional<djinterop::loop>>(8));
        row->set_main_cue(std::nullopt);
    };
    engineLosesItsCues();
    lookAgain(stick, 0);
    restoreEverything(stick);
    const std::vector<EngineCue> engineNow = engineCues(stick, lost);
    Problems engine;
    for (const std::string &cue : engineCuesMissing(engineBefore, engineNow)) {
        engine.push_back("Engine had " + cue);
    }
    for (const std::string &cue : engineCuesMissing(engineNow, engineBefore)) {
        engine.push_back("Engine has " + cue);
    }
    check.none("engines-cues-back", engine);

    // A second backup and restore, of the stick as it is and after both
    // libraries lost B07's cues: to the byte in rekordbox, to the sample
    // in Engine.
    const auto everyCue = [&] {
        std::set<std::string> out;
        for (const StickTrack &track : {lost, typed}) {
            for (const rig::CueEntry &cue : modernCues(stick, track)) {
                out.insert(track.name + " " + padOf(cue) + " at " + placeOf(cue) + ", " + wordsOf(cue));
            }
            for (const EngineCue &cue : engineCues(stick, track)) {
                out.insert(track.name + " Engine " + cue.what + " " + std::to_string(cue.fromMs) + "-" + std::to_string(cue.toMs));
            }
        }
        return out;
    };
    const std::set<std::string> first = everyCue();
    Problems second;
    const auto compare = [&](const std::string &when) {
        const std::set<std::string> is = everyCue();
        std::set_difference(first.begin(), first.end(), is.begin(), is.end(), std::back_inserter(second));
        for (const std::string &cue : is) {
            if (!first.count(cue)) {
                second.push_back(when + ": new is " + cue);
            }
        }
    };
    lookAgain(stick, 0);
    backUpMetadata(stick, QStringLiteral("ONE"));
    restoreEverything(stick, false);
    compare("as it is");
    setRekordboxCues(stick, lost, {});
    engineLosesItsCues();
    lookAgain(stick, 0);
    restoreEverything(stick);
    compare("after a loss");
    check.none("second-time-changes-nothing", second);
}

// Two copies of one track. Clean Up brings the cues of the removed one to
// the other, Cues on Duplicate Copies those of the one that has some: with
// their names and colours.
void copiesKeepNames(Check &check, const fs::path &fixture)
{
    const StickTrack one = orderTracks().at(0);
    const StickTrack two = orderTracks().at(1);
    for (const bool cleanUp : {true, false}) {
        const VirtualStick stick = rig::makeVirtualStick(fixture, testing::scratchRoot() / (cleanUp ? "names-cleanup" : "names-copies"));
        makeCopies(stick, one, two);
        const auto all = rig::djCues(rig::beatsOf(rig::readFile(stick.anlz(one, "DAT"))));
        const auto first = std::vector<rig::DjCue>{all.at(0), all.at(5)};
        const auto second = std::vector<rig::DjCue>{all.at(1), all.at(4), all.at(6)};
        setRekordboxCues(stick, one, cleanUp ? first : all);
        setRekordboxCues(stick, two, cleanUp ? second : std::vector<rig::DjCue>{});
        for (const StickTrack &track : {one, two}) {
            rig::setEnginePads(stick, track, {});
        }
        std::vector<rig::CueEntry> wanted = modernCues(stick, one);
        const auto others = modernCues(stick, two);
        wanted.insert(wanted.end(), others.begin(), others.end());
        lookAgain(stick, 0);
        const std::map<std::string, std::string> before{{one.name, rig::readFile(stick.anlz(one, "EXT"))},
                                                        {two.name, rig::readFile(stick.anlz(two, "EXT"))}};
        int leftAlone = 0;
        {
            App app(stick);
            CleanupController cleanup;
            DuplicatesController duplicates;
            if (cleanUp) {
                cleanup.scan(QStringLiteral("rekordbox"), app.pioneer);
                need(waitUntil([&] { return !cleanup.busy(); }), "Clean Up's scan ends");
                need(cleanup.plansModel()->rowCount() == 1, "the two copies are offered");
                cleanup.setAllIncluded(true);
                cleanup.apply();
            } else {
                duplicates.scan(QStringLiteral("rekordbox"), app.pioneer);
                need(waitUntil([&] { return !duplicates.busy(); }), "the scan for copies ends");
                duplicates.applyAllUnambiguous();
            }
            need(app.session->pendingCount() > 0, "the copies are staged");
            const std::string said = app.write(false);
            need(said.empty(), "the save: " + said);
            const QVariantMap summary = app.session->lastSummary();
            leftAlone = summary.value("leftAlone").toInt() + summary.value("skipped").toInt();
            need(waitUntil([&] { return !cleanup.busy() && !duplicates.busy(); }), "the scan after the save ends");
        }
        Problems words;
        Problems bothLibraries;
        if (leftAlone != 0) {
            bothLibraries.push_back(std::to_string(leftAlone) + " left alone or skipped");
        }
        const StickState after = cleanUp ? StickState{} : stateOf(stick);
        int written = 0;
        for (const StickTrack &track : {one, two}) {
            if (rig::readFile(stick.anlz(track, "EXT")) == before.at(track.name)) {
                continue;
            }
            ++written;
            // Copy Cues writes OneLibrary's cue table of the copy too.
            for (const rig::CueEntry &cue : wanted) {
                const bool inTable = std::any_of(after.cueTable.begin(), after.cueTable.end(), [&](const auto &row) {
                    return row[0] == "/" + track.path && row[1] == std::to_string(cue.pad)
                        && std::llabs(std::stoll(row[5]) - std::int64_t{cue.timeMs} * 1000) <= 1000;
                });
                if (!cleanUp && !inTable) {
                    bothLibraries.push_back(track.name + " " + padOf(cue) + " is not in OneLibrary's cue table");
                }
            }
            const auto now = modernCues(stick, track);
            for (const rig::CueEntry &cue : wanted) {
                const auto it = std::find_if(now.begin(), now.end(), [&](const rig::CueEntry &other) { return padOf(other) == padOf(cue); });
                const std::string is = it == now.end() ? "gone" : wordsOf(*it);
                if (is != wordsOf(cue)) {
                    words.push_back(track.name + " " + padOf(cue) + " was " + wordsOf(cue) + ", is " + is);
                }
            }
        }
        if (written != 1) {
            words.push_back(std::to_string(written) + " copies were written, not one");
        }
        check.none(cleanUp ? "cleanup-keeps-names" : "duplicate-copies-keep-names", words);
        if (!cleanUp) {
            if (written == 0) {
                bothLibraries.push_back("nothing was written");
            }
            check.none("duplicate-copies-in-both-libraries", bothLibraries);
        }
    }
}

int run(const std::string &id, const fs::path &fixture)
{
    std::vector<std::string> names;
    std::function<void(Check &)> body;
    const std::vector<std::string> moments{"record", "first-analysis-file", "fourth-analysis-file", "engine"};
    if (id == "A1") {
        names = {"analysed-again", "analyse-again-saved", "rekordbox-cues-keep-names-colours-loops",
                 "rekordbox-cues-moved-with-the-grid", "engine-cues-moved-and-nothing-else", "restore-staged",
                 "restore-saved", "rekordbox-cues-as-before", "analysis-files-byte-for-byte", "export-pdb-as-before", "onelibrary-as-before",
                 "engine-cues-as-before", "engine-as-before"};
        body = [&](Check &check) { analyseAndRestore(check, fixture); };
    } else if (id == "A2") {
        for (const std::string &moment : moments) {
            for (const char *what : {":save-cut-short", ":moved-cues-are-on-record", ":fresh-process-reads-and-undoes",
                                     ":everything-as-before"}) {
                names.push_back(moment + what);
            }
        }
        names.push_back("a-cue-had-moved-in-both-libraries");
        body = [&](Check &check) { killedMidSave(check, fixture, moments); };
    } else if (id == "A3") {
        names = {"one-conflict", "engine-picked", "saved", "disputed-pad-has-engines-place",
                 "disputed-pad-has-engines-place-in-onelibrary",
                 "other-cues-keep-names-and-loops", "other-cues-colours-carried", "other-cues-keep-places",
                 "other-cues-as-before-in-onelibrary", "grid-and-waveforms-as-before", "other-tracks-as-before", "engine-as-before"};
        body = [&](Check &check) { engineWins(check, fixture); };
    } else if (id == "A4") {
        names = {"off-beat-cues-found", "align-saved", "rekordbox-cues-keep-names-colours-loops", "rekordbox-cues-on-their-beat",
                 "engine-cues-on-their-beat", "loop-ends-on-their-beat", "moved-cues-listed", "put-back-saved", "rekordbox-cues-as-before",
                 "analysis-files-byte-for-byte", "export-pdb-as-before", "onelibrary-as-before", "engine-cues-as-before",
                 "engine-as-before", "nothing-left-to-put-back"};
        body = [&](Check &check) { alignAndPutBack(check, fixture); };
    } else if (id == "A5") {
        names = {"backup-leaves-the-sticks-alone", "restore-saved", "own-analyses-and-cues-back",
                 "a-lost-dat-comes-back-with-its-cues", "export-pdb-as-before",
                 "onelibrary-as-before", "engine-cues-as-before", "engine-as-before", "other-sticks-restore-saved",
                 "other-sticks-analysis-only-where-lost", "second-engine-as-before"};
        body = [&](Check &check) { lostAnalyses(check, fixture); };
    } else if (id == "A6") {
        names = {"analysed-again", "saved", "steady-tracks-hold-one-tempo", "no-tempo-jumps-from-beat-to-beat",
                 "engine-starts-at-the-tracks-tempo", "a-real-tempo-change-is-followed", "beats-on-the-clicks"};
        body = [&](Check &check) { calmGrids(check, fixture); };
    } else if (id == "A7") {
        names = {"sync:ext-pco2", "sync:ext-pcob", "sync:dat-pcob", "sync:dat-pcob-memory", "sync:onelibrary-ext-pco2",
                 "sync:dat-pcob-older-export", "after-export:dat-pcob-older-export",
                 "sync:engine-quickcues", "sync:engine-quickcues-loop", "sync:engine-all", "after-export:engine-all", "sync:ext-gone", "after-export:ext-gone", "sync:ext-empty", "after-export:ext-empty", "sync:ext-pco2-length", "after-export:ext-pco2-length",
                 "after-export:engine-quickcues-loop", "after-export:ext-pco2", "after-export:ext-pcob", "after-export:dat-pcob",
                 "after-export:dat-pcob-memory", "after-export:engine-quickcues", "duplicate-copies", "cleanup:engine-quickcues",
                 "first-backup:ext-pco2", "first-backup:engine-quickcues", "metadata-backup", "restore:engine-as-synced", "restore:engine-one-more-loop",
                 "restore:engine-one-new-cue", "restore:dat-cut-short", "restore:ext-gone", "restore:ext-empty"};
        body = [&](Check &check) { damagedCueLists(check, fixture); };
    } else if (id == "A8") {
        names = {"offered-without-a-question", "saved", "nothing-left-to-sync", "both-libraries-were-written",
                 "early-cue-as-before-in-rekordbox", "early-cue-as-before-in-onelibrary", "early-cue-as-before-in-engine"};
        body = [&](Check &check) { earlyCuesStay(check, fixture); };
    } else if (id == "A9") {
        names = {"analysed-again", "review-names-what-only-engine-has", "saved", "cue-engine-lacks:the-others-follow",
                 "cues-only-engine-has:each-follows-its-own-beat", "moved-in-engine-since-the-review:nothing-moves",
                 "deleted-in-engine-since-the-review:nothing-moves", "added-in-engine-since-the-review:nothing-moves",
                 "restore-staged", "restore-saved", "restore-brings-every-cue-back", "engine-cues-damaged:saved",
                 "engine-cues-damaged:the-save-says-so", "engine-cues-damaged:no-cue-moves",
                 "engine-cues-damaged:the-grids-are-written", "engine-cues-damaged:restore-asks",
                 "engine-cues-damaged:restore-saves-none", "engine-cues-damaged:restore-says-why",
                 "engine-cues-damaged:restore-leaves-the-stick", "engine-cues-damaged:restore-anyway-saved",
                 "engine-cues-damaged:restore-anyway-puts-the-grids-back", "engine-cues-damaged:restore-leaves-them",
                 "engine-cues-damaged:analysing-again-leaves-them-out"};
        body = [&](Check &check) {
            cueOneLibraryLacks(check, fixture);
            damagedEngineCues(check, fixture);
        };
    } else if (id == "A10") {
        names = {"names-and-colours-back", "a-name-typed-since-stays", "no-name-the-player-made-up", "only-rekordboxs-own-cues",
                 "engines-cues-back", "second-time-changes-nothing",
                 "cleanup-keeps-names", "duplicate-copies-keep-names", "duplicate-copies-in-both-libraries"};
        body = [&](Check &check) {
            metadataComesBack(check, fixture);
            copiesKeepNames(check, fixture);
        };
    } else {
        std::cerr << "no check is called " << id << "\n";
        return 2;
    }
    return rig::runCheck(id, names, body);
}

}  // namespace

int main(int argc, char **argv)
{
    tests::assumeNothingElseRunning();
    if (argc != 3 && !(argc == 4 && std::string(argv[1]) == "--recover")) {
        std::cerr << "usage: rig_analysis <tests/fixtures/testshark_t73> A1|A2|A3|A4|A5|A6|A7|A8|A9|A10\n";
        return 2;
    }
    const std::string first = argv[1];
    const bool child = first == "--save" || first == "--recover";
    // Nothing of this reaches a real stick or the person's own Seabass. A
    // home of its own even where the rig or ctest gives one: every virtual
    // stick is the same stick to Seabass, and the edit lock kept in a
    // shared home lets only one run at a time stage anything. The processes
    // started from here inherit it.
    qputenv("SEABASS_IGNORE_REMOVABLE_MEDIA", "1");
    if (!child) {
        testing::detail::setPathEnv("SEABASS_HOME", testing::scratchRoot() / "home");
        testing::sandboxSettings(testing::scratchRoot() / "config");
    }
    QCoreApplication app(argc, argv);
    // Tests what a selection stages: the list opens ticked, and stageSelected()
    // stages it.
    seabass::gui::RekordboxExportSyncController::setStageByHandForTesting(true);
    int result = 1;
    if (child) {
        try {
            const VirtualStick stick{pathFromUtf8(argv[2])};
            result = first == "--save" ? saveToBeKilled(stick) : recover(stick, argc > 3 && std::string(argv[3]) == "must-ask");
        } catch (const std::exception &e) {
            std::cout << "  stopped: " << e.what() << std::endl;
        }
    } else {
        result = run(argv[2], pathFromUtf8(first));
    }
    return endProcess(result);
}
