// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Engine keeps cues as sample offsets, and a row no player has analysed
// holds no sample rate (#433). The writer took 44.1 kHz for it: a cue at one
// second of a 48 kHz file went to sample 44100, 8% early, and the cues
// already on the row moved with it.
//
// Every case makes its own library: rows with or without a rate, each beside
// a file of a WAV header (48 or 44.1 kHz), a file of plain text, or none.
// A cue at n seconds must be at sample n * the file's rate, or the track is
// left exactly as it was and named with what to do.
//
// It uses nothing the source did not have before the fix (the two things it
// had not are asked for with `requires`), so it can be built against that
// source to see each case fail. engine_cue_rate_test --blobs prints the
// blobs of the analysed row, to compare between the two.

#include <QCoreApplication>
#include <QProcess>
#include <QProcessEnvironment>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <djinterop/djinterop.hpp>
#include <zlib.h>

// Before sqlite3.h, which the fixtures bring: it declares SQLCipher's own.
#include "gui/edit/changes/change_helpers.hpp"

#include "application/ports/cancellation_token.hpp"
#include "application/ports/progress_reporter.hpp"
#include "application/use_cases/collapse_catalog_rows.hpp"
#include "domain/duplicate_cleanup.hpp"
#include "domain/library_consistency.hpp"
#include "domain/local_restore.hpp"
#include "domain/metadata_restore.hpp"
#include "domain/sync_planning.hpp"
#include "domain/track.hpp"
#include "engine_change_fixture.hpp"
#include "engine_rates_fixture.hpp"
#include "gui/edit/changes/add_cue_change.hpp"
#include "gui/edit/changes/cleanup_group_change.hpp"
#include "gui/edit/changes/copy_cues_change.hpp"
#include "gui/edit/changes/fill_sample_rate_change.hpp"
#include "gui/edit/changes/owned_change.hpp"
#include "gui/edit/changes/remove_junk_cue_change.hpp"
#include "gui/edit/changes/repair_issue_change.hpp"
#include "gui/edit/changes/restore_metadata_change.hpp"
#include "gui/edit/changes/staged_track_check.hpp"
#include "gui/edit/changes/sync_plan_change.hpp"
#include "gui/edit/changes/track_rows.hpp"
#include "gui/edit/format_write_session.hpp"
#include "gui/edit/save_context.hpp"
#include "gui/library_catalog_cache.hpp"
#include "hang_limit.hpp"
#include "infrastructure/audio/playback_timeline.hpp"
#include "infrastructure/database_read_copy.hpp"
#include "infrastructure/engine/engine_blob_check.hpp"
#include "infrastructure/engine/engine_sample_rates.hpp"
#include "infrastructure/engine/libdjinterop_engine_cue_writer.hpp"
#include "infrastructure/engine/libdjinterop_engine_library_creator.hpp"
#include "infrastructure/engine/libdjinterop_engine_reader.hpp"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"

namespace fs = std::filesystem;
using namespace seabass;
using domain::CuePoint;
using domain::Track;
using infrastructure::engine::DamagedEngineRowError;
using infrastructure::engine::LibdjinteropEngineCueWriter;
using infrastructure::engine::LibdjinteropEngineReader;

namespace
{

int failures = 0;

void check(bool ok, const std::string &what)
{
    if (!ok) {
        ++failures;
        std::cerr << "FAIL: " << what << "\n";
    }
}

enum class File { At48k, At44k, NotAudio, Missing };

struct Row
{
    std::string title;
    File file = File::At48k;
    std::optional<double> rate;                // the row's own; none: not analysed
    std::vector<std::pair<int, double>> pads;  // pad, sample offset
    std::string name = {};                     // the file's; the title's when empty
};

struct Library
{
    fs::path root;
    std::map<std::string, std::int64_t> ids;  // by title

    fs::path engine() const { return root / "Engine Library"; }
    std::string utf8() const { return pathToUtf8(engine()); }
    QString path() const { return gui::pathToQString(engine()); }
    std::string db() const { return pathToUtf8(engine() / "Database2" / "m.db"); }
    std::string id(const std::string &title) const { return std::to_string(ids.at(title)); }
};

Library makeLibrary(const std::string &name, const std::vector<Row> &rows)
{
    Library lib;
    lib.root = testing::scratchRoot() / ("seabass_engine_cue_rate_" + name);
    fs::remove_all(lib.root);
    fs::create_directories(lib.root / "Contents");
    auto db = djinterop::engine::create_database(lib.utf8());
    for (const Row &row : rows) {
        const std::string file = (row.name.empty() ? row.title : row.name) + ".wav";
        const fs::path onDisk = lib.root / "Contents" / file;
        switch (row.file) {
        case File::At48k:
            testing::writeFileAtRate(onDisk, 48000);
            break;
        case File::At44k:
            testing::writeFileAtRate(onDisk, 44100);
            break;
        case File::NotAudio:
            std::ofstream(onDisk) << "a file that says nothing about sound";
            break;
        case File::Missing:
            break;
        }
        djinterop::track_snapshot s;
        s.title = row.title;
        s.artist = "Artist";
        s.duration = std::chrono::milliseconds(200000);
        s.relative_path = "../Contents/" + file;
        s.sample_rate = row.rate;
        s.hot_cues.assign(8, std::nullopt);
        for (const auto &[pad, offset] : row.pads) {
            s.hot_cues[pad - 1] = djinterop::hot_cue{"P" + std::to_string(pad), offset,
                                                     djinterop::engine::standard_pad_colors::pad_1};
        }
        lib.ids[row.title] = db.create_track(s).id();
    }
    return lib;
}

// Where the row holds the pad's cue; nothing for an empty pad or no row.
std::optional<double> sampleOf(const Library &lib, const std::string &title, int pad)
{
    auto track = djinterop::engine::load_database(lib.utf8()).track_by_id(lib.ids.at(title));
    if (!track) {
        return std::nullopt;
    }
    const auto cues = track->hot_cues();
    const auto at = static_cast<std::size_t>(pad - 1);
    return at < cues.size() && cues[at] ? std::optional<double>(cues[at]->sample_offset) : std::nullopt;
}

void checkPad(const Library &lib, const std::string &title, int pad, std::optional<double> want, const std::string &what)
{
    const std::optional<double> is = sampleOf(lib, title, pad);
    const bool ok = is.has_value() == want.has_value() && (!is || std::fabs(*is - *want) < 0.5);
    const auto say = [](const std::optional<double> &v) { return v ? std::to_string(*v) : std::string("nothing"); };
    check(ok, what + ": \"" + title + "\" pad " + std::to_string(pad) + " is at " + say(is) + ", not " + say(want));
}

bool rowThere(const Library &lib, const std::string &title)
{
    return testing::sqlScalar(lib.db(), "SELECT count(*) FROM Track WHERE id = " + lib.id(title) + ";") == 1;
}

// The row as it is stored, every column of both tables.
std::vector<std::vector<std::string>> stored(const Library &lib, const std::string &title)
{
    auto rows = testing::sqlRows(lib.db(), "SELECT * FROM PerformanceData WHERE trackId = " + lib.id(title) + ";");
    for (auto &row : testing::sqlRows(lib.db(), "SELECT * FROM Track WHERE id = " + lib.id(title) + ";")) {
        rows.push_back(std::move(row));
    }
    return rows;
}

std::string blob(const Library &lib, const std::string &title, const std::string &column)
{
    return testing::sqlRows(lib.db(), "SELECT " + column + " FROM PerformanceData WHERE trackId = " + lib.id(title) + ";")
        .at(0)
        .at(0);
}

CuePoint hot(int pad, double ms)
{
    CuePoint cue;
    cue.kind = CuePoint::Kind::Hot;
    cue.hotCueNumber = pad;
    cue.positionMs = ms;
    cue.comment = "P" + std::to_string(pad);
    return cue;
}

CuePoint memory(double ms)
{
    CuePoint cue;
    cue.kind = CuePoint::Kind::Memory;
    cue.positionMs = ms;
    return cue;
}

// The library as the app reads it: a row without a rate at its file's, or at
// 44.1 kHz when the file does not say.
Track asRead(const Library &lib, const std::string &title)
{
    LibdjinteropEngineReader reader(lib.utf8());
    reader.setSampleRateSource([](const std::string &file) -> std::optional<double> {
        const auto rate = infrastructure::audio::sampleRateOfTrack(file);
        return rate ? std::optional<double>(*rate) : std::nullopt;
    });
    for (const Track &track : reader.readTracks()) {
        if (track.sourceId == lib.id(title)) {
            return track;
        }
    }
    check(false, "\"" + title + "\" is not in the library");
    return {};
}

template<class Writer, class Source>
bool setRateSource(Writer &writer, Source source)
{
    if constexpr (requires { writer.setSampleRateSource(source); }) {
        writer.setSampleRateSource(source);
        return true;
    }
    return false;
}

// What refuses, or nothing.
std::string refusal(const std::function<void()> &write)
{
    try {
        write();
        return {};
    } catch (const DamagedEngineRowError &e) {
        return e.what();
    } catch (const std::exception &e) {
        return std::string("another error: ") + e.what();
    }
}

bool says(const std::string &text, const std::vector<std::string> &words)
{
    for (const std::string &word : words) {
        if (text.find(word) == std::string::npos) {
            return false;
        }
    }
    return true;
}

bool notesSay(const gui::SaveLoopResult &result, const std::vector<std::string> &words)
{
    for (const QString &note : result.notes) {
        if (says(note.toStdString(), words)) {
            return true;
        }
    }
    return false;
}

std::string notesOf(const gui::SaveLoopResult &result)
{
    std::string all = "error \"" + result.error.toStdString() + "\"";
    for (const QString &note : result.notes) {
        all += "\n    note: " + note.toStdString();
    }
    return all;
}

gui::SaveLoopResult save(const Library &lib, const std::vector<std::shared_ptr<gui::PendingChange>> &changes,
                         const std::string &what)
{
    const gui::SaveLoopResult result = testing::saveChanges(changes, {}, lib.path());
    check(result.error.isEmpty() && !result.rolledBack, what + ": the save goes through, " + notesOf(result));
    return result;
}

const std::vector<std::string> LeftAlone = {"was left alone, nothing of it was changed", "sample rate"};

std::vector<std::string> leftAlone(const std::string &title)
{
    std::vector<std::string> words = LeftAlone;
    words.push_back("\"" + title + "\"");
    return words;
}

// What the summary says of a track planned from cues read at a guess that
// was wrong: never that they changed.
std::vector<std::string> notAsRead(const std::string &title)
{
    std::vector<std::string> words = leftAlone(title);
    words.insert(words.end(), {"when it read the library, and now can", "Scan again, then make the change again"});
    return words;
}

// The file of a row could not be read when the library was, and can be now.
void fileComesBack(const Library &lib, const std::string &title)
{
    testing::writeFileAtRate(lib.root / "Contents" / (title + ".wav"), 48000);
}

// ---- the writer ------------------------------------------------------

void writerUsesTheFilesRate()
{
    const Library lib = makeLibrary("writer", {{"Unanalysed 48", File::At48k, {}, {}},
                                               {"Analysed 48", File::At48k, 48000.0, {}},
                                               {"Analysed 44", File::At48k, 44100.0, {}},
                                               {"Unanalysed 44", File::At44k, {}, {}}});
    const std::string trackData = blob(lib, "Analysed 48", "trackData");
    LibdjinteropEngineCueWriter writer(lib.utf8());
    for (const auto &[title, id] : lib.ids) {
        writer.writeHotCues(std::to_string(id), {hot(1, 1000.0), hot(3, 2500.0), memory(4000.0)});
    }
    checkPad(lib, "Unanalysed 48", 1, 48000.0, "writer");
    checkPad(lib, "Unanalysed 48", 3, 120000.0, "writer");
    checkPad(lib, "Analysed 48", 1, 48000.0, "writer");
    checkPad(lib, "Analysed 44", 1, 44100.0, "the row's rate stands, whatever the file says");
    checkPad(lib, "Unanalysed 44", 1, 44100.0, "44.1 kHz as before");
    checkPad(lib, "Unanalysed 44", 3, 110250.0, "44.1 kHz as before");
    check(blob(lib, "Unanalysed 48", "quickCues") == blob(lib, "Analysed 48", "quickCues"),
          "a row takes the same cues, main cue included, whether its rate is its own or its file's");
    check(blob(lib, "Unanalysed 44", "quickCues") == blob(lib, "Analysed 44", "quickCues"), "and at 44.1 kHz");
    check(blob(lib, "Analysed 48", "trackData") == trackData, "the analysis of an analysed row is not touched");
    const auto cues = writer.storedCues(lib.id("Unanalysed 48"));
    check(cues && cues->size() == 3 && std::fabs(cues->front().positionMs - 1000.0) < 0.1,
          "what is stored is read at the rate it was written at");
}

void moreAndFewerCues()
{
    const Library lib = makeLibrary("more-fewer", {{"More", File::At48k, {}, {{1, 48000.0}, {2, 96000.0}}},
                                                   {"Fewer", File::At48k, {}, {{1, 48000.0}, {2, 96000.0}}},
                                                   {"Change", File::At48k, {}, {{1, 48000.0}}},
                                                   {"Clear", File::Missing, {}, {{1, 48000.0}}}});
    LibdjinteropEngineCueWriter writer(lib.utf8());
    std::vector<CuePoint> cues = asRead(lib, "More").cues;
    cues.push_back(hot(3, 3000.0));
    writer.writeHotCues(lib.id("More"), cues);
    checkPad(lib, "More", 1, 48000.0, "one cue more");
    checkPad(lib, "More", 2, 96000.0, "one cue more");
    checkPad(lib, "More", 3, 144000.0, "one cue more");

    const Track fewer = asRead(lib, "Fewer");
    const CuePoint second = fewer.cues.at(1);
    save(lib,
         {std::make_shared<gui::RemoveJunkCueChange>(lib.path(), fewer, std::vector<CuePoint>{second}),
          std::make_shared<gui::AddCueChange>(QStringLiteral("engine"), lib.path(), QString::fromStdString(lib.id("Change")),
                                              3000.0, QStringLiteral("hot"), 3, QStringLiteral("#00FF00"),
                                              QStringLiteral("New"), false, 0.0, QStringLiteral("Change"))},
         "a stray cue out, a cue added");
    checkPad(lib, "Fewer", 1, 48000.0, "one cue fewer");
    checkPad(lib, "Fewer", 2, std::nullopt, "one cue fewer");
    checkPad(lib, "Change", 1, 48000.0, "Add Cue");
    checkPad(lib, "Change", 3, 144000.0, "Add Cue");

    // Clearing places nothing: it needs no rate and no file.
    const std::string refused = refusal([&] { writer.writeHotCues(lib.id("Clear"), {}); });
    check(refused.empty(), "clearing a row nobody knows the rate of: " + refused);
    checkPad(lib, "Clear", 1, std::nullopt, "clearing");
}

void refusedByNameWithWhatToDo()
{
    const Library lib = makeLibrary("refused", {{"Gone", File::Missing, {}, {{1, 48000.0}}},
                                                {"Text", File::NotAudio, {}, {{1, 48000.0}}},
                                                {"Stream", File::At48k, {}, {{1, 48000.0}}},
                                                {"Bare", File::Missing, {}, {}}});
    check(testing::sqlExec(lib.db(), "UPDATE Track SET streamingSource = 'TIDAL' WHERE id = " + lib.id("Stream") + ";"),
          "a streaming row");
    const std::map<std::string, std::vector<std::string>> why = {
        {"Gone", {"its audio file is not on the stick", "Put the file back on the stick, then try again"}},
        {"Text", {"could not be read from the audio file", "Load the track once on a player or in Engine DJ"}},
        {"Stream", {"streaming service", "Load the track once on a player or in Engine DJ, then try again"}},
        {"Bare", {"its audio file is not on the stick"}}};
    int asked = 0;
    LibdjinteropEngineCueWriter writer(lib.utf8());
    setRateSource(writer, [&asked](const std::string &) -> std::optional<double> {
        ++asked;
        return std::nullopt;
    });
    for (const auto &[title, words] : why) {
        const auto before = stored(lib, title);
        const std::string refused = refusal([&] { writer.writeHotCues(lib.id(title), {hot(2, 1000.0)}); });
        check(says(refused, leftAlone(title)) && says(refused, words), "\"" + title + "\" is refused: " + refused);
        check(refused.empty() || refused.back() != '.', "without its full stop, which the summary adds");
        check(stored(lib, title) == before, "\"" + title + "\": nothing of the row is written");
        if (title != "Bare") {
            const std::string read = refusal([&] { (void)writer.storedCues(lib.id(title)); });
            check(says(read, leftAlone(title)), "\"" + title + "\": nor is it read at a guess: " + read);
        }
    }
    check(refusal([&] {
              const auto cues = writer.storedCues(lib.id("Bare"));
              check(cues && cues->empty(), "a row without cues reads as one, and no rate is needed");
          }).empty(),
          "a row without cues is read");
    check(asked == 3, "each file is asked once, a streaming row's never: " + std::to_string(asked));
}

std::string zlibBlob(const std::string &record)
{
    uLongf size = compressBound(static_cast<uLong>(record.size()));
    std::string out(4 + size, '\0');
    out[3] = static_cast<char>(record.size());
    compress(reinterpret_cast<Bytef *>(out.data() + 4), &size, reinterpret_cast<const Bytef *>(record.data()),
             static_cast<uLong>(record.size()));
    out.resize(4 + size);
    return out;
}

std::string hex(const std::string &bytes)
{
    static const char *Digits = "0123456789abcdef";
    std::string out;
    for (const unsigned char c : bytes) {
        out += Digits[c >> 4];
        out += Digits[c & 0xf];
    }
    return out;
}

void damagedTrackData()
{
    // A record too short, which libdjinterop throws on; a stream that does
    // not end, which it must not be handed; and none, as a player leaves it.
    const std::string tooShort = "x'" + hex(zlibBlob(std::string(12, '\1'))) + "'";
    const std::string cut = "x'" + hex(zlibBlob(std::string(44, '\1')).substr(0, 9)) + "'";
    for (const auto &[what, value] :
         std::map<std::string, std::string>{{"throwing", tooShort}, {"cut", cut}, {"null", "NULL"}}) {
        const Library lib = makeLibrary("trackdata-" + what, {{"There", File::At48k, 48000.0, {{1, 48000.0}}},
                                                              {"Gone", File::Missing, 48000.0, {{1, 48000.0}}}});
        check(testing::sqlExec(lib.db(), "UPDATE PerformanceData SET trackData = " + value + ";"), what);
        LibdjinteropEngineCueWriter writer(lib.utf8());
        const std::string refused =
            refusal([&] { writer.writeHotCues(lib.id("There"), {hot(1, 1000.0), hot(2, 2000.0)}); });
        check(refused.empty(), what + " trackData, the file says the rate: " + refused);
        checkPad(lib, "There", 1, 48000.0, what + " trackData");
        checkPad(lib, "There", 2, 96000.0, what + " trackData");
        // The app's catalog reads the row in stages, its rate in the last.
        for (const Track &track : gui::LibraryCatalogCache::instance().tracksFor("engine", lib.utf8())) {
            if (track.sourceId == lib.id("There")) {
                check(track.cues.size() == 2 && std::fabs(track.cues[0].positionMs - 1000.0) < 0.1,
                      what + " trackData: the app reads its cues at the file's rate");
            }
        }
        const auto before = stored(lib, "Gone");
        const std::string gone = refusal([&] { writer.writeHotCues(lib.id("Gone"), {hot(1, 1000.0)}); });
        check(says(gone, leftAlone("Gone")), what + " trackData and no file is refused by name: " + gone);
        check(stored(lib, "Gone") == before, what + " trackData and no file: nothing is written");
    }
}

void cancelWhileAsking()
{
    const Library lib = makeLibrary("cancel", {{"Asked", File::At48k, {}, {{1, 48000.0}}}});
    const auto before = stored(lib, "Asked");
    LibdjinteropEngineCueWriter writer(lib.utf8());
    bool cancelled = false;
    if (setRateSource(writer, [](const std::string &) -> std::optional<double> { throw application::OperationCancelled(); })) {
        try {
            writer.writeHotCues(lib.id("Asked"), {hot(1, 1000.0)});
        } catch (const application::OperationCancelled &) {
            cancelled = true;
        }
    }
    check(cancelled, "a cancel while the file is asked is a cancel, not \"cannot say\"");
    check(stored(lib, "Asked") == before, "and nothing is written");
    setRateSource(writer, [](const std::string &) -> std::optional<double> { return std::nullopt; });
    writer.writeHotCues(lib.id("Asked"), {hot(1, 1000.0)});
    checkPad(lib, "Asked", 1, 48000.0, "a cancel is no answer to remember");
}

// ---- the changes -----------------------------------------------------

std::unique_ptr<gui::PendingChange> syncOnto(const Library &lib, const std::string &title, std::vector<CuePoint> cues)
{
    domain::SyncPlan plan;
    plan.kind = domain::SyncPlan::Kind::AOnly;
    plan.direction = domain::SyncPlan::Direction::ToB;
    plan.match.trackB = asRead(lib, title);
    plan.match.trackA = plan.match.trackB;
    plan.match.trackA.format = "rekordbox";
    plan.match.trackA.sourceId = "1";
    plan.match.trackA.cues = cues;
    plan.match.trackA.cueRateUnverified = false;
    plan.cuesToApply = std::move(cues);
    return std::make_unique<gui::SyncPlanChange>(QString(), lib.path(), plan, 1);
}

void syncAndUndo()
{
    const Library lib = makeLibrary("sync", {{"First", File::At48k, {}, {{1, 48000.0}}},
                                             {"Unknown", File::Missing, {}, {{1, 48000.0}}},
                                             {"Last", File::At48k, {}, {}},
                                             {"Analysed", File::At48k, 48000.0, {}}});
    const auto before = testing::dumpDatabase(lib.db());
    const auto unknown = stored(lib, "Unknown");
    const std::shared_ptr<gui::PendingChange> change = syncOnto(lib, "Unknown", {hot(1, 1000.0), hot(2, 2000.0)});
    const auto result =
        save(lib,
             {syncOnto(lib, "First", {asRead(lib, "First").cues.at(0), hot(2, 2000.0)}), change,
              syncOnto(lib, "Last", {hot(2, 2000.0)}), syncOnto(lib, "Analysed", {hot(2, 2000.0)})},
             "Sync");
    checkPad(lib, "First", 1, 48000.0, "Sync leaves the cue that was there where it was");
    checkPad(lib, "First", 2, 96000.0, "Sync");
    checkPad(lib, "Last", 2, 96000.0, "Sync goes on after the track it leaves alone");
    checkPad(lib, "Analysed", 2, 96000.0, "Sync onto an analysed row");
    check(stored(lib, "Unknown") == unknown, "Sync writes nothing of a track whose rate nobody knows");
    check(result.leftAloneIds == QStringList{change->id()}, "it is the one left alone, still to do");
    std::vector<std::string> words = leftAlone("Unknown");
    words.push_back("Put the file back on the stick");
    check(notesSay(result, words), "the summary names it, why and what to do: " + notesOf(result));

    if (result.backups.empty()) {
        check(false, "a save that wrote has backups to undo from");
        return;
    }
    const auto undone = testing::undoSave(result, {}, lib.path());
    check(undone.error.isEmpty(), "Undo goes through: " + notesOf(undone));
    const auto differ = testing::differences(before, testing::dumpDatabase(lib.db()));
    testing::printDifferences(differ);
    check(differ.empty(), "Undo gives every row back as it was");
}

// Sync after Rekordbox Export writes a track twice in one save when it has a
// cue edit and an answered conflict, both planned from the same read. An
// unanalysed row is the usual case, and the first write is no reason to
// leave the second out.
void twoSyncsOfOneTrack()
{
    const Library lib = makeLibrary("twice", {{"Twice", File::At48k, {}, {{1, 48000.0}}},
                                              {"Late", File::NotAudio, {}, {{1, 48000.0}}},
                                              {"Late 44", File::NotAudio, {}, {{1, 44100.0}}}});
    std::vector<std::shared_ptr<gui::PendingChange>> changes;
    for (const std::string title : {"Twice", "Late", "Late 44"}) {
        const CuePoint own = asRead(lib, title).cues.at(0);
        changes.push_back(gui::ownedByRekordboxExportSync(syncOnto(lib, title, {own, hot(2, 2000.0)})));
        changes.push_back(syncOnto(lib, title, {hot(1, 3000.0), hot(2, 2000.0), hot(3, 4000.0)}));
    }
    const auto late = stored(lib, "Late");
    fileComesBack(lib, "Late");
    testing::writeFileAtRate(lib.root / "Contents" / "Late 44.wav", 44100);
    const auto result = save(lib, changes, "a cue edit and an answered conflict");
    checkPad(lib, "Twice", 1, 144000.0, "the answer lands");
    checkPad(lib, "Twice", 2, 96000.0, "the edit stays");
    checkPad(lib, "Twice", 3, 192000.0, "the answer lands");
    checkPad(lib, "Late 44", 1, 132300.0, "a guess that was right: both land");
    checkPad(lib, "Late 44", 3, 176400.0, "a guess that was right: both land");
    check(stored(lib, "Late") == late, "a guess that was wrong: neither is written");
    check(notesSay(result, notAsRead("Late")), "named: " + notesOf(result));
    check(result.leftAloneIds.size() == 2, "nothing else is left alone: " + notesOf(result));
}

// Sync Cue Points' look at both sides before Save (setCheckTargetAsRead) meets
// an Engine row whose rate nobody knows, beside a healthy track. Each plan
// copies one Engine row's cues onto another, so that both sides are read from
// this library as the look reads them; an Engine row is read the same way as
// the source of a sync onto rekordbox or OneLibrary. As the target, the
// summary says why in the rate's own words, never that the row is damaged. As
// the source, the one track is left alone and the save goes on: thrown from
// the look before Save, it failed the whole save, at every retry.
void lookBeforeSaveAtAnUnknownRate()
{
    const auto engineOnto = [](const Library &lib, const std::string &from, const std::string &to) {
        domain::SyncPlan plan;
        plan.kind = domain::SyncPlan::Kind::AOnly;
        plan.direction = domain::SyncPlan::Direction::ToB;
        plan.match.trackA = asRead(lib, from);
        plan.match.trackB = asRead(lib, to);
        plan.cuesToApply = plan.match.trackA.cues;
        auto change = std::make_shared<gui::SyncPlanChange>(QString(), lib.path(), plan, 1);
        change->setCheckTargetAsRead(true);
        return change;
    };
    const std::vector<Row> healthy = {{"Source", File::At48k, 48000.0, {{3, 96000.0}}},
                                      {"Healthy", File::At48k, 48000.0, {}}};
    {
        std::vector<Row> rows = healthy;
        rows.push_back({"Unknown", File::Missing, {}, {{1, 48000.0}}});
        const Library lib = makeLibrary("look_target", rows);
        const auto unknown = stored(lib, "Unknown");
        const auto change = engineOnto(lib, "Source", "Unknown");
        const auto result = save(lib, {change, engineOnto(lib, "Source", "Healthy")}, "a target at a rate nobody knows");
        checkPad(lib, "Healthy", 3, 96000.0, "the healthy track lands beside a target at a rate nobody knows");
        check(stored(lib, "Unknown") == unknown, "nothing of the target is written");
        check(result.leftAloneIds == QStringList{change->id()}, "the target is the one left alone: " + notesOf(result));
        check(notesSay(result, leftAlone("Unknown")), "the summary says why, in the rate's words: " + notesOf(result));
        check(!notesSay(result, {"damaged"}), "and does not call the row damaged: " + notesOf(result));
    }
    {
        std::vector<Row> rows = healthy;
        rows.push_back({"Unknown", File::Missing, {}, {{1, 48000.0}}});
        rows.push_back({"Onto", File::At48k, 48000.0, {}});
        const Library lib = makeLibrary("look_source", rows);
        const auto onto = stored(lib, "Onto");
        const auto change = engineOnto(lib, "Unknown", "Onto");
        const auto result = save(lib, {change, engineOnto(lib, "Source", "Healthy")}, "a source at a rate nobody knows");
        checkPad(lib, "Healthy", 3, 96000.0, "the healthy track lands beside a source at a rate nobody knows");
        check(stored(lib, "Onto") == onto, "nothing is written from a source at a rate nobody knows");
        check(result.leftAloneIds == QStringList{change->id()}, "the track is the one left alone: " + notesOf(result));
        check(notesSay(result, leftAlone("Unknown")), "the summary says why, in the rate's words: " + notesOf(result));
    }
}

gui::AddCueChange *addCue(const Library &lib, const std::string &title, int pad, double ms)
{
    return new gui::AddCueChange(QStringLiteral("engine"), lib.path(), QString::fromStdString(lib.id(title)), ms,
                                 QStringLiteral("hot"), pad, QStringLiteral("#00FF00"), QStringLiteral("New"), false, 0.0,
                                 QString::fromStdString(title));
}

// Behind a scratch copy of m.db, Add Cue reads the row again by itself.
void addCuesOnAScratchCopy()
{
    Library lib = makeLibrary("scratch", {{"Many", File::At48k, {}, {{1, 48000.0}}},
                                          {"Gone", File::Missing, {}, {{1, 48000.0}}},
                                          {"Song", File::Missing, 44100.0, {{1, 44100.0}}}});
    // An MP3 whose lead-in moves its cues, analysed.
    const fs::path mp3 = fs::path(SEABASS_AUDIO_FIXTURES) / "mp3-click" / "click-D-lame-44100.mp3";
    fs::copy_file(mp3, lib.root / "Contents" / "Song.mp3", fs::copy_options::overwrite_existing);
    check(testing::sqlExec(lib.db(), "UPDATE Track SET path = '../Contents/Song.mp3', filename = 'Song.mp3' WHERE id = "
                                         + lib.id("Song") + ";"),
          "an MP3");
    const auto gone = stored(lib, "Gone");
    application::CancellationToken token;
    gui::SaveContext ctx(token, application::NullProgressReporter::instance(), nullptr, {}, lib.path());
    auto &other = gui::sharedFormatWriteSession(ctx, "engine", lib.utf8(), 5000, "another change");
    check(other.usesScratch(), "the save writes a scratch copy, or this case proves nothing");
    for (int pad = 2; pad <= 8; ++pad) {
        for (const std::string title : {"Many", "Song"}) {
            std::unique_ptr<gui::AddCueChange> change(addCue(lib, title, pad, pad * 1000.0));
            check(change->apply(ctx).ok, "Add Cue on a scratch copy");
        }
    }
    std::unique_ptr<gui::AddCueChange> change(addCue(lib, "Gone", 2, 2000.0));
    const std::string refused = refusal([&] { (void)change->apply(ctx); });
    check(says(refused, leftAlone("Gone")), "a row nobody knows the rate of is refused: " + refused);
    check(!ctx.runFinishHooks(true).error, "the copy goes back");
    checkPad(lib, "Many", 1, 48000.0, "seven cues added: the one that was there");
    checkPad(lib, "Many", 2, 96000.0, "seven cues added");
    checkPad(lib, "Many", 8, 384000.0, "seven cues added");
    checkPad(lib, "Song", 1, 44100.0, "an analysed MP3: the cue that was there");
    check(stored(lib, "Gone") == gone, "nothing of the refused row is written");
}

// Row 1 of another stick's library, or of this one written anew, is another
// song (#626). What was staged for the file the page showed goes onto no
// other: not a cue, and not a sync onto a row that has no cues, which looks
// like any other row without cues. A row spelled in other letters is the
// same file, and a cue staged without a file is as before.
void rowIsAnotherSongNow()
{
    const auto shown = [](const Library &lib, const std::string &title, int pad, const std::string &file) {
        return std::make_shared<gui::AddCueChange>(
            QStringLiteral("engine"), lib.path(), QString::fromStdString(lib.id(title)), 1000.0, QStringLiteral("hot"), pad,
            QString(), QString(), false, 0.0, QStringLiteral("Shown"), QString::fromStdString(file));
    };
    const Library lib = makeLibrary("another_song", {{"Source", File::At48k, 48000.0, {{3, 96000.0}}},
                                                     {"Other", File::At48k, 48000.0, {{1, 48000.0}}},
                                                     {"Bare", File::At48k, 48000.0, {}},
                                                     {"Same", File::At48k, 48000.0, {}},
                                                     {"Untold", File::At48k, 48000.0, {}}});
    const auto other = stored(lib, "Other");
    const auto bare = stored(lib, "Bare");
    const std::string elsewhere = pathToUtf8(lib.root / "Contents" / "Shown.wav");
    domain::SyncPlan plan;
    plan.kind = domain::SyncPlan::Kind::AOnly;
    plan.direction = domain::SyncPlan::Direction::ToB;
    plan.match.trackA = asRead(lib, "Source");
    plan.match.trackB = asRead(lib, "Bare");
    plan.match.trackB.filePath = elsewhere;
    plan.cuesToApply = plan.match.trackA.cues;
    const auto sync = std::make_shared<gui::SyncPlanChange>(QString(), lib.path(), plan, 1);
    sync->setCheckTargetAsRead(true);
    const auto cue = shown(lib, "Other", 2, elsewhere);
    const auto result = save(lib,
                             {cue, sync, shown(lib, "Same", 2, pathToUtf8(lib.root / "Contents" / "SAME.wav")),
                              shown(lib, "Untold", 2, {})},
                             "a row that is another song now");
    check(stored(lib, "Other") == other, "Add Cue puts nothing onto another song's row");
    check(stored(lib, "Bare") == bare, "Sync puts nothing onto another song's row without cues");
    check(result.leftAloneIds == QStringList({cue->id(), sync->id()}) && result.notedIds == result.leftAloneIds,
          "those two are left alone: " + result.leftAloneIds.join(QStringLiteral(", ")).toStdString());
    check(notesSay(result, {"Not written", "names another file now", "choose anew"}),
          "the summary says why and what to do: " + notesOf(result));
    checkPad(lib, "Same", 2, 48000.0, "the same file in other letters gets its cue");
    checkPad(lib, "Untold", 2, 48000.0, "a cue staged without a file lands as before");
}

// A pad that was free on the page and has a cue at Save, set on a player
// meanwhile (#626): that one stays. A cue the page showed is replaced.
void padTakenSinceThePage()
{
    const Library lib = makeLibrary("pad_taken", {{"Taken", File::At48k, 48000.0, {{2, 96000.0}}},
                                                  {"Replace", File::At48k, 48000.0, {{2, 96000.0}}},
                                                  {"Free", File::At48k, 48000.0, {{1, 48000.0}}}});
    const auto taken = stored(lib, "Taken");
    const auto on = [&](const std::string &title, bool wasFree) {
        return std::make_shared<gui::AddCueChange>(
            QStringLiteral("engine"), lib.path(), QString::fromStdString(lib.id(title)), 3000.0, QStringLiteral("hot"), 2,
            QString(), QString(), false, 0.0, QString::fromStdString(title), QString(), wasFree);
    };
    const auto change = on("Taken", true);
    const auto result = save(lib, {change, on("Replace", false), on("Free", true)}, "a pad taken since the page");
    check(stored(lib, "Taken") == taken, "the cue set meanwhile stays");
    check(result.leftAloneIds == QStringList{change->id()} && change->notesWhyLeftAlone(), "that track is left alone");
    check(notesSay(result, {"\"Taken\" was left alone", "pad 2 now", "choose again"}),
          "the summary says why and what to do: " + notesOf(result));
    checkPad(lib, "Replace", 2, 144000.0, "a cue the page showed is replaced");
    checkPad(lib, "Free", 2, 144000.0, "a free pad gets its cue");
}

// Read from the app's catalog, scanned while the file could not be read.
void addCueAfterTheFileCameBack()
{
    const Library lib = makeLibrary("catalog", {{"Late", File::NotAudio, {}, {{1, 48000.0}}},
                                                {"Right", File::NotAudio, {}, {{1, 44100.0}}}});
    const auto late = stored(lib, "Late");
    (void)gui::LibraryCatalogCache::instance().tracksFor("engine", lib.utf8());
    fileComesBack(lib, "Late");
    testing::writeFileAtRate(lib.root / "Contents" / "Right.wav", 44100);
    const auto result = save(lib,
                             {std::shared_ptr<gui::PendingChange>(addCue(lib, "Late", 2, 2000.0)),
                              std::shared_ptr<gui::PendingChange>(addCue(lib, "Right", 2, 2000.0))},
                             "Add Cue after a scan at a guess");
    check(stored(lib, "Late") == late, "a guess that was wrong is not written back");
    check(notesSay(result, notAsRead("Late")), "named: " + notesOf(result));
    checkPad(lib, "Right", 1, 44100.0, "a guess that was right is");
    checkPad(lib, "Right", 2, 88200.0, "a guess that was right is");
}

// Restore Metadata writes the backup's cues with the row's own among them.
void restoreAfterTheFileCameBack()
{
    const Library lib = makeLibrary("restore", {{"Late", File::NotAudio, {}, {{1, 48000.0}}},
                                                {"Known", File::At48k, {}, {{1, 48000.0}}}});
    const auto late = stored(lib, "Late");
    std::vector<std::shared_ptr<gui::PendingChange>> changes;
    for (const std::string title : {"Late", "Known"}) {
        domain::MetadataRestoreProposal proposal;
        proposal.stickTrack = asRead(lib, title);
        proposal.stickTrack.catalogRows = {
            domain::CatalogRowRef{"engine", proposal.stickTrack.sourceId, proposal.stickTrack.cues}};
        proposal.cues = {hot(2, 2000.0)};
        proposal.cuesOffered = true;
        changes.push_back(std::make_shared<gui::RestoreMetadataChange>(
            QStringLiteral("engine"), lib.path(), QString::fromStdString(lib.id(title)), proposal));
    }
    fileComesBack(lib, "Late");
    const auto result = save(lib, changes, "Restore Metadata after a scan at a guess");
    check(stored(lib, "Late") == late, "its own cue is not written back at a guess");
    check(notesSay(result, notAsRead("Late")), "named: " + notesOf(result));
    checkPad(lib, "Known", 1, 48000.0, "Restore Metadata: the cue that was there");
    checkPad(lib, "Known", 2, 96000.0, "Restore Metadata");
}

// The backup's cue is within half a beat of the row's, read too late, and
// takes its place.
void restoreOfACueTheRowHas()
{
    const Library lib = makeLibrary("restore_same", {{"Late", File::NotAudio, {}, {{1, 120000.0}}},
                                                     {"Right", File::NotAudio, {}, {{1, 110250.0}}},
                                                     {"Known", File::At48k, {}, {{1, 120000.0}}}});
    const auto late = stored(lib, "Late");
    std::vector<std::shared_ptr<gui::PendingChange>> changes;
    for (const std::string title : {"Late", "Right", "Known"}) {
        domain::MetadataRestoreProposal proposal;
        proposal.stickTrack = asRead(lib, title);
        proposal.stickTrack.bpm = 120.0;
        proposal.stickTrack.catalogRows = {
            domain::CatalogRowRef{"engine", proposal.stickTrack.sourceId, proposal.stickTrack.cues}};
        proposal.cues = {hot(1, 2500.0), hot(2, 60000.0)};
        proposal.cuesToleranceMs = 250.0;
        proposal.cuesOffered = true;
        const auto written = proposal.cuesFor("engine", lib.id(title));
        check(std::any_of(written.begin(), written.end(), [&](const CuePoint &cue) {
                  return cue.hotCueNumber == 1 && std::fabs(cue.positionMs - proposal.stickTrack.cues.at(0).positionMs) < 0.01;
              }), title + ": the cue stays where the row has it, or this case proves nothing");
        changes.push_back(std::make_shared<gui::RestoreMetadataChange>(
            QStringLiteral("engine"), lib.path(), QString::fromStdString(lib.id(title)), proposal));
    }
    fileComesBack(lib, "Late");
    testing::writeFileAtRate(lib.root / "Contents" / "Right.wav", 44100);
    const auto result = save(lib, changes, "Restore Metadata of a cue the row has");
    check(stored(lib, "Late") == late, "the row is not written with a place read at a guess");
    check(notesSay(result, notAsRead("Late")), "named: " + notesOf(result));
    check(result.leftAloneIds.size() == 1, "nothing else is left alone: " + notesOf(result));
    checkPad(lib, "Right", 1, 110250.0, "a guess that was right: the cue that was there");
    checkPad(lib, "Right", 2, 2646000.0, "a guess that was right: the backup's");
    checkPad(lib, "Known", 1, 120000.0, "a rate that was known: the cue that was there");
    checkPad(lib, "Known", 2, 2880000.0, "a rate that was known: the backup's");
}

// Removing a cue places none: a row nobody knows the rate of loses its stray
// and the rest stays at its samples, colours and all.
void removeWithoutARate()
{
    const Library lib = makeLibrary("remove", {{"Stray", File::Missing, {}, {{1, 100.0}, {2, 96000.5}, {3, 480000.0}}},
                                               {"At zero", File::Missing, {}, {{1, 0.0}, {4, 123456.0}}},
                                               {"Late", File::NotAudio, {}, {{1, 100.0}, {2, 96000.0}}},
                                               {"Loop", File::Missing, {}, {{1, 100.0}, {2, 96000.0}}}});
    // The fourth has a loop on pad 5 and a main cue as well.
    const auto rowOfLoop = [&lib] { return *djinterop::engine::load_database(lib.utf8()).track_by_id(lib.ids.at("Loop")); };
    {
        djinterop::track row = rowOfLoop();
        row.set_loop_at(4, djinterop::loop{"L5", 200000.5, 296000.5, djinterop::engine::standard_pad_colors::pad_5});
        row.set_main_cue(48000.0);
    }
    std::vector<std::shared_ptr<gui::PendingChange>> changes;
    for (const std::string title : {"Stray", "At zero", "Late", "Loop"}) {
        changes.push_back(std::make_shared<gui::RemoveJunkCueChange>(lib.path(), asRead(lib, title), std::vector<CuePoint>{}));
    }
    fileComesBack(lib, "Late");
    const auto result = save(lib, changes, "strays out without a rate");
    checkPad(lib, "Stray", 1, std::nullopt, "a stray without a rate");
    checkPad(lib, "Stray", 2, 96000.5, "the cues that stay");
    checkPad(lib, "Stray", 3, 480000.0, "the cues that stay");
    checkPad(lib, "At zero", 1, std::nullopt, "a cue at 0:00 without a rate");
    checkPad(lib, "At zero", 4, 123456.0, "the cues that stay");
    checkPad(lib, "Late", 1, std::nullopt, "a file that came back");
    checkPad(lib, "Late", 2, 96000.0, "a file that came back");
    checkPad(lib, "Loop", 1, std::nullopt, "a stray beside a loop");
    checkPad(lib, "Loop", 2, 96000.0, "a stray beside a loop");
    const auto loop = rowOfLoop().loops().at(4);
    check(loop && std::fabs(loop->start_sample_offset - 200000.5) < 0.5 && std::fabs(loop->end_sample_offset - 296000.5) < 0.5,
          "the loop that stays, from " + (loop ? std::to_string(loop->start_sample_offset) : std::string("nothing")));
    const auto mainCue = rowOfLoop().main_cue();
    check(mainCue && std::fabs(*mainCue - 48000.0) < 0.5,
          "the main cue that stays, at " + (mainCue ? std::to_string(*mainCue) : std::string("nothing")));
    check(result.leftAloneIds.isEmpty(), "none is left alone: " + notesOf(result));
}

// Files as encoders make them, for a row without a rate of its own.
void realFiles()
{
    Library lib = makeLibrary("real", {{"MP3", File::Missing, {}, {{1, 48000.0}}},
                                       {"FLAC", File::Missing, {}, {{1, 48000.0}}},
                                       {"M4A", File::Missing, {}, {{1, 96000.0}}}});
    const std::map<std::string, std::pair<std::string, double>> files = {
        {"MP3", {"mp3-click/click-D-lame-48000.mp3", 48000.0}},
        {"FLAC", {"sample-rates/silence-48000.flac", 48000.0}},
        {"M4A", {"sample-rates/silence-96000.m4a", 96000.0}}};
    for (const auto &[title, file] : files) {
        const fs::path from = fs::path(SEABASS_AUDIO_FIXTURES) / file.first;
        const std::string name = title + pathToUtf8(from.extension());
        fs::copy_file(from, lib.root / "Contents" / name);
        check(testing::sqlExec(lib.db(), "UPDATE Track SET path = '../Contents/" + name + "', filename = '" + name
                                             + "' WHERE id = " + lib.id(title) + ";"),
              name);
    }
    std::vector<std::shared_ptr<gui::PendingChange>> changes;
    for (const auto &[title, file] : files) {
        changes.emplace_back(addCue(lib, title, 2, 20000.0));
    }
    const auto result = save(lib, changes, "Add Cue on real files");
    for (const auto &[title, file] : files) {
        checkPad(lib, title, 1, file.second, "the cue that was there");
        const auto added = sampleOf(lib, title, 2);
        // An MP3's lead-in is taken off: under 100 ms.
        check(added && std::fabs(*added - 20.0 * file.second) < 0.1 * file.second,
              title + ": the added cue is at " + (added ? std::to_string(*added) : "nothing") + ", " + notesOf(result));
    }
}

void copyToDuplicates()
{
    const Library lib = makeLibrary("copy", {{"Source", File::At48k, 48000.0, {{1, 48000.0}}},
                                             {"Target", File::At48k, {}, {}},
                                             {"Unknown target", File::Missing, {}, {}},
                                             {"Its sibling", File::At48k, {}, {}},
                                             {"Unknown source", File::NotAudio, {}, {{1, 48000.0}}},
                                             {"Its target", File::At48k, 48000.0, {}},
                                             {"Late source", File::NotAudio, {}, {{1, 48000.0}}},
                                             {"Late target", File::At48k, 48000.0, {}}});
    const auto copy = [&](const std::string &from, const std::vector<std::string> &to) {
        gui::DuplicatesCopyOp op;
        op.source = asRead(lib, from);
        for (const std::string &title : to) {
            op.targets.push_back(asRead(lib, title));
        }
        return std::make_shared<gui::CopyCuesChange>(QStringLiteral("engine"), lib.path(), QString::fromStdString(from + to[0]), op);
    };
    const std::vector<std::shared_ptr<gui::PendingChange>> changes = {
        copy("Late source", {"Late target"}), copy("Unknown source", {"Its target"}),
        copy("Source", {"Its sibling", "Unknown target"}), copy("Source", {"Target"})};
    fileComesBack(lib, "Late source");
    const auto result = save(lib, changes, "Copy to duplicates");
    checkPad(lib, "Target", 1, 48000.0, "one copy to a duplicate");
    checkPad(lib, "Its target", 1, std::nullopt, "cues of a source at an unknown rate are not handed on");
    checkPad(lib, "Its sibling", 1, std::nullopt, "a group with one unknown copy is left alone whole");
    checkPad(lib, "Unknown target", 1, std::nullopt, "and so is that copy");
    checkPad(lib, "Late target", 1, std::nullopt, "cues planned at the scan's guess are not handed on");
    check(notesSay(result, notAsRead("Late source")), "named: " + notesOf(result));
    check(result.leftAloneIds.size() == 3, "the three groups are the ones left alone");
    check(notesSay(result, leftAlone("Unknown source")) && notesSay(result, leftAlone("Unknown target")),
          "each named: " + notesOf(result));
}

std::shared_ptr<gui::PendingChange> cleanUp(const Library &lib, const std::string &keep, const std::string &drop)
{
    domain::DuplicateCleanupPlan plan;
    plan.survivor = asRead(lib, keep);
    plan.toRemove = {asRead(lib, drop)};
    plan.group.tracks = {plan.survivor, plan.toRemove[0]};
    plan.removedBy = {domain::SurvivorRule::Unbroken};
    plan.removedShiftMs = {0.0};
    plan.mergedCuesForSurvivor =
        domain::LocalRestorePlanner::mergeCues(plan.survivor.cues, plan.toRemove[0].cues);
    return std::make_shared<gui::CleanupGroupChange>(QStringLiteral("engine"), lib.path(), plan, 1);
}

void cleanUpGroups()
{
    // At the reader's guess "Same" has its one cue at one second, where the
    // kept copy has it; the survivor is what it was without it.
    const Library lib = makeLibrary("cleanup", {{"Keep 1", File::At48k, {}, {{1, 48000.0}}},
                                                {"Drop 1", File::At48k, 48000.0, {{2, 96000.0}}},
                                                {"Keep 2", File::At48k, 48000.0, {{1, 48000.0}}},
                                                {"Same", File::NotAudio, {}, {{1, 44100.0}}},
                                                {"Keep 3", File::At48k, 48000.0, {{1, 48000.0}}},
                                                {"Gives", File::NotAudio, {}, {{3, 44100.0}}},
                                                {"Keep 4", File::NotAudio, {}, {{1, 48000.0}}},
                                                {"Drop 4", File::At48k, 48000.0, {{2, 96000.0}}},
                                                {"Keep 5", File::NotAudio, {}, {{1, 48000.0}}},
                                                {"Drop 5", File::At48k, 48000.0, {}},
                                                {"Keep 6", File::At48k, 48000.0, {{1, 48000.0}}},
                                                {"Late copy", File::NotAudio, {}, {{3, 48000.0}}},
                                                {"Late keep", File::NotAudio, {}, {{1, 48000.0}}},
                                                {"Drop 7", File::At48k, 48000.0, {{2, 96000.0}}}});
    const auto keep3 = stored(lib, "Keep 3");
    const auto gives = stored(lib, "Gives");
    const auto keep4 = stored(lib, "Keep 4");
    const auto keep5 = stored(lib, "Keep 5");
    const auto keep6 = stored(lib, "Keep 6");
    const auto lateKeep = stored(lib, "Late keep");
    const std::vector<std::shared_ptr<gui::PendingChange>> changes = {
        cleanUp(lib, "Keep 6", "Late copy"), cleanUp(lib, "Late keep", "Drop 7"), cleanUp(lib, "Keep 3", "Gives"),
        cleanUp(lib, "Keep 4", "Drop 4"),    cleanUp(lib, "Keep 1", "Drop 1"),    cleanUp(lib, "Keep 2", "Same"),
        cleanUp(lib, "Keep 5", "Drop 5")};
    fileComesBack(lib, "Late copy");
    fileComesBack(lib, "Late keep");
    const auto result = save(lib, changes, "Clean Up");
    checkPad(lib, "Keep 1", 1, 48000.0, "Clean Up onto an unanalysed row: its own cue stays put");
    checkPad(lib, "Keep 1", 2, 96000.0, "Clean Up onto an unanalysed row: the removed copy's cue");
    check(!rowThere(lib, "Drop 1"), "and the copy is removed");
    check(!rowThere(lib, "Same"), "an unknown copy that gives no cue does not hold the group back: " + notesOf(result));
    checkPad(lib, "Keep 2", 1, 48000.0, "and changes nothing on the kept one");
    check(stored(lib, "Keep 3") == keep3 && rowThere(lib, "Gives") && stored(lib, "Gives") == gives,
          "an unknown copy that gives a cue: the group is left as it was");
    check(notesSay(result, leftAlone("Gives")), "named: " + notesOf(result));
    check(stored(lib, "Keep 4") == keep4 && rowThere(lib, "Drop 4"),
          "a kept copy at an unknown rate that would get a cue: the group is left as it was");
    check(notesSay(result, leftAlone("Keep 4")), "named: " + notesOf(result));
    check(stored(lib, "Keep 5") == keep5 && !rowThere(lib, "Drop 5"), "one that gets none goes through");
    check(stored(lib, "Keep 6") == keep6 && rowThere(lib, "Late copy"),
          "a copy whose cue was planned at the scan's guess: the group is left as it was");
    check(notesSay(result, notAsRead("Late copy")), "named: " + notesOf(result));
    check(stored(lib, "Late keep") == lateKeep && rowThere(lib, "Drop 7"),
          "a kept copy whose own cue was: the group is left as it was");
    check(notesSay(result, notAsRead("Late keep")), "named: " + notesOf(result));
    check(result.leftAloneIds.size() == 4, "four groups left alone");
}

// What the page showed for a row, a file, against what the row holds now, and
// how that is read (#626).
void rowsComparedByTheirFile()
{
    const auto cueFor = [](const Library &lib, const std::string &title) {
        return std::make_shared<gui::AddCueChange>(
            QStringLiteral("engine"), lib.path(), QString::fromStdString(lib.id(title)), 1000.0, QStringLiteral("hot"), 2,
            QString(), QString(), false, 0.0, QString::fromStdString(title),
            QString::fromStdString(pathToUtf8(lib.engine().parent_path() / "Contents" / (title + ".wav"))));
    };
    const auto setPath = [](const Library &lib, const std::string &title, const std::string &sqlValue) {
        check(testing::sqlExec(lib.db(), "UPDATE Track SET path = " + sqlValue + " WHERE id = " + lib.id(title) + ";"),
              "the row's path is set: " + sqlValue);
    };
    {
        // A row that has lost its path is not the file's any more.
        const Library lib = makeLibrary("no_path", {{"Empty", File::At48k, 48000.0, {}}, {"Null", File::At48k, 48000.0, {}}});
        setPath(lib, "Empty", "''");
        setPath(lib, "Null", "NULL");
        const auto empty = stored(lib, "Empty");
        const auto null = stored(lib, "Null");
        const auto one = cueFor(lib, "Empty");
        const auto two = cueFor(lib, "Null");
        const auto result = save(lib, {one, two}, "rows without a path");
        check(stored(lib, "Empty") == empty && stored(lib, "Null") == null, "no cue onto a row that names no file");
        check(result.leftAloneIds == QStringList({one->id(), two->id()}) && notesSay(result, {"names another file now"}),
              "and it is said: " + notesOf(result));
    }
    {
        // One path that is not UTF-8 does not take the look from the others.
        // Only Windows and macOS refuse to convert it.
        const Library lib = makeLibrary("bad_path", {{"Broken", File::At48k, 48000.0, {}},
                                                     {"Moved", File::At48k, 48000.0, {}},
                                                     {"Fine", File::At48k, 48000.0, {}}});
        setPath(lib, "Broken", "CAST(X'2E2E2F436F6E74656E74732FFFFE2E776176' AS TEXT)");
        setPath(lib, "Moved", "'../Contents/Another.wav'");
        const auto moved = stored(lib, "Moved");
        const auto change = cueFor(lib, "Moved");
        const auto result = save(lib, {change, cueFor(lib, "Fine")}, "a path that is not UTF-8 beside");
        check(stored(lib, "Moved") == moved && result.leftAloneIds == QStringList{change->id()},
              "the row of another file is still seen: " + notesOf(result));
        checkPad(lib, "Fine", 2, 48000.0, "and the row of its own file gets its cue");
    }
    {
        // A WAL m.db is read from the copy every reader shares.
        const Library lib = makeLibrary("wal_rows", {{"One", File::At48k, 48000.0, {}}});
        check(testing::sqlExec(lib.db(), "PRAGMA journal_mode = WAL;"), "m.db is in WAL mode");
        int copies = 0;
        int afterTheFirst = 0;
        infrastructure::StickReadSnapshots::copyHookForTesting() = [&] { ++copies; };
        for (int saves = 0; saves < 2; ++saves) {
            application::CancellationToken token;
            gui::SaveContext ctx(token, application::NullProgressReporter::instance(), nullptr, QString(), lib.path());
            const auto files = gui::filesNamedNow(ctx, "engine", lib.utf8(), gui::NumbersOf::EveryRow);
            check(files.size() == 1 && files.front().second == pathToUtf8(lib.root / "Contents" / "One.wav"), "its rows are read");
            afterTheFirst = saves == 0 ? copies : afterTheFirst;
        }
        infrastructure::StickReadSnapshots::copyHookForTesting() = nullptr;
        check(afterTheFirst > 0 && copies == afterTheFirst,
              "two looks at an unchanged m.db share one copy, taken: " + std::to_string(copies));
    }
#ifndef _WIN32
    {
        // The audits name a file with every link on the way resolved, a row
        // is joined as it is written: the same file all the same.
        Library lib = makeLibrary("linked", {{"No rate", File::At48k, {}, {}}, {"Elsewhere", File::At48k, {}, {}}});
        const fs::path real = lib.root;
        lib.root = real.parent_path() / "seabass_engine_cue_rate_linked_by";
        fs::remove(lib.root);
        fs::create_directory_symlink(real, lib.root);
        const auto audit = infrastructure::engine::auditSampleRates(lib.utf8(), [](const std::string &) { return 48000.0; });
        check(audit.missing.size() == 2, "the audit finds both: " + audit.error);
        std::vector<std::shared_ptr<gui::PendingChange>> repairs;
        QString other;
        for (const auto &entry : audit.missing) {
            repairs.push_back(std::make_shared<gui::FillSampleRateChange>(lib.path(), entry, 1));
            if (entry.trackId == lib.ids.at("Elsewhere")) {
                other = repairs.back()->id();
            }
        }
        setPath(lib, "Elsewhere", "'../Contents/Another.wav'");
        const auto before = stored(lib, "No rate");
        const auto elsewhere = stored(lib, "Elsewhere");
        const auto result = save(lib, repairs, "sample rates through a link");
        check(result.leftAloneIds == QStringList{other} && stored(lib, "Elsewhere") == elsewhere,
              "only the row of another file is left alone: " + notesOf(result));
        check(stored(lib, "No rate") != before, "the other one gets its rate");
        fs::remove(lib.root);
    }
#endif
}

// rekordbox or Engine DJ wrote the library anew on the same stick while Clean
// Up was open: a number of the group, of the kept copy or of the removed one,
// is another song's now (#626). Nothing of the group is written.
void cleanUpOfRenumberedRows()
{
    for (const std::string renumbered : {"Drop", "Keep"}) {
        const Library lib = makeLibrary("renumbered_" + renumbered, {{"Keep", File::At48k, 48000.0, {{1, 48000.0}}},
                                                                     {"Drop", File::At48k, 48000.0, {{1, 48000.0}}},
                                                                     {"Third", File::At48k, 48000.0, {}}});
        const auto change = cleanUp(lib, "Keep", "Drop");
        check(testing::sqlExec(lib.db(), "UPDATE Track SET title = 'Third', path = '../Contents/Third again.wav' WHERE id = "
                                             + lib.id(renumbered) + ";"),
              "the number is another song's");
        const auto before = testing::dumpDatabase(lib.db());
        const auto result = save(lib, {change}, "Clean Up, " + renumbered + " renumbered");
        const auto diffs = testing::differences(before, testing::dumpDatabase(lib.db()));
        testing::printDifferences(diffs);
        check(diffs.empty(), renumbered + " is another song now: no row and no playlist is touched");
        check(result.leftAloneIds == QStringList{change->id()} && notesSay(result, {"Not written", "names another file now", "choose anew"}),
              "and it is said, with what to do: " + notesOf(result));
    }
}

// The same for Library Health's Repair, which takes the broken row out.
void repairOfRenumberedRows()
{
    for (const std::string renumbered : {"Broken", "Kept"}) {
        const Library lib = makeLibrary("repair_renumbered_" + renumbered, {{"Kept", File::At48k, 48000.0, {}},
                                                                            {"Broken", File::Missing, 48000.0, {}}});
        domain::LibraryConsistencyIssue issue;
        issue.kind = domain::LibraryConsistencyIssue::Kind::Repairable;
        issue.survivor = asRead(lib, "Kept");
        issue.brokenGroup = {asRead(lib, "Broken")};
        const auto change = std::make_shared<gui::RepairIssueChange>(lib.path(), issue, 1);
        check(testing::sqlExec(lib.db(), "UPDATE Track SET title = 'Third', path = '../Contents/Third.wav' WHERE id = "
                                             + lib.id(renumbered) + ";"),
              "the number is another song's");
        const auto before = testing::dumpDatabase(lib.db());
        const auto result = save(lib, {change}, "Repair, " + renumbered + " renumbered");
        const auto diffs = testing::differences(before, testing::dumpDatabase(lib.db()));
        testing::printDifferences(diffs);
        check(diffs.empty(), renumbered + " is another song now: nothing is repaired");
        check(result.leftAloneIds == QStringList{change->id()} && notesSay(result, {"Not written", "names another file now", "choose anew"}),
              "and it is said, with what to do: " + notesOf(result));
    }
}

// Goes by the numbers of a file's rows, and writes nothing.
class RowsOnly : public gui::PendingChange
{
public:
    RowsOnly(QString id, Track track, QString pioneer) : m_id(std::move(id)), m_track(std::move(track)), m_pioneer(std::move(pioneer)) {}
    QString id() const override { return m_id; }
    QString description() const override { return QString::fromStdString(m_track.title); }
    QString unit() const override { return QStringLiteral("tracks"); }
    QStringList formatsTouched() const override { return {}; }
    std::vector<NumberedRow> rowsByNumber() const override
    {
        return gui::numberedRowsOf(m_track, QStringLiteral("rekordbox"), m_pioneer);
    }
    gui::ChangeOutcome apply(gui::SaveContext &) override { return gui::ChangeOutcome::success(); }

private:
    QString m_id;
    Track m_track;
    QString m_pioneer;
};

// Every file of a real stick, as a page folds it from the three libraries:
// Engine's paths are relative and its numbers its own, some files are in one
// library only, and no file is there. None of them is another song (#626).
void everyRowOfARealStick(const fs::path &fixture)
{
    const auto stick = testing::makeEngineChangeStick(fixture, "seabass_engine_cue_rate_real_rows");
    std::vector<Track> rows;
    for (const auto &[format, path] : {std::pair{std::string("rekordbox"), stick.pioneer},
                                       {std::string("onelibrary"), stick.pioneer}, {std::string("engine"), stick.engine}}) {
        for (const Track &track : gui::LibraryCatalogCache::instance().tracksFor(format, pathToUtf8(path))) {
            rows.push_back(track);
        }
    }
    std::vector<std::shared_ptr<gui::PendingChange>> changes;
    int inAll = 0;
    int inOne = 0;
    int inAllAt = -1;
    std::string engineRow;
    for (const Track &file : application::collapseCatalogRows(rows)) {
        const std::string engine = domain::rowIdIn(file, "engine");
        const std::string rekordbox = domain::rowIdIn(file, "rekordbox");
        if (!engine.empty() && !rekordbox.empty() && !domain::rowIdIn(file, "onelibrary").empty() && engine != rekordbox) {
            ++inAll;
            inAllAt = static_cast<int>(changes.size());
            engineRow = engine;
        }
        inOne += file.catalogRows.size() == 1 ? 1 : 0;
        changes.push_back(std::make_shared<RowsOnly>(QString::number(changes.size()), file, stick.pioneerPath()));
    }
    check(inAll > 0 && inOne > 0, "files in all three under other numbers: " + std::to_string(inAll) + ", in one only: "
                                      + std::to_string(inOne));
    auto result = testing::saveChanges(changes, stick.pioneerPath(), stick.enginePath());
    check(result.error.isEmpty() && result.leftAloneIds.isEmpty() && result.appliedIds.size() == static_cast<int>(changes.size()),
          "no row of the stick as it was read is another song's: " + result.leftAloneIds.join(' ').toStdString() + " "
              + notesOf(result));
    if (inAllAt < 0) {
        return;
    }
    check(testing::sqlExec(stick.db, "UPDATE Track SET path = '../Contents/another-song.mp3' WHERE id = " + engineRow + ";"),
          "one number of Engine's is another song's");
    result = testing::saveChanges(changes, stick.pioneerPath(), stick.enginePath());
    check(result.leftAloneIds == QStringList{QString::number(inAllAt)}, "that file alone is left: " + notesOf(result));
}

// A player set a pad on a copy read at a guess, after the group was
// chosen: removing the copy as one that gives no cue would take the pad
// with it (#424). Read at the guess both times; and at the guess when
// chosen, at its file's rate now.
void padSetSinceChosen(const Library &lib, const std::string &title, int pad, double offset)
{
    auto db = djinterop::engine::load_database(lib.utf8());
    auto track = db.track_by_id(lib.ids.at(title));
    auto snapshot = track->snapshot();
    snapshot.hot_cues[pad - 1] =
        djinterop::hot_cue{"P" + std::to_string(pad), offset, djinterop::engine::standard_pad_colors::pad_1};
    track->update(snapshot);
}

void cleanUpGuessedCopyGotAPad()
{
    const Library lib = makeLibrary("cleanup-pad", {{"Keep A", File::At48k, 48000.0, {{1, 48000.0}}},
                                                    {"Guessed pad", File::NotAudio, {}, {{1, 44100.0}}},
                                                    {"Keep B", File::At48k, 48000.0, {{1, 48000.0}}},
                                                    {"Back with pad", File::NotAudio, {}, {{1, 44100.0}}},
                                                    {"Keep C", File::At48k, 48000.0, {{1, 48000.0}}},
                                                    {"Guessed same", File::NotAudio, {}, {{1, 44100.0}}}});
    const auto keepA = stored(lib, "Keep A");
    const auto keepB = stored(lib, "Keep B");
    const std::vector<std::shared_ptr<gui::PendingChange>> changes = {
        cleanUp(lib, "Keep A", "Guessed pad"), cleanUp(lib, "Keep B", "Back with pad"),
        cleanUp(lib, "Keep C", "Guessed same")};
    padSetSinceChosen(lib, "Guessed pad", 4, 88200.0);
    padSetSinceChosen(lib, "Back with pad", 4, 96000.0);
    fileComesBack(lib, "Back with pad");
    const auto result = save(lib, changes, "Clean Up after a pad was set");
    const std::vector<std::string> changedWords = {"changed on the stick after you chose this"};
    check(rowThere(lib, "Guessed pad") && stored(lib, "Keep A") == keepA,
          "a copy at a guess that got a pad since: its row stays: " + notesOf(result));
    check(notesSay(result, {"Guessed pad was left alone", changedWords[0]}), "named as changed: " + notesOf(result));
    check(rowThere(lib, "Back with pad") && stored(lib, "Keep B") == keepB,
          "one whose file came back with a pad since: its row stays: " + notesOf(result));
    check(notesSay(result, {"Back with pad was left alone", changedWords[0]}), "named as changed: " + notesOf(result));
    check(!rowThere(lib, "Guessed same"), "one at a guess that nobody touched still goes: " + notesOf(result));
    checkPad(lib, "Keep C", 1, 48000.0, "and the kept one is as it was");
}

void repair()
{
    const Library lib = makeLibrary("repair", {{"Kept 1", File::At48k, 48000.0, {{1, 48000.0}}},
                                               {"Broken 1", File::Missing, {}, {{1, 44100.0}}},
                                               {"Kept 2", File::At48k, 48000.0, {}},
                                               {"Broken 2", File::Missing, {}, {{2, 44100.0}}},
                                               {"Kept 3", File::At48k, {}, {}},
                                               {"Broken 3", File::Missing, 48000.0, {{2, 48000.0}}},
                                               {"Kept 4", File::At48k, 48000.0, {}},
                                               {"Late broken", File::Missing, {}, {{2, 48000.0}}}});
    const auto issueOf = [&](const std::string &kept, const std::string &broken, bool gives) {
        domain::LibraryConsistencyIssue issue;
        issue.kind = domain::LibraryConsistencyIssue::Kind::Repairable;
        issue.survivor = asRead(lib, kept);
        issue.brokenGroup = {asRead(lib, broken)};
        if (gives) {
            issue.survivorCues = issue.brokenGroup[0].cues;
            issue.survivorCuesFrom = issue.brokenGroup[0].sourceId;
        }
        return std::make_shared<gui::RepairIssueChange>(lib.path(), issue, 1);
    };
    const auto kept2 = stored(lib, "Kept 2");
    const auto kept4 = stored(lib, "Kept 4");
    const std::vector<std::shared_ptr<gui::PendingChange>> changes = {
        issueOf("Kept 4", "Late broken", true), issueOf("Kept 2", "Broken 2", true),
        issueOf("Kept 1", "Broken 1", false), issueOf("Kept 3", "Broken 3", true)};
    fileComesBack(lib, "Late broken");
    const auto result = save(lib, changes, "Repair");
    check(!rowThere(lib, "Broken 1"), "a broken row at an unknown rate that gives no cue is repaired: " + notesOf(result));
    checkPad(lib, "Kept 1", 1, 48000.0, "Repair");
    check(rowThere(lib, "Broken 2") && stored(lib, "Kept 2") == kept2, "one whose cues would be written is left alone");
    check(notesSay(result, leftAlone("Broken 2")), "named: " + notesOf(result));
    checkPad(lib, "Kept 3", 2, 48000.0, "Repair onto an unanalysed row");
    check(rowThere(lib, "Late broken") && stored(lib, "Kept 4") == kept4, "one whose file came back is left alone");
    check(notesSay(result, {"\"Late broken\" was left as it was", "the file is there again"}), "named: " + notesOf(result));
}

// The groups the page offers are folded from every library's rows; what is
// known of a row's cues has to come through that.
void cleanUpFoldedRows()
{
    const Library lib = makeLibrary("folded", {{"Keep", File::At48k, 48000.0, {{1, 48000.0}}},
                                               {"Late copy", File::NotAudio, {}, {{3, 48000.0}}},
                                               {"Keep 2", File::At48k, 48000.0, {{1, 48000.0}}},
                                               {"Known copy", File::At48k, {}, {{3, 48000.0}}}});
    const auto keep = stored(lib, "Keep");
    std::vector<std::shared_ptr<gui::PendingChange>> changes;
    for (const auto &[kept, dropped] : std::vector<std::pair<std::string, std::string>>{{"Keep", "Late copy"},
                                                                                        {"Keep 2", "Known copy"}}) {
        const std::vector<Track> files = application::collapseCatalogRows({asRead(lib, kept), asRead(lib, dropped)});
        check(files.size() == 2 && files[1].catalogRows.size() == 1, "two files, each with its row");
        domain::DuplicateCleanupPlan plan;
        plan.survivor = files.at(0);
        plan.toRemove = {files.at(1)};
        plan.group.tracks = files;
        plan.removedBy = {domain::SurvivorRule::Unbroken};
        plan.removedShiftMs = {0.0};
        plan.mergedCuesForSurvivor = domain::LocalRestorePlanner::mergeCues(files[0].cues, files[1].cues);
        changes.push_back(std::make_shared<gui::CleanupGroupChange>(QStringLiteral("engine"), lib.path(), plan, 1));
    }
    fileComesBack(lib, "Late copy");
    const auto result = save(lib, changes, "Clean Up of folded rows");
    check(stored(lib, "Keep") == keep && rowThere(lib, "Late copy"), "cues read at a wrong guess: left as it was");
    check(notesSay(result, notAsRead("Late copy")), "named: " + notesOf(result));
    checkPad(lib, "Keep 2", 3, 48000.0, "one read at its file's rate goes through");
    check(!rowThere(lib, "Known copy"), "one read at its file's rate goes through");
}

std::map<std::string, std::string> bytesUnder(const fs::path &root)
{
    std::map<std::string, std::string> files;
    for (const auto &entry : fs::recursive_directory_iterator(root)) {
        const std::string name = pathToUtf8(entry.path().filename());
        // SQLite's own: the index of the log, and a log that holds nothing.
        const auto endsWith = [&](const std::string &end) {
            return name.size() >= end.size() && name.compare(name.size() - end.size(), end.size(), end) == 0;
        };
        if (entry.is_regular_file() && !endsWith("-shm") && !(endsWith("-wal") && entry.file_size() == 0)) {
            files[pathToGenericUtf8(fs::relative(entry.path(), root))] = testing::fileBytes(entry.path());
        }
    }
    return files;
}

// A cue read at a guess goes into no library of rekordbox's either.
template<class Cue>
bool placedAtAGuess(Cue &cue, const fs::path &file)
{
    if constexpr (requires { cue.guessedRateOf; }) {
        cue.guessedRateOf = pathToUtf8(file);
        return true;
    }
    return false;
}

void noGuessIntoRekordbox(const fs::path &fixture)
{
    for (const std::uint32_t rate : {48000u, 44100u}) {
        for (const std::string format : {"rekordbox", "onelibrary"}) {
            const std::string what = format + " at " + std::to_string(rate) + " Hz";
            const auto stick = testing::makeEngineChangeStick(fixture, "seabass_engine_cue_rate_guess");
            const auto tracks = gui::LibraryCatalogCache::instance().tracksFor(format, pathToUtf8(stick.pioneer));
            const auto track = std::find_if(tracks.begin(), tracks.end(), [](const Track &t) {
                return !t.cues.empty() && !t.cuesDamaged && !t.title.empty()
                    && std::none_of(t.cues.begin(), t.cues.end(), [](const CuePoint &cue) { return cue.hotCueNumber == 7; });
            });
            if (track == tracks.end()) {
                check(false, what + ": the fixture has a track with cues");
                continue;
            }
            const fs::path file = stick.root / "Contents" / "guessed.wav";
            testing::writeFileAtRate(file, rate);
            domain::MetadataRestoreProposal proposal;
            proposal.stickTrack = *track;
            proposal.stickTrack.catalogRows = {domain::CatalogRowRef{format, track->sourceId, track->cues}};
            proposal.stickTrack.catalogRows[0].analysisFile = track->analysisFile;
            proposal.cues = track->cues;
            proposal.cues.push_back(hot(7, 54321.0));
            proposal.cuesOffered = true;
            check(placedAtAGuess(proposal.cues.back(), file), what + ": a cue says it was placed at a guess");
            const auto before = bytesUnder(stick.pioneer);
            const auto result = testing::saveChanges(
                {std::make_shared<gui::RestoreMetadataChange>(QString::fromStdString(format), stick.pioneerPath(),
                                                              QString::fromStdString(track->sourceId), proposal)},
                stick.pioneerPath(), {});
            check(result.error.isEmpty() && !result.rolledBack, what + ": the save goes through, " + notesOf(result));
            const bool same = bytesUnder(stick.pioneer) == before;
            check(same == (rate == 48000), what + (same ? ": nothing is written" : ": it is written"));
            check(notesSay(result, notAsRead(track->title)) == (rate == 48000), what + ": named, " + notesOf(result));
        }
    }
}

// Clean Up of a file that rekordbox, OneLibrary and Engine list: Engine's
// row is refused, and rekordbox's two libraries stay byte for byte.
void otherLibrariesStayWhole(const fs::path &fixture)
{
    for (const bool known : {true, false}) {
        const std::string what = known ? "a rate for Engine's rows" : "Engine's rows as they are";
        const auto stick = testing::makeEngineChangeStick(fixture, "seabass_engine_cue_rate_libraries");
        testing::levelImportCounter(stick);
        // Two rows without a rate, without cues, and without a file.
        std::vector<Track> engine;
        for (const Track &track : LibdjinteropEngineReader(stick.engineUtf8()).readTracks()) {
            if (engine.size() < 2 && track.cueRateUnverified && track.cues.empty() && !track.cuesDamaged
                && track.streamingSource.empty() && !track.title.empty()) {
                engine.push_back(track);
            }
        }
        std::vector<Track> pair;
        infrastructure::rekordbox::KaitaiRekordboxReader rekordbox(pathToUtf8(stick.pioneer));
        for (const Track &track : rekordbox.readAll()) {
            if (pair.size() < 2 && !track.filePath.empty() && (!pair.empty() || !track.cues.empty())) {
                pair.push_back(track);
            }
        }
        if (engine.size() < 2 || pair.size() < 2) {
            check(false, "the fixture has two such rows in each library");
            return;
        }
        // Engine's rows made those of the pair's own files, as a scan folds
        // them: a row that names another song's file is left alone (#626).
        for (std::size_t i = 0; i < 2; ++i) {
            const std::string path = "../" + pathToGenericUtf8(pathFromUtf8(pair[i].filePath).lexically_relative(stick.root));
            check(testing::sqlExec(stick.db, "UPDATE Track SET path = '../Contents/not-of-the-pair-" + std::to_string(i)
                                                 + ".mp3' WHERE path = '" + path + "' AND id <> " + engine[i].sourceId + ";")
                      && testing::sqlExec(stick.db, "UPDATE Track SET path = '" + path + "' WHERE id = " + engine[i].sourceId + ";"),
                  what + ": Engine's row is given the file " + path);
        }
        if (known) {
            testing::giveRowsASampleRate(stick.engine);
        }
        // The copy that goes holds a pad on Engine's row that the kept row
        // lacks, so the clean-up has a cue to carry onto Engine's kept row.
        // Set after the rate: a row with a trackData of its own keeps it.
        {
            auto db = djinterop::engine::load_database(stick.engineUtf8());
            auto row = db.track_by_id(std::stoll(engine[1].sourceId));
            auto snapshot = row->snapshot();
            snapshot.hot_cues[4] =
                djinterop::hot_cue{"P5", 9876.0 * 44.1, djinterop::engine::standard_pad_colors::pad_5};
            row->update(snapshot);
        }
        // Engine's rows as the scan reads them now.
        for (const Track &track : LibdjinteropEngineReader(stick.engineUtf8()).readTracks()) {
            for (Track &row : engine) {
                if (row.sourceId == track.sourceId) {
                    row = track;
                }
            }
        }
        // Each row as the scan would fold it: its cues, rating and comment
        // as its catalog holds them, so the look at the stick before Save
        // finds nothing changed since (#424).
        using domain::CatalogRowRef;
        const auto rowRef = [](const std::string &format, const Track &track) {
            CatalogRowRef ref{format, track.sourceId, track.cues};
            ref.cueRateUnverified = track.cueRateUnverified;
            ref.annotation = domain::TrackAnnotation{track.rating, track.comment};
            return ref;
        };
        pair[0].catalogRows = {rowRef("rekordbox", pair[0]), rowRef("engine", engine[0])};
        pair[1].catalogRows = {rowRef("rekordbox", pair[1]), rowRef("engine", engine[1])};
        domain::DuplicateCleanupPlan plan;
        plan.group.tracks = pair;
        plan.survivor = pair[0];
        plan.toRemove = {pair[1]};
        plan.mergedCuesForSurvivor = pair[0].cues;
        plan.mergedCuesForSurvivor.push_back(memory(13579.0));

        const auto pioneer = bytesUnder(stick.pioneer);
        const auto database = testing::dumpDatabase(stick.db);
        const auto result = testing::saveChanges(
            {std::make_shared<gui::CleanupGroupChange>(QStringLiteral("rekordbox"), stick.pioneerPath(), plan, 1)},
            stick.pioneerPath(), stick.enginePath());
        check(result.error.isEmpty() && !result.rolledBack, what + ": the save goes through, " + notesOf(result));
        if (known) {
            check(bytesUnder(stick.pioneer) != pioneer, what + ": the clean-up does write rekordbox's libraries");
            continue;
        }
        check(bytesUnder(stick.pioneer) == pioneer, what + ": rekordbox and OneLibrary stay byte for byte");
        const auto differ = testing::differences(database, testing::dumpDatabase(stick.db));
        testing::printDifferences(differ);
        check(differ.empty(), what + ": and Engine");
        // The copy that goes is named: its pad has no rate to be placed by.
        check(notesSay(result, leftAlone(pair[1].title)), what + ": the track is named, " + notesOf(result));
    }
}

template<class Result>
std::vector<std::string> withoutRate(const Result &result)
{
    if constexpr (requires { result.cuesLeftWithoutRate; }) {
        return result.cuesLeftWithoutRate;
    }
    return {};
}

void createLibrary()
{
    const fs::path root = testing::scratchRoot() / "seabass_engine_cue_rate_create";
    fs::remove_all(root);
    testing::writeFileAtRate(root / "Contents" / "There.wav", 48000);
    std::vector<Track> tracks;
    for (const std::string title : {"There", "Gone"}) {
        Track track;
        track.sourceId = std::to_string(tracks.size() + 1);
        track.format = "rekordbox";
        track.title = title;
        track.artist = "Artist";
        track.durationSeconds = 200.0;
        track.filePath = pathToUtf8(root / "Contents" / (title + ".wav"));
        track.cues = {hot(1, 1000.0)};
        tracks.push_back(track);
    }
    Library lib;
    lib.root = root;
    const auto result = infrastructure::engine::EngineLibraryCreator::create(
        lib.utf8(), tracks, infrastructure::engine::EngineSchemaGeneration::V3, {});
    check(result.errorMessage.empty() && result.tracksCreated == 2, "both tracks are created: " + result.errorMessage);
    for (const auto &row : testing::sqlRows(lib.db(), "SELECT title, id FROM Track;")) {
        lib.ids[row[0]] = std::stoll(row[1]);
    }
    if (lib.ids.size() != 2) {
        return;
    }
    checkPad(lib, "There", 1, 48000.0, "Create Engine Library");
    checkPad(lib, "Gone", 1, std::nullopt, "Create Engine Library places no cue at a guess");
    check(withoutRate(result) == std::vector<std::string>{"Gone"}, "and names the track");
}

// ---- seabass-cli -----------------------------------------------------

void cliCopiesBetweenDuplicates()
{
    // Two copies of one song each: same artist, title and length, the same bytes.
    Library lib = makeLibrary("cli", {{"A unknown", File::NotAudio, {}, {{1, 48000.0}}, "a1"},
                                      {"A copy", File::NotAudio, {}, {}, "a2"},
                                      {"B source", File::At48k, 48000.0, {{1, 48000.0}}, "b1"},
                                      {"B copy", File::At48k, {}, {}, "b2"},
                                      {"C source", File::At48k, 48000.0, {{1, 48000.0}}, "c1"},
                                      {"C copy", File::At48k, 48000.0, {}, "c2"}});
    check(testing::sqlExec(lib.db(), "UPDATE PerformanceData SET trackData = x'" + hex(zlibBlob(std::string(44, '\1')).substr(0, 9))
                                         + "' WHERE trackId = " + lib.id("C source") + ";"),
          "a source with damaged trackData");
    for (const char group : {'A', 'B', 'C'}) {
        check(testing::sqlExec(lib.db(), std::string("UPDATE Track SET title = 'Song ") + group + "' WHERE title LIKE '"
                                             + group + " %';"),
              "two copies of one title");
    }
    QProcessEnvironment environment = QProcessEnvironment::systemEnvironment();
    environment.insert(QStringLiteral("SEABASS_IGNORE_REMOVABLE_MEDIA"), QStringLiteral("1"));
    QProcess cli;
    cli.setProcessEnvironment(environment);
    cli.setProcessChannelMode(QProcess::MergedChannels);
    cli.start(QString::fromUtf8(SEABASS_CLI),
              {QStringLiteral("scan"), QStringLiteral("--auto"), QStringLiteral("--engine"), lib.path()});
    const bool finished = cli.waitForFinished(tests::HangLimitMs);
    const std::string said = cli.readAll().toStdString();
    check(finished && cli.exitStatus() == QProcess::NormalExit && cli.exitCode() == 0, "seabass-cli scan exits 0: " + said);
    checkPad(lib, "B copy", 1, 48000.0, "seabass-cli scan");
    checkPad(lib, "C copy", 1, 48000.0, "seabass-cli scan, a source with damaged trackData");
    checkPad(lib, "A copy", 1, std::nullopt, "seabass-cli scan hands on no cue at a guess");
    check(says(said, leftAlone("Song A")), "and names the track: " + said);
}

// seabass-cli sync's look at the Engine rows nobody knows the rate of,
// made before anything is backed up or written, on a stick whose m.db is
// in WAL mode (#467): it reads m.db from a copy, and leaves no -wal or
// -shm beside it. Every row is made one without a rate (no trackData, no
// audio in the fixture), so the look leaves every track alone and nothing
// is written: what is beside m.db afterwards is the look's.
void cliSyncLooksAtAWalDatabaseFromACopy(const fs::path &fixture)
{
    const fs::path root = testing::scratchRoot() / "seabass_engine_cue_rate_cli_wal";
    fs::remove_all(root);
    fs::create_directories(root);
    fs::copy(fixture, root, fs::copy_options::recursive);
    const std::string db = pathToUtf8(root / "engine" / "Database2" / "m.db");
    const auto beside = [&db]() {
        std::string found;
        for (const char *suffix : {"-wal", "-shm", "-journal"}) {
            std::error_code ec;
            if (fs::exists(pathFromUtf8(db + suffix), ec)) {
                found += std::string(" m.db") + suffix;
            }
        }
        return found;
    };
    check(testing::sqlExec(db, "UPDATE PerformanceData SET trackData = NULL;"), "cli wal: no row holds its rate");
    check(testing::sqlExec(db, "PRAGMA journal_mode=WAL;") && beside().empty(),
          "cli wal: the m.db is in WAL mode, nothing beside it");
    QProcessEnvironment environment = QProcessEnvironment::systemEnvironment();
    environment.insert(QStringLiteral("SEABASS_IGNORE_REMOVABLE_MEDIA"), QStringLiteral("1"));
    QProcess cli;
    cli.setProcessEnvironment(environment);
    cli.setProcessChannelMode(QProcess::MergedChannels);
    cli.setStandardInputFile(QProcess::nullDevice());
    cli.start(QString::fromUtf8(SEABASS_CLI),
              {QStringLiteral("sync"), QStringLiteral("--auto"), QStringLiteral("--rekordbox"),
               gui::pathToQString(root / "rekordbox"), QStringLiteral("--engine"), gui::pathToQString(root / "engine")});
    const bool finished = cli.waitForFinished(tests::HangLimitMs);
    const std::string said = cli.readAll().toStdString();
    check(finished && cli.exitStatus() == QProcess::NormalExit && cli.exitCode() == 0, "cli wal: sync exits 0: " + said);
    check(said.find("Engine's library does not hold its sample rate") != std::string::npos
              && said.find("synced ") == std::string::npos,
          "cli wal: the look leaves the tracks alone and nothing is synced, or this case proves nothing: " + said);
    check(beside().empty(), "cli wal: nothing beside m.db after the sync's look:" + beside());
    check(testing::sqlExec(db, "PRAGMA journal_mode=DELETE;"), "cli wal: the m.db back out of WAL mode");
}

void printBlobs()
{
    const Library lib = makeLibrary("blobs", {{"Analysed", File::At48k, 44100.0, {{1, 1234.5}}}});
    LibdjinteropEngineCueWriter writer(lib.utf8());
    CuePoint loop = hot(4, 1234.567);
    loop.isLoop = true;
    loop.loopEndMs = 4321.987;
    writer.writeHotCues(lib.id("Analysed"), {hot(1, 1000.0), hot(2, 61234.567), loop, memory(33.3)});
    for (const std::string column : {"trackData", "quickCues", "loops", "beatData", "overviewWaveFormData"}) {
        std::cout << column << " " << blob(lib, "Analysed", column) << "\n";
    }
}

}  // namespace

int main(int argc, char **argv)
{
    QCoreApplication app(argc, argv);
    if (argc == 2 && std::string(argv[1]) == "--blobs") {
        printBlobs();
        return 0;
    }
    if (argc != 2) {
        std::cerr << "usage: engine_cue_rate_test <tests/fixtures/anonymized_library> | --blobs\n";
        return 2;
    }
    const fs::path fixture = pathFromUtf8(argv[1]);
    const std::vector<std::pair<std::string, std::function<void()>>> cases = {
        {"the writer takes the file's rate", writerUsesTheFilesRate},
        {"one cue more, one fewer, none", moreAndFewerCues},
        {"refused by name", refusedByNameWithWhatToDo},
        {"damaged trackData", damagedTrackData},
        {"a cancel while asking", cancelWhileAsking},
        {"Sync and its undo", syncAndUndo},
        {"two syncs of one track", twoSyncsOfOneTrack},
        {"the look before Save at a rate nobody knows", lookBeforeSaveAtAnUnknownRate},
        {"Add Cue on a scratch copy", addCuesOnAScratchCopy},
        {"Add Cue after a guess", addCueAfterTheFileCameBack},
        {"a row that is another song now", rowIsAnotherSongNow},
        {"a pad taken since the page", padTakenSinceThePage},
        {"rows compared by their file", rowsComparedByTheirFile},
        {"Clean Up of renumbered rows", cleanUpOfRenumberedRows},
        {"Repair of renumbered rows", repairOfRenumberedRows},
        {"every row of a real stick", [&] { everyRowOfARealStick(fixture.parent_path() / "one_stick_two_catalogs"); }},
        {"Restore Metadata after a guess", restoreAfterTheFileCameBack},
        {"Restore Metadata of a cue the row has", restoreOfACueTheRowHas},
        {"a cue out without a rate", removeWithoutARate},
        {"real files", realFiles},
        {"Copy to duplicates", copyToDuplicates},
        {"Clean Up", cleanUpGroups},
        {"Clean Up of folded rows", cleanUpFoldedRows},
        {"Clean Up of a copy that got a pad", cleanUpGuessedCopyGotAPad},
        {"Repair", repair},
        {"no guess into rekordbox", [&] { noGuessIntoRekordbox(fixture); }},
        {"the other libraries", [&] { otherLibrariesStayWhole(fixture); }},
        {"Create Engine Library", createLibrary},
        {"seabass-cli", cliCopiesBetweenDuplicates},
        {"seabass-cli sync on a WAL m.db", [&] { cliSyncLooksAtAWalDatabaseFromACopy(fixture); }},
    };
    for (const auto &[name, run] : cases) {
        const int before = failures;
        try {
            run();
        } catch (const std::exception &e) {
            check(false, name + " threw: " + e.what());
        }
        std::cout << name << (failures == before ? ": OK\n" : ": FAILED\n");
    }
    return failures == 0 ? 0 : 1;
}
