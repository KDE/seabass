// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// One hot cue pad of a track set, moved or cleared in every library of the
// stick (#102), through the real save loop over copies of the fixture.
//
//   cue_pad_change_test <tests/fixtures/one_stick_two_catalogs>
//
// CUE_PAD_CASE=<name> runs that case alone. Engine positions are compared
// as the sample offsets in m.db, with values worked out here by hand, and
// the analysis files entry by entry in their bytes: a reader that shared a
// mistake with the writer would agree with it.

#include <QCoreApplication>
#include <QSignalSpy>
#include <QString>
#include <QStringList>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "application/path_key.hpp"
#include "domain/cue_origins.hpp"
#include "domain/track.hpp"
#include "gui/edit/changes/align_cues_change.hpp"
#include "gui/edit/changes/cue_pad_change.hpp"
#include "gui/edit/changes/track_field_edit_change.hpp"
#include "gui/edit/edit_session_registry.hpp"
#include "gui/edit/library_edit_session.hpp"
#include "gui/edit/save_loop.hpp"
#include "gui/qt_path.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/engine/engine_import_state.hpp"
#include "infrastructure/engine/libdjinterop_engine_reader.hpp"
#include "infrastructure/local/cue_origins_file.hpp"
#include "infrastructure/local/cue_origins_record.hpp"
#include "infrastructure/local/file_library_edit_lock_store.hpp"
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "infrastructure/onelibrary/onelibrary_key.hpp"
#include "infrastructure/onelibrary/onelibrary_reader.hpp"
#include "infrastructure/onelibrary/sqlcipher_dyn.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/anlz_cue_codec.hpp"
#include "infrastructure/rekordbox/anlz_file.hpp"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"
#include "infrastructure/rekordbox/pdb_lookup.hpp"
#include "infrastructure/rekordbox/rekordbox_cue_writer.hpp"

#include <djinterop/djinterop.hpp>

#include "dressed_cues.hpp"
#include "fixture_copy.hpp"
#include "hang_limit.hpp"
#include "nothing_else_running.hpp"
#include "onelibrary_rows_fixture.hpp"
#include "pulled_stick.hpp"
#include "scratch_path.hpp"
#include "unlookable.hpp"
// After the rest: sqlcipher_dyn.hpp has constants sqlite3.h would replace.
#include "engine_change_fixture.hpp"

using namespace seabass;
using namespace seabass::gui;
namespace fs = std::filesystem;
namespace rb = infrastructure::rekordbox;
using domain::CuePoint;
using testing::sqlExec;
using testing::sqlRows;

namespace
{

int failures = 0;

void check(bool ok, const std::string &what)
{
    if (!ok) {
        ++failures;
        std::cerr << "FAILED: " << what << "\n";
    }
}

fs::path fixture;

std::string bytesOf(const fs::path &file)
{
    std::ifstream in(file, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), {});
}

// trackData as an analysis at 44.1 kHz leaves it, all but the rate zero.
const char *const AnalysedAt44100 = "x'0000002c789c7378dad1c0402400005c73022e'";
// Engine's cues on the track, in samples. No rekordbox cue is as uneven.
constexpr double EnginePad1 = 44100.25;
constexpr double EnginePad2 = 88200.5;
constexpr double EnginePad5 = 264600.0;
constexpr double EngineMain = 1234.5;

struct Libraries
{
    bool rekordbox = true;
    bool oneLibrary = true;
    bool engine = true;
};

// The first file of the fixture both rekordbox libraries list once with one
// pair of analysis files. The same in every copy.
struct Chosen
{
    std::string rekordboxId;
    std::string contentId;
    std::string relative;  // from the stick's root
    std::string analysisFile;
};

struct Stick
{
    fs::path root;
    fs::path pioneer;
    fs::path engine;
    Chosen track;
    std::string engineId = "1";
    Libraries has;

    explicit Stick(const std::string &name, Libraries libraries = {}, bool pullable = false)
        : root(testing::scratchRoot() / "cue_pad_change_test" / name / "stick"), pioneer(root / "PIONEER"),
          engine(root / "Engine Library"), has(libraries)
    {
        if (pullable) {
            const std::string why = testing::makePullable(root);
            check(why.empty(), why);
        }
        std::error_code ec;
        testing::copyPioneerFixture(fixture / "rekordbox", pioneer, ec);
        check(!ec, name + ": the rekordbox side of the fixture copies");
        track = chosen();
        testing::dressAnalysisFiles(ext(), dat(), testing::dressedCues());
        if (has.engine) {
            fs::copy(fixture / "engine", engine, fs::copy_options::recursive, ec);
            check(!ec, name + ": the Engine side of the fixture copies");
            plantEngineRow();
        }
        if (!has.oneLibrary) {
            fs::remove(oneLibraryDb());
        }
        if (!has.rekordbox) {
            fs::remove(pdb());
        }
        if (has.engine && has.rekordbox) {
            // Else the save, and its Undo, bring Engine's counter up too.
            const auto state = infrastructure::engine::readRekordboxImportState(pathToUtf8(engine), pathToUtf8(pioneer));
            std::string error;
            check(state.error.empty()
                      && infrastructure::engine::markRekordboxLibraryImported(pathToUtf8(engine), state.librarySequence, &error),
                  name + ": Engine's import counter level with export.pdb " + state.error + error);
        }
    }

    QString pioneerQ() const { return has.rekordbox || has.oneLibrary ? pathToQString(pioneer) : QString(); }
    QString engineQ() const { return has.engine ? pathToQString(engine) : QString(); }
    std::string rootUtf8() const { return pathToUtf8(root); }
    std::string file() const { return pathToUtf8(root / pathFromUtf8(track.relative)); }
    std::string ext() const { return rb::extAnlzPath(pathToUtf8(pioneer), track.analysisFile); }
    std::string dat() const { return rb::datAnlzPath(pathToUtf8(pioneer), track.analysisFile); }
    fs::path pdb() const { return pioneer / "rekordbox" / "export.pdb"; }
    fs::path oneLibraryDb() const
    {
        return pathFromUtf8(infrastructure::onelibrary::OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneer)));
    }
    std::string mdb() const { return pathToUtf8(engine / "Database2" / "m.db"); }

    Chosen chosen() const
    {
        static std::optional<Chosen> found;
        if (found) {
            return *found;
        }
        std::map<std::string, std::vector<domain::Track>> one;
        for (const domain::Track &row : infrastructure::onelibrary::OneLibraryReader(pathToUtf8(pioneer)).readTracks()) {
            one[application::normalizedPathKey(row.filePath)].push_back(row);
        }
        for (const domain::Track &row : rb::KaitaiRekordboxReader(pathToUtf8(pioneer)).readTracks()) {
            const auto at = one.find(application::normalizedPathKey(row.filePath));
            if (row.filePath.empty() || at == one.end() || at->second.size() != 1 || row.analysisFile.empty()
                || application::normalizedPathKey(at->second[0].analysisFile) != application::normalizedPathKey(row.analysisFile)
                || !fs::exists(pathFromUtf8(rb::extAnlzPath(pathToUtf8(pioneer), row.analysisFile)))
                || !fs::exists(pathFromUtf8(rb::datAnlzPath(pathToUtf8(pioneer), row.analysisFile)))) {
                continue;
            }
            found = Chosen{row.sourceId, at->second[0].sourceId,
                           pathToGenericUtf8(pathFromUtf8(row.filePath).lexically_relative(root)), row.analysisFile};
            return *found;
        }
        std::cerr << "FAILED: no file in both rekordbox libraries of the fixture\n";
        std::exit(1);
    }

    // One Engine row pointed at the track, with cues, two loops (one on pad
    // 1, beside its cue) and a main cue.
    void plantEngineRow() const
    {
        const std::string name = pathToUtf8(pathFromUtf8(track.relative).filename());
        check(sqlExec(mdb(), "UPDATE Track SET path = '../" + track.relative + "', filename = '" + name + "' WHERE id = " + engineId)
                  && sqlExec(mdb(), "UPDATE PerformanceData SET thirdPartySourceId = NULL, trackData = "
                                        + std::string(AnalysedAt44100) + " WHERE trackId = " + engineId),
              "the Engine row of the track");
        auto row = djinterop::engine::load_database(pathToUtf8(engine)).track_by_id(std::stoll(engineId));
        std::vector<std::optional<djinterop::hot_cue>> cues(8);
        cues[0] = djinterop::hot_cue{"Eins", EnginePad1, djinterop::pad_color{0x12, 0x34, 0x56, 0xff}};
        cues[1] = djinterop::hot_cue{"Zwei", EnginePad2, djinterop::pad_color{0x65, 0x43, 0x21, 0xff}};
        cues[4] = djinterop::hot_cue{"", EnginePad5, djinterop::pad_color{0x86, 0xc6, 0x4b, 0xff}};
        row->set_hot_cues(cues);
        std::vector<std::optional<djinterop::loop>> loops(8);
        loops[0] = djinterop::loop{"Loop 1", 100000.5, 120000.75, djinterop::pad_color{0x01, 0x02, 0x03, 0xff}};
        loops[6] = djinterop::loop{"Loop 7", 200000.0, 240000.0, djinterop::pad_color{0x04, 0x05, 0x06, 0xff}};
        row->set_loops(loops);
        row->set_main_cue(EngineMain);
    }

    std::optional<djinterop::hot_cue> enginePad(int pad) const
    {
        const auto row = djinterop::engine::load_database(pathToUtf8(engine)).track_by_id(std::stoll(engineId));
        const auto cues = row->hot_cues();
        return static_cast<std::size_t>(pad) <= cues.size() ? cues[static_cast<std::size_t>(pad - 1)] : std::nullopt;
    }
    // As a player or Engine DJ writes it.
    void setEnginePad(int pad, std::optional<double> samples, const std::string &label = {}) const
    {
        auto row = djinterop::engine::load_database(pathToUtf8(engine)).track_by_id(std::stoll(engineId));
        auto cues = row->hot_cues();
        cues.resize(8);
        auto &slot = cues[static_cast<std::size_t>(pad - 1)];
        slot.reset();
        if (samples) {
            slot = djinterop::hot_cue{label, *samples, djinterop::pad_color{0xf4, 0xd3, 0x38, 0xff}};
        }
        row->set_hot_cues(cues);
    }
    // All of the row's performance data that is not hot cue `pad`.
    std::string engineBut(int pad) const
    {
        std::ostringstream out;
        out.precision(17);
        for (int other = 1; other <= 8; ++other) {
            if (const auto cue = enginePad(other); cue && other != pad) {
                out << other << ": " << *cue << "\n";
            }
        }
        const auto row = djinterop::engine::load_database(pathToUtf8(engine)).track_by_id(std::stoll(engineId));
        out << "main " << row->main_cue().value_or(-1.0) << "\n";
        const auto rows = sqlRows(mdb(), "SELECT loops, trackData, beatData, thirdPartySourceId FROM PerformanceData "
                                         "WHERE trackId = " + engineId);
        for (const auto &value : rows.at(0)) {
            out << value << "\n";
        }
        return out.str();
    }

    std::vector<CuePoint> cuesIn(const std::string &format) const
    {
        if (format == "rekordbox" && has.rekordbox) {
            return testing::deviceLibraryRowWithCues(rootUtf8(), track.rekordboxId).value().cues;
        }
        if (format == "onelibrary" && has.oneLibrary) {
            return testing::oneLibraryRowWithCues(rootUtf8(), track.contentId).value().cues;
        }
        if (format == "engine" && has.engine) {
            for (const domain::Track &row : infrastructure::engine::LibdjinteropEngineReader(pathToUtf8(engine)).readAll()) {
                if (row.sourceId == engineId) {
                    return row.cues;
                }
            }
        }
        return {};
    }
    PadHeld held(int pad) const
    {
        return {cueOnPad(cuesIn("rekordbox"), pad, "rekordbox"), cueOnPad(cuesIn("onelibrary"), pad, "onelibrary"),
                cueOnPad(cuesIn("engine"), pad, "engine")};
    }

    // Every file of the libraries and the record of where cues were first.
    // Not SQLite's index beside a database, nor a log folded away.
    std::map<std::string, std::string> contents() const
    {
        std::map<std::string, std::string> out;
        for (const fs::path &library : {pioneer, engine}) {
            if (!fs::exists(library)) {
                continue;
            }
            for (const auto &entry : fs::recursive_directory_iterator(library)) {
                const std::string name = pathToUtf8(entry.path().lexically_relative(root));
                if (entry.is_regular_file() && !name.ends_with("-shm")
                    && !(name.ends_with("-wal") && entry.file_size() == 0)) {
                    out[name] = bytesOf(entry.path());
                }
            }
        }
        domain::Track row;
        row.filePath = file();
        const std::string origins =
            infrastructure::local::cueOriginsFileOf(pathToUtf8(has.rekordbox || has.oneLibrary ? pioneer : engine), row);
        out["cue origins"] = fs::exists(pathFromUtf8(origins)) ? bytesOf(pathFromUtf8(origins)) : "none";
        return out;
    }
};

// The pad's cue moved in the analysis file OneLibrary names, by something
// other than Seabass's save.
bool movePad(const Stick &stick, int pad, double deltaMs)
{
    const std::vector<CuePoint> cues = stick.cuesIn("onelibrary");
    for (std::size_t i = 0; i < cues.size(); ++i) {
        if (cues[i].kind == CuePoint::Kind::Hot && cues[i].hotCueNumber == pad) {
            return testing::moveOneLibraryCue(stick.rootUtf8(), stick.track.contentId, static_cast<int>(i), deltaMs);
        }
    }
    return false;
}

void sameContents(const Stick &stick, const std::map<std::string, std::string> &before, const std::string &what)
{
    const auto after = stick.contents();
    for (const auto &[name, bytes] : before) {
        check(after.count(name) && after.at(name) == bytes, what + ": " + name + " byte for byte");
    }
    for (const auto &[name, bytes] : after) {
        check(before.count(name), what + ": " + name + " was not there before");
    }
}

// The entries of the .EXT's cue lists by pad, or by time for a memory cue,
// each in the bytes it has.
std::map<std::string, std::string> entriesOf(const std::string &ext)
{
    std::map<std::string, std::string> out;
    const auto number = [](const std::string &bytes, std::size_t at, int size) {
        std::uint32_t value = 0;
        for (int i = 0; i < size; ++i) {
            value = (value << 8) | static_cast<unsigned char>(bytes.at(at + static_cast<std::size_t>(i)));
        }
        return value;
    };
    for (const auto &section : rb::AnlzFile::readRaw(ext).sections) {
        if (section.fourcc != 0x50434F32u) {
            continue;
        }
        const std::string &bytes = section.rawBytes;
        const std::uint32_t count = number(bytes, 16, 2);
        std::size_t at = 20;
        for (std::uint32_t i = 0; i < count; ++i) {
            const std::uint32_t length = number(bytes, at + 8, 4);
            const std::uint32_t pad = number(bytes, at + 12, 4);
            const std::string key =
                pad ? "pad " + std::to_string(pad) : "memory cue at " + std::to_string(number(bytes, at + 20, 4));
            check(out.emplace(key, bytes.substr(at, length)).second, "two entries for " + key);
            at += length;
        }
    }
    return out;
}

// Pad -> time in the lists older players read, both files' together.
std::map<std::uint32_t, std::uint32_t> legacyPads(const Stick &stick)
{
    std::map<std::uint32_t, std::uint32_t> out;
    for (const std::string &file : {stick.ext(), stick.dat()}) {
        for (const auto &section : rb::AnlzFile::readRaw(file).sections) {
            if (section.fourcc == 0x50434F42u) {
                for (const auto &entry : rb::AnlzLegacyCueCodec::decodeCues(section.rawBytes)) {
                    if (entry.hotCueNumber) {
                        out[entry.hotCueNumber] = entry.timeMs;
                    }
                }
            }
        }
    }
    return out;
}

// The lines of the track's record of where its cues were first.
std::vector<domain::CueOrigin> originsOf(const Stick &stick)
{
    const auto file = infrastructure::local::parseCueOriginsFile(stick.contents().at("cue origins"));
    return file.blocks.size() == 1 && file.blocks[0].record ? file.blocks[0].record->cues : std::vector<domain::CueOrigin>{};
}

struct Kept
{
    std::map<std::string, std::string> entries;
    std::string engine;
};
Kept allBut(const Stick &stick, int pad)
{
    Kept kept;
    if (stick.has.rekordbox || stick.has.oneLibrary) {
        kept.entries = entriesOf(stick.ext());
        kept.entries.erase("pad " + std::to_string(pad));
    }
    if (stick.has.engine) {
        kept.engine = stick.engineBut(pad);
    }
    return kept;
}
void sameBut(const Stick &stick, const Kept &before, int pad, const std::string &what)
{
    const Kept after = allBut(stick, pad);
    check(after.entries.size() == before.entries.size(), what + ": as many other cues in the analysis file");
    for (const auto &[key, bytes] : before.entries) {
        check(after.entries.count(key) && after.entries.at(key) == bytes, what + ": " + key + " byte for byte");
    }
    check(after.engine == before.engine, what + ": Engine's other cues, loops and main cue\n" + before.engine + "became\n" + after.engine);
}

std::string said(const std::optional<double> &value)
{
    return value ? std::to_string(*value) : "nothing";
}

// Where the pad is in the libraries the stick has: `ms` on rekordbox's
// timeline, `samples` in Engine's file. Nothing for a free pad.
void padIs(const Stick &stick, int pad, std::optional<double> ms, std::optional<double> samples, const std::string &what)
{
    const PadHeld held = stick.held(pad);
    const auto at = [](const std::optional<CuePoint> &cue) { return cue ? std::optional<double>(cue->positionMs) : std::nullopt; };
    const auto same = [](const std::optional<double> &a, const std::optional<double> &b, double within) {
        return a.has_value() == b.has_value() && (!a || std::fabs(*a - *b) <= within);
    };
    if (stick.has.rekordbox) {
        check(same(at(held.rekordbox), ms, 0.51), what + ": DeviceLibrary has " + said(at(held.rekordbox)));
        const auto legacy = legacyPads(stick);
        const auto in = legacy.find(static_cast<std::uint32_t>(pad));
        check(same(in == legacy.end() ? std::nullopt : std::optional<double>(in->second), ms, 0.51),
              what + ": and the list older players read");
    }
    if (stick.has.oneLibrary) {
        check(same(at(held.oneLibrary), ms, 0.51), what + ": OneLibrary has " + said(at(held.oneLibrary)));
    }
    if (stick.has.engine) {
        const auto cue = stick.enginePad(pad);
        const auto is = cue ? std::optional<double>(cue->sample_offset) : std::nullopt;
        check(same(is, samples, 1e-3), what + ": Engine has " + said(is) + " samples, not " + said(samples));
    }
}

PadEdit set(int pad, double ms, std::string name = {}, std::string color = {})
{
    return {PadEdit::Kind::Set, pad, ms, std::move(name), std::move(color)};
}
PadEdit move(int pad, double ms)
{
    return {PadEdit::Kind::Move, pad, ms, {}, {}};
}
PadEdit clear(int pad)
{
    return {PadEdit::Kind::Clear, pad, 0.0, {}, {}};
}

// The edit as a page stages it: with what the stick holds now.
std::shared_ptr<CuePadChange> staged(const Stick &stick, const PadEdit &edit)
{
    const TrackRows rows = findTrackRows(stick.pioneerQ(), stick.engineQ(), stick.file());
    const PadHeld held = stick.held(edit.pad);
    const QString why = padEditRefusal(edit, held, rows);
    check(why.isEmpty(), "the edit can be staged: " + why.toStdString());
    return std::make_shared<CuePadChange>(stick.pioneerQ(), stick.engineQ(), stick.file(), "Nachtfahrt", edit, rows, held);
}

SaveLoopResult save(const Stick &stick, std::vector<std::shared_ptr<PendingChange>> changes)
{
    return testing::saveChanges(changes, stick.pioneerQ(), stick.engineQ());
}
SaveLoopResult saved(const Stick &stick, std::vector<std::shared_ptr<PendingChange>> changes, const std::string &what)
{
    const std::size_t count = changes.size();
    SaveLoopResult result = save(stick, std::move(changes));
    check(result.error.isEmpty() && result.skippedIds.isEmpty() && result.appliedIds.size() == static_cast<qsizetype>(count),
          what + ": saved: " + result.error.toStdString() + result.notes.join(' ').toStdString());
    return result;
}
void undone(const Stick &stick, const SaveLoopResult &result, const std::map<std::string, std::string> &before,
            const std::string &what)
{
    if (result.backups.empty()) {
        return check(false, what + ": a backup to undo from");
    }
    const SaveLoopResult undo = testing::undoSave(result, stick.pioneerQ(), stick.engineQ());
    check(undo.error.isEmpty(), what + ": Undo ends well: " + undo.error.toStdString());
    sameContents(stick, before, what + ": Undo");
}

// Left alone, nothing written, and a note with the track and each of `words`.
void leftAlone(const Stick &stick, const std::shared_ptr<PendingChange> &change, const std::vector<std::string> &words,
               const std::string &what)
{
    const auto before = stick.contents();
    const SaveLoopResult result = save(stick, {change});
    check(result.error.isEmpty() && result.leftAloneIds == QStringList{change->id()},
          what + ": left alone: " + result.error.toStdString());
    const std::string notes = result.notes.join('\n').toStdString();
    for (const std::string &word : words) {
        check(notes.find(word) != std::string::npos, what + ": the summary says \"" + word + "\": " + notes);
    }
    check(notes.find("--") == std::string::npos && notes.find("\xe2\x80\x94") == std::string::npos, what + ": no dashes: " + notes);
    sameContents(stick, before, what);
}

// --- the cases -------------------------------------------------------------

void freePad()
{
    const Stick stick("free-pad");
    const auto before = stick.contents();
    const Kept others = allBut(stick, 6);
    padIs(stick, 6, std::nullopt, std::nullopt, "free pad, before");
    const auto result = saved(stick, {staged(stick, set(6, 8000.0))}, "free pad");
    padIs(stick, 6, 8000.0, 8000.0 * 44.1, "free pad");
    sameBut(stick, others, 6, "free pad");
    const PadHeld now = stick.held(6);
    check(now.rekordbox && now.rekordbox->color.empty() && now.rekordbox->comment.empty(), "free pad: no colour or name of its own");
    check(stick.enginePad(6)->color == djinterop::pad_color(0x20, 0xc6, 0x70, 0xff), "free pad: Engine's own colour for pad 6");
    check(result.notes.isEmpty() && result.infoClauses.isEmpty(), "free pad: nothing to say");
    undone(stick, result, before, "free pad");
}

void takenPad()
{
    const Stick stick("taken-pad");
    const auto before = stick.contents();
    const Kept others = allBut(stick, 1);
    const auto result = saved(stick, {staged(stick, set(1, 1500.0))}, "taken pad");
    padIs(stick, 1, 1500.0, 66150.0, "taken pad");
    // Engine's loop 1 among them.
    sameBut(stick, others, 1, "taken pad");
    const PadHeld now = stick.held(1);
    check(now.rekordbox && now.rekordbox->comment.empty() && now.rekordbox->color.empty(),
          "taken pad: neither name nor colour of the cue that was there");
    check(now.oneLibrary && now.oneLibrary->comment.empty() && now.oneLibrary->color.empty(), "taken pad: nor in OneLibrary");
    check(stick.enginePad(1)->label != "Eins", "taken pad: nor in Engine");
    undone(stick, result, before, "taken pad");

    // Where the old one is, in its colour: still a new cue, the bytes one gets
    // on a pad that was free, but for its number in the list.
    saved(stick, {staged(stick, set(1, 1000.0, {}, "#305AFF"))}, "same place");
    const auto padOne = [&] { return entriesOf(stick.ext()).at("pad 1").replace(30, 2, "no"); };
    const std::string onTaken = padOne();
    saved(stick, {staged(stick, clear(1))}, "same place, cleared");
    saved(stick, {staged(stick, set(1, 1000.0, {}, "#305AFF"))}, "same place, on a free pad");
    check(padOne() == onTaken, "same place: nothing of the old cue is left");
    const Stick again("taken-pad-named");
    const auto beforeNamed = again.contents();
    const auto named = saved(again, {staged(again, set(2, 2500.0, "Einstieg", "#305AFF"))}, "named");
    padIs(again, 2, 2500.0, 110250.0, "named");
    const PadHeld with = again.held(2);
    check(with.rekordbox && with.rekordbox->comment == "Einstieg" && with.oneLibrary && with.oneLibrary->comment == "Einstieg"
              && with.engine && with.engine->comment == "Einstieg" && with.engine->color == "#305AFF",
          "named: a name and a colour that come with the edit are written");
    undone(again, named, beforeNamed, "named");
}

void movedPad()
{
    const Stick stick("move");
    const auto before = stick.contents();
    const Kept others = allBut(stick, 1);
    const PadHeld was = stick.held(1);
    const auto result = saved(stick, {staged(stick, move(1, 3000.0))}, "move");
    padIs(stick, 1, 3000.0, 132300.0, "move");
    sameBut(stick, others, 1, "move");
    const PadHeld now = stick.held(1);
    check(now.rekordbox && now.rekordbox->comment == testing::DjName && now.rekordbox->color == was.rekordbox->color,
          "move: DeviceLibrary keeps the name and the colour");
    check(now.oneLibrary && now.oneLibrary->comment == testing::DjName && now.oneLibrary->color == was.oneLibrary->color,
          "move: OneLibrary does");
    check(stick.enginePad(1)->label == "Eins" && stick.enginePad(1)->color == djinterop::pad_color(0x12, 0x34, 0x56, 0xff),
          "move: Engine does");
    // rekordbox's libraries hold one cue list here: one line, and Engine's.
    const auto origins = originsOf(stick);
    check(origins.size() == 2 && origins[0].library.starts_with("rekordbox:") && origins[0].origin.positionMs == 1000.0
              && origins[0].lastMs == 3000.0 && origins[1].library == "engine" && origins[1].lastMs == 3000.0,
          "move: where the cue was first is recorded, once for each cue list");
    undone(stick, result, before, "move");
}

void clearedPad()
{
    const Stick stick("clear");
    const auto before = stick.contents();
    const Kept others = allBut(stick, 1);
    const auto result = saved(stick, {staged(stick, clear(1))}, "clear");
    padIs(stick, 1, std::nullopt, std::nullopt, "clear");
    sameBut(stick, others, 1, "clear");
    undone(stick, result, before, "clear");
}

// A pad only Engine has a cue on: moved there, the others named.
void onlyOneHoldsIt()
{
    const Stick stick("one-holds-it");
    stick.setEnginePad(3, 176400.0);
    const auto entries = entriesOf(stick.ext());
    const auto result = saved(stick, {staged(stick, move(3, 5000.0))}, "one holds it");
    padIs(stick, 3, std::nullopt, 220500.0, "one holds it");
    check(entriesOf(stick.ext()) == entries, "one holds it: the analysis file's cues as they were");
    check(result.infoClauses.join('\n').contains("no hot cue 3 in"), "one holds it: the others are named");
}

void eachLibraryAlone()
{
    for (const auto &[name, has] : std::map<std::string, Libraries>{{"alone-rekordbox", {true, false, false}},
                                                                    {"alone-onelibrary", {false, true, false}},
                                                                    {"alone-engine", {false, false, true}}}) {
        const Stick stick(name, has);
        const auto before = stick.contents();
        for (const PadEdit &edit : {set(6, 8000.0), set(1, 1000.0), move(2, 8000.0), clear(2)}) {
            const Kept others = allBut(stick, edit.pad);
            const auto result = saved(stick, {staged(stick, edit)}, name);
            const bool cleared = edit.kind == PadEdit::Kind::Clear;
            padIs(stick, edit.pad, cleared ? std::nullopt : std::optional<double>(edit.positionMs),
                  cleared ? std::nullopt : std::optional<double>(edit.positionMs * 44.1), name);
            sameBut(stick, others, edit.pad, name);
            if (edit.kind == PadEdit::Kind::Set) {
                const PadHeld now = stick.held(edit.pad);
                for (const auto *cue : {&now.rekordbox, &now.oneLibrary, &now.engine}) {
                    check(!*cue || ((*cue)->comment != testing::DjName && (*cue)->comment != "Eins"),
                          name + ": a cue set has no name of the one before it");
                }
            }
            undone(stick, result, before, name);
        }
    }
}

// Libraries that do not list the track are no obstacle, and are named.
void notListed()
{
    const Stick stick("not-listed");
    check(sqlExec(stick.mdb(), "UPDATE Track SET path = '../Contents/elsewhere.mp3' WHERE id = " + stick.engineId), "elsewhere");
    const std::string engine = bytesOf(pathFromUtf8(stick.mdb()));
    PadEdit edit = set(6, 8000.0);
    const TrackRows rows = findTrackRows(stick.pioneerQ(), stick.engineQ(), stick.file());
    const PadHeld held{std::nullopt, std::nullopt, std::nullopt};
    const auto change =
        std::make_shared<CuePadChange>(stick.pioneerQ(), stick.engineQ(), stick.file(), "Nachtfahrt", edit, rows, held);
    const auto result = saved(stick, {change}, "not listed");
    check(result.info.join('\n').contains("Engine") && result.info.join('\n').contains("does not list \"Nachtfahrt\""),
          "not listed: Engine is named: " + result.info.join('\n').toStdString());
    check(cueOnPad(stick.cuesIn("rekordbox"), 6, "rekordbox") && cueOnPad(stick.cuesIn("onelibrary"), 6, "onelibrary"),
          "not listed: the others have the cue");
    check(bytesOf(pathFromUtf8(stick.mdb())) == engine, "not listed: m.db byte for byte");

    // Engine lists it since the edit.
    const auto late = std::make_shared<CuePadChange>(stick.pioneerQ(), stick.engineQ(), stick.file(), "Nachtfahrt",
                                                     set(7, 8000.0), rows, held);
    check(sqlExec(stick.mdb(), "UPDATE Track SET path = '../" + stick.track.relative + "' WHERE id = " + stick.engineId), "listed");
    leftAlone(stick, late, {"does not list it the way it did"}, "listed since");
}

// OneLibrary naming analysis files of its own has a cue list of its own.
void oneLibrarysOwnFiles()
{
    const Stick stick("own-files");
    const auto own = testing::giveOneLibraryItsOwnAnalysis(stick.rootUtf8(), stick.track.rekordboxId, false);
    check(own && movePad(stick, 2, 250.0), "own files: OneLibrary's pad 2 moved");
    const auto before = stick.contents();
    const auto result = saved(stick, {staged(stick, set(6, 8000.0))}, "own files");
    padIs(stick, 6, 8000.0, 352800.0, "own files");
    const PadHeld second = stick.held(2);
    check(second.rekordbox && std::fabs(second.rekordbox->positionMs - 2000.0) < 0.51 && second.oneLibrary
              && std::fabs(second.oneLibrary->positionMs - 2250.0) < 0.51,
          "own files: each keeps its own pad 2");
    undone(stick, result, before, "own files");
}

// The row's cues in exportLibrary.db's own table: slot, microseconds and
// colour.
std::vector<std::array<std::int64_t, 3>> cueTableOf(const Stick &stick, const std::string &contentId)
{
    namespace ol = infrastructure::onelibrary;
    const std::string file = pathToUtf8(stick.oneLibraryDb());
    ol::SqlCipherLibrary lib;
    ol::SqlCipherDb db(lib, file, /*readOnly=*/true);
    db.exec(ol::oneLibraryKeyPragma(file));
    ol::SqlCipherStatement query(db, "SELECT kind, inUsec, colorTableIndex FROM cue WHERE content_id = ?");
    query.bindInt64(1, std::stoll(contentId));
    std::vector<std::array<std::int64_t, 3>> out;
    while (query.step()) {
        out.push_back({query.columnInt64(0), query.columnInt64(1), query.columnInt64(2)});
    }
    return out;
}

// OneLibrary lists the file under two rows. Naming one analysis file both
// are written; naming two, the edit is refused.
void severalOneLibraryRows()
{
    {
        const Stick stick("rows-together");
        const auto second = testing::addOneLibraryRowSharingItsFile(stick.rootUtf8(), stick.track.contentId);
        check(second.has_value(), "rows together: a second row");
        for (const std::string &row : {stick.track.contentId, second.value_or("0")}) {
            testing::execOnOneLibrary(stick.rootUtf8(), "DELETE FROM cue WHERE content_id = " + row);
            for (const char *cue : {"1, 5, 1000000, 1000000", "2, 7, 2000000, 2000000"}) {
                testing::execOnOneLibrary(stick.rootUtf8(), "INSERT INTO cue (content_id, isActiveLoop, kind, colorTableIndex, "
                                                            "inUsec, outUsec) VALUES (" + row + ", 0, " + cue + ")");
            }
        }
        const auto before = stick.contents();
        const Kept others = allBut(stick, 1);
        const auto result = saved(stick, {staged(stick, set(1, 1500.0))}, "rows together");
        padIs(stick, 1, 1500.0, 66150.0, "rows together");
        sameBut(stick, others, 1, "rows together");
        const std::size_t cues = stick.cuesIn("onelibrary").size();
        for (const std::string &row : {stick.track.contentId, second.value_or("0")}) {
            const auto table = cueTableOf(stick, row);
            const auto has = [&](std::array<std::int64_t, 3> cue) { return std::count(table.begin(), table.end(), cue) == 1; };
            check(table.size() == cues && has({1, 1500000, 0}) && has({2, 2000000, 7}),
                  "rows together: row " + row + " has the new cue without the old one's colour, and the others with theirs");
        }
        undone(stick, result, before, "rows together");
    }
    const Stick stick("rows-apart");
    const auto rows = testing::giveOneLibraryItsOwnAnalysis(stick.rootUtf8(), stick.track.rekordboxId, true);
    check(rows.has_value(), "rows apart: a second row with files of its own");
    leftAlone(stick, staged(stick, set(6, 8000.0)),
              {"OneLibrary lists its file 2 times", "In rekordbox, remove the track", "make the change again"}, "rows apart");
}

// The second and the third library refuse the write: the first ones had
// theirs, and everything goes back.
void failingLibrary()
{
    for (const bool third : {false, true}) {
        const std::string what = third ? "third library fails" : "second library fails";
        const Stick stick(third ? "fails-third" : "fails-second");
        if (third) {
            check(sqlExec(stick.mdb(), "CREATE TRIGGER seabass_test_no_cues BEFORE UPDATE OF quickCues ON PerformanceData "
                                       "BEGIN SELECT RAISE(ABORT, 'refused by the test'); END;"),
                  what + ": the trigger");
        } else {
            testing::execOnOneLibrary(stick.rootUtf8(), "CREATE TRIGGER seabass_test_no_cues BEFORE INSERT ON cue "
                                                        "BEGIN SELECT RAISE(ABORT, 'refused by the test'); END;");
        }
        for (const PadEdit &edit : {set(1, 1500.0), move(1, 3000.0)}) {
            const auto change = staged(stick, edit);
            const auto before = stick.contents();
            int written = 0;
            rb::RekordboxCueWriter::setAfterWriteForTesting([&](const std::string &) { ++written; });
            const SaveLoopResult result = save(stick, {change});
            rb::RekordboxCueWriter::setAfterWriteForTesting({});
            check(written > 0, what + ": the first library was written");
            check(result.rolledBack && result.failedId == change->id() && result.error.contains("refused by the test"),
                  what + ": the save fails and goes back: " + result.error.toStdString());
            sameContents(stick, before, what);
        }
    }
}

// The second library's cue list cannot be recorded, the first one's was: no
// record is left of a cue that did not move.
void secondNotRecorded()
{
    const Stick stick("second-not-recorded");
    check(testing::giveOneLibraryItsOwnAnalysis(stick.rootUtf8(), stick.track.rekordboxId, false).has_value(), "own files");
    const auto change = staged(stick, move(1, 3000.0));
    int written = 0;
    // The second record does not read back; the save tidies the first after.
    infrastructure::local::setCueOriginsAfterWriteHookForTesting([&](const std::string &file) {
        if (++written == 2) {
            std::ofstream(pathFromUtf8(file), std::ios::binary | std::ios::trunc) << "not a record\n";
        }
    });
    leftAlone(stick, change, {"could not be recorded"}, "second not recorded");
    infrastructure::local::setCueOriginsAfterWriteHookForTesting({});
    check(written >= 2, "second not recorded: the first was written before it");
}

// --- a pulled stick, through the session -------------------------------------

std::atomic<bool> pulled{false};

QVariantMap finishOne(QSignalSpy &finished)
{
    if (finished.isEmpty() && !finished.wait(tests::HangLimitMs)) {
        return {{QStringLiteral("error"), QStringLiteral("(not finished)")}};
    }
    return finished.takeFirst().at(0).toMap();
}

void pulledMidSave()
{
    const Stick stick("pulled", {}, true);
    fs::path away = stick.root;
    away += ".away";
    const auto before = stick.contents();
    const fs::path locks = testing::scratchRoot() / "cue_pad_change_test" / "locks";
    EditSessionRegistry::setStickIdentityProbeForTesting(
        [](const QString &) { return EditSessionRegistry::ProbedIdentity{QStringLiteral("uuid-cue-pad"), true}; });
    infrastructure::setDurableStepFailureForTests(
        [](const std::string &, infrastructure::DurableStep) { return pulled ? EIO : 0; });
    EditSessionRegistry registry(std::make_unique<infrastructure::local::FileLibraryEditLockStore>(locks));
    LibraryEditSession *session =
        registry.openSession(QStringLiteral("lib-cue-pad"), QStringLiteral("CUEPAD"), stick.pioneerQ(), stick.engineQ());
    const auto stage = [&](const PadEdit &edit) { return session->stage(std::make_unique<CuePadChange>(*staged(stick, edit))); };

    // One pad edited twice is one change, the later; another editor of whole
    // cue lists does not get in beside it.
    check(stage(set(6, 7000.0)) && stage(set(6, 8000.0)) && session->pendingCount() == 1, "one pad twice: one change");
    check(stage(set(1, 1500.0)) && session->pendingCount() == 2, "two pads: two changes");
    domain::Track row;
    row.format = "rekordbox";
    row.sourceId = stick.track.rekordboxId;
    row.filePath = stick.file();
    QSignalSpy conflict(session, &LibraryEditSession::editorConflict);
    check(!session->stage(std::make_unique<AlignCuesChange>(stick.pioneerQ(), row, stick.cuesIn("rekordbox"), 0.0, 1))
              && conflict.size() == 1 && session->pendingCount() == 2,
          "Align beside it is refused, and said");

    QSignalSpy finished(session, &LibraryEditSession::saveFinished);
    std::string pullFailed;
    rb::RekordboxCueWriter::setAfterWriteForTesting([&](const std::string &) {
        if (!pulled) {
            pulled = true;
            pullFailed = testing::pullStick(stick.root, away);
        }
    });
    session->save();
    const QVariantMap cut = finishOne(finished);
    rb::RekordboxCueWriter::setAfterWriteForTesting({});
    session->setStickPresent(false, QStringLiteral("hardware"));
    check(pulled && pullFailed.empty(), "pulled: after the first file: " + pullFailed);
    check(!cut.value("error").toString().isEmpty() && session->interruptedSave() && session->pendingCount() == 2,
          "pulled: the save says so and keeps both changes");

    const std::string back = testing::putStickBack(away, stick.root);
    check(back.empty(), back);
    pulled = false;
    session->setStickPresent(true, QStringLiteral("hardware"));
    session->confirmCarryOn();
    session->save();
    const QVariantMap done = finishOne(finished);
    check(done.value("error").toString().isEmpty() && session->pendingCount() == 0,
          "pulled: saved once it is back: " + done.value("error").toString().toStdString());
    padIs(stick, 1, 1500.0, 66150.0, "pulled, saved again");
    padIs(stick, 6, 8000.0, 352800.0, "pulled, saved again");
    session->undoLastSave();
    const QVariantMap undo = finishOne(finished);
    check(undo.value("error").toString().isEmpty(), "pulled: Undo ends well: " + undo.value("error").toString().toStdString());
    sameContents(stick, before, "pulled, saved again: Undo");
    infrastructure::setDurableStepFailureForTests({});
}

// --- the stick changed after the edit was staged -----------------------------

void changedSinceStaged()
{
    const Stick stick("since-staged");
    const auto sets = staged(stick, set(1, 1500.0));
    const auto clears = staged(stick, clear(2));
    const auto fills = staged(stick, set(6, 8000.0));
    stick.setEnginePad(1, EnginePad1 + 441.0);
    leftAlone(stick, sets, {"\"Nachtfahrt\"", "hot cue 1 in Engine", "Look at the track again"}, "pad moved in Engine");
    stick.setEnginePad(2, std::nullopt);
    leftAlone(stick, clears, {"hot cue 2 in Engine"}, "pad cleared in Engine");
    stick.setEnginePad(6, 44100.0);
    leftAlone(stick, fills, {"hot cue 6 in Engine"}, "free pad filled in Engine");

    // Only another colour on the player: the edit lands, and keeps it.
    const Stick recoloured("since-staged-recoloured");
    const auto moved = staged(recoloured, move(1, 3000.0));
    recoloured.setEnginePad(1, EnginePad1, "Eins");
    check(recoloured.enginePad(1)->color == djinterop::pad_color(0xf4, 0xd3, 0x38, 0xff), "the pad is recoloured");
    saved(recoloured, {moved}, "recoloured since");
    padIs(recoloured, 1, 3000.0, 132300.0, "recoloured since");
    check(recoloured.enginePad(1)->color == djinterop::pad_color(0xf4, 0xd3, 0x38, 0xff) && recoloured.enginePad(1)->label == "Eins",
          "recoloured since: the player's colour stays");
    // Another name is another cue.
    const auto renamed = staged(recoloured, clear(1));
    recoloured.setEnginePad(1, 132300.0, "Anders");
    leftAlone(recoloured, renamed, {"hot cue 1 in Engine"}, "renamed since");

    const Stick other("since-staged-rekordbox");
    const auto moves = staged(other, move(1, 3000.0));
    const auto adds = staged(other, set(6, 8000.0));
    check(movePad(other, 1, 40.0), "pad 1 moved in the analysis file");
    leftAlone(other, moves, {"hot cue 1 in"}, "pad moved in rekordbox's libraries");
    // Pads 1 and 2 are other than when pad 6 was edited: kept as they are.
    other.setEnginePad(2, EnginePad2 + 4410.0);
    const Kept others = allBut(other, 6);
    saved(other, {adds}, "another pad changed");
    padIs(other, 6, 8000.0, 352800.0, "another pad changed");
    sameBut(other, others, 6, "another pad changed");
}

// --- Engine's timeline and sample rate ---------------------------------------

void engineTimelines()
{
    const fs::path songs = fixture.parent_path() / "mp3-lead-in";
    const auto trackData = [](const Stick &stick, const std::string &value) {
        check(sqlExec(stick.mdb(), "UPDATE PerformanceData SET trackData = " + value + " WHERE trackId = " + stick.engineId), "trackData");
    };
    const auto song = [&](const Stick &stick, const std::string &name) {
        const fs::path file = pathFromUtf8(stick.file());
        fs::create_directories(file.parent_path());
        fs::copy_file(songs / name, file, fs::copy_options::overwrite_existing);
    };
    // LAME's lead-in is 2257 samples: Engine counts from after it.
    const Stick leadIn("lead-in");
    song(leadIn, "lame-cbr-44100.mp3");
    const Kept others = allBut(leadIn, 6);
    saved(leadIn, {staged(leadIn, set(6, 8000.0)), staged(leadIn, move(1, 3000.0))}, "lead-in");
    padIs(leadIn, 6, 8000.0, 8000.0 * 44.1 - 2257.0, "lead-in, taken off once");
    padIs(leadIn, 1, 3000.0, 3000.0 * 44.1 - 2257.0, "lead-in, a moved cue");
    check(leadIn.enginePad(2)->sample_offset == EnginePad2 && leadIn.enginePad(5)->sample_offset == EnginePad5,
          "lead-in: the other cues at the very sample they were");
    check(allBut(leadIn, 1).entries.size() == others.entries.size(), "lead-in: no cue lost");

    // Inside the lead-in: at 0 in Engine, and the next edit of the pad lands.
    const Stick early("early");
    song(early, "lame-cbr-44100.mp3");
    saved(early, {staged(early, set(6, 20.0))}, "inside the lead-in");
    padIs(early, 6, 20.0, 0.0, "inside the lead-in");
    saved(early, {staged(early, move(6, 4000.0))}, "from inside the lead-in");
    padIs(early, 6, 4000.0, 4000.0 * 44.1 - 2257.0, "from inside the lead-in");
    saved(early, {staged(early, move(1, 20.0))}, "moved into the lead-in");
    const auto origins = originsOf(early);
    check(std::any_of(origins.begin(), origins.end(), [](const domain::CueOrigin &line) {
              return line.library == "engine" && line.origin.hotCueNumber == 1 && std::fabs(line.lastMs) < 1e-6;
          }), "moved into the lead-in: recorded where Engine has it");

    // A row Engine's rekordbox import marked: the player takes the lead-in
    // off itself, so it is stored as rekordbox has it.
    const Stick marked("marked");
    song(marked, "lame-cbr-44100.mp3");
    check(sqlExec(marked.mdb(), "UPDATE PerformanceData SET thirdPartySourceId = 1 WHERE trackId = " + marked.engineId), "the mark");
    const Kept markedOthers = allBut(marked, 6);
    saved(marked, {staged(marked, set(6, 8000.0))}, "marked");
    padIs(marked, 6, 8000.0, 352800.0, "marked");
    sameBut(marked, markedOthers, 6, "marked, the mark among it");

    // No rate on the row: the file's 48 kHz, not 44.1.
    const Stick fast("48k");
    song(fast, "lame-cbr-48000.mp3");
    trackData(fast, "NULL");
    const Kept fastOthers = allBut(fast, 6);
    saved(fast, {staged(fast, set(6, 8000.0))}, "48 kHz without a rate");
    padIs(fast, 6, 8000.0, 8000.0 * 48.0 - 2257.0, "48 kHz without a rate");
    sameBut(fast, fastOthers, 6, "48 kHz without a rate");

    // Neither the row nor a file to ask: no library is written.
    const Stick unknown("no-rate");
    trackData(unknown, "NULL");
    leftAlone(unknown, staged(unknown, set(6, 8000.0)), {"its audio file is not on the stick"}, "no rate to be had");
    leftAlone(unknown, staged(unknown, set(1, 1500.0)), {"its audio file is not on the stick"}, "no rate, a taken pad");
    // Nor when the row has no cue that would have to be read.
    const Stick bare("no-rate-no-cues");
    {
        auto row = djinterop::engine::load_database(pathToUtf8(bare.engine)).track_by_id(std::stoll(bare.engineId));
        row->set_hot_cues({});
        row->set_loops({});
        row->set_main_cue(std::nullopt);
    }
    trackData(bare, "NULL");
    leftAlone(bare, staged(bare, set(6, 8000.0)), {"its audio file is not on the stick"}, "no rate and no cues");
    // Read at 44.1 kHz for want of a file, and the file is back, at 48.
    song(unknown, "lame-cbr-48000.mp3");
    fs::remove(pathFromUtf8(unknown.file()));
    const auto atAGuess = staged(unknown, move(1, 3000.0));
    song(unknown, "lame-cbr-48000.mp3");
    leftAlone(unknown, atAGuess, {"sample rate"}, "a pad seen at a guess");
}

// --- two changes of one track in one save ------------------------------------

void twoChanges()
{
    const Stick stick("two-changes");
    const auto before = stick.contents();
    const auto first = staged(stick, set(6, 8000.0));
    const auto second = staged(stick, move(2, 2500.0));
    check(first->id() != second->id() && staged(stick, clear(2))->id() == second->id(), "a change's id is its track and pad");
    const auto rating = std::make_shared<TrackFieldEditChange>(
        stick.pioneerQ(), stick.engineQ(), stick.file(), "Nachtfahrt", TrackFieldValue{TrackField::Rating, 4, {}},
        findTrackRows(stick.pioneerQ(), stick.engineQ(), stick.file()));
    check(rating->owner() == first->owner(), "a rating can be staged beside a cue");
    const auto result = saved(stick, {first, rating, second}, "two pads and a rating");
    padIs(stick, 6, 8000.0, 352800.0, "two pads and a rating");
    padIs(stick, 2, 2500.0, 110250.0, "two pads and a rating");
    check(stick.enginePad(1)->sample_offset == EnginePad1, "two pads and a rating: pad 1 as it was");
    check(testing::sqlScalar(stick.mdb(), "SELECT rating FROM Track WHERE id = " + stick.engineId) == 80
              && testing::deviceLibraryRowWithCues(stick.rootUtf8(), stick.track.rekordboxId)->rating == std::optional<int>(4),
          "two pads and a rating: the rating too");
    undone(stick, result, before, "two pads and a rating");
}

// --- refusals ------------------------------------------------------------------

void refusedAtStaging()
{
    const Stick stick("refused");
    const TrackRows rows = findTrackRows(stick.pioneerQ(), stick.engineQ(), stick.file());
    const auto refused = [&](const PadEdit &edit, const char *word) {
        const QString why = padEditRefusal(edit, stick.held(std::clamp(edit.pad, 1, 8)), rows);
        check(why.contains(word), std::string("refused with \"") + word + "\": " + why.toStdString());
    };
    refused(set(0, 1000.0), "hot cues 1 to 8");
    refused(set(9, 1000.0), "hot cues 1 to 8");
    refused(set(6, -1.0), "not on the track");
    refused(set(6, std::numeric_limits<double>::quiet_NaN()), "not on the track");
    refused(move(1, 1e15), "not on the track");
    refused(clear(6), "no library holds");
    refused(move(6, 1000.0), "no library holds");
    // rekordbox has a loop on pad 4; Engine's loop 7 is no obstacle.
    for (const PadEdit &edit : {set(4, 1000.0), move(4, 1000.0), clear(4)}) {
        refused(edit, "holds a loop in");
    }
    check(padEditRefusal(set(7, 1000.0), stick.held(7), rows).isEmpty(), "Engine's loop 7 stands beside a cue 7");
    leftAlone(stick,
              std::make_shared<CuePadChange>(stick.pioneerQ(), stick.engineQ(), stick.file(), "Nachtfahrt", set(4, 1000.0), rows,
                                             stick.held(4)),
              {"holds a loop in", "Choose another pad"}, "and at the save as well");

    // The file listed twice: by a library that holds one row for a file, or
    // since the edit.
    for (CatalogRows TrackRows::*library : {&TrackRows::rekordbox, &TrackRows::engine}) {
        TrackRows twice = rows;
        (twice.*library).ids.push_back(99999);
        const QString why = padEditRefusal(set(6, 8000.0), stick.held(6), twice);
        check(why.contains("2 times"), "two rows for one file: " + why.toStdString());
    }
    const auto change = staged(stick, set(6, 8000.0));
    testing::copyOneLibraryRow(stick.rootUtf8(), stick.track.contentId);
    leftAlone(stick, change, {"does not list it the way it did"}, "a second row since");
}

void refusedAtTheSave()
{
    // Another track's row naming the same analysis file.
    const Stick shared("shared-files");
    const auto change = staged(shared, set(6, 8000.0));
    testing::execOnOneLibrary(shared.rootUtf8(),
                              "UPDATE content SET analysisDataFilePath = '" + shared.track.analysisFile
                                  + "' WHERE content_id = (SELECT min(content_id) FROM content WHERE content_id <> "
                                  + shared.track.contentId + ")");
    leftAlone(shared, change, {"uses the same analysis file"}, "another track's row names the files");

    // Replaced, never written into: the fixture's own files are linked here.
    const auto replaced = [](const std::string &file, const std::optional<std::string> &bytes) {
        fs::remove(pathFromUtf8(file));
        if (bytes) {
            std::ofstream(pathFromUtf8(file), std::ios::binary) << *bytes;
        }
    };
    const Stick damaged("damaged");
    const auto onDamaged = staged(damaged, set(6, 8000.0));
    const std::string whole = bytesOf(pathFromUtf8(damaged.dat()));
    replaced(damaged.dat(), whole.substr(0, whole.size() / 2));
    leftAlone(damaged, onDamaged, {"damaged or empty", "Analyse again"}, "a damaged .DAT");
    replaced(damaged.dat(), std::nullopt);
    leftAlone(damaged, onDamaged, {"is not on the stick", "Export the track again"}, "a missing .DAT");
    replaced(damaged.dat(), whole);
    replaced(damaged.ext(), std::string());
    leftAlone(damaged, onDamaged, {"Analyse again"}, "an empty .EXT");

    // The Engine row's hot cues do not read: the save says which row.
    const Stick blob("damaged-engine-row");
    const auto onBlob = staged(blob, set(6, 8000.0));
    check(sqlExec(blob.mdb(), "UPDATE PerformanceData SET quickCues = x'0000008078' WHERE trackId = " + blob.engineId), "the blob");
    leftAlone(blob, onBlob, {"damaged"}, "a damaged Engine row");

    // A library of Engine 1.x beside rekordbox's.
    const Stick old("engine-1x", {true, true, false});
    const auto onOld = staged(old, set(6, 8000.0));
    fs::create_directories(old.engine);
    std::ofstream(old.engine / "m.db") << "an older library";
    leftAlone(old, onOld, {"Engine 1.x", "Let Engine DJ update"}, "Engine 1.x");

    // A library that will not say what it holds: the save stops and nothing
    // has been written.
    const Stick closed("unlookable");
    const auto onClosed = staged(closed, set(6, 8000.0));
    if (testing::makeUnlookable(closed.oneLibraryDb())) {
        const std::string ext = bytesOf(pathFromUtf8(closed.ext()));
        const std::string engine = bytesOf(pathFromUtf8(closed.mdb()));
        const SaveLoopResult result = save(closed, {onClosed});
        check(!result.error.isEmpty() && result.appliedIds.isEmpty(), "unlookable: the save stops: " + result.error.toStdString());
        check(bytesOf(pathFromUtf8(closed.ext())) == ext && bytesOf(pathFromUtf8(closed.mdb())) == engine,
              "unlookable: nothing written");
    }
}

}  // namespace

int main(int argc, char **argv)
{
    seabass::tests::assumeNothingElseRunning();
    if (argc < 2) {
        std::cerr << "usage: cue_pad_change_test <tests/fixtures/one_stick_two_catalogs>\n";
        return 2;
    }
    fixture = pathFromUtf8(argv[1]);
    qputenv("SEABASS_IGNORE_REMOVABLE_MEDIA", "1");
    const fs::path scratch = testing::scratchRoot() / "cue_pad_change_test";
    const std::string cleared = testing::removeWithSticks(scratch);
    check(cleared.empty(), cleared);
    fs::create_directories(scratch);
    testing::sandboxSeabassHome(scratch / "home");
    testing::sandboxSettings(scratch / "config");
    QCoreApplication app(argc, argv);

    const char *only = std::getenv("CUE_PAD_CASE");
    int ran = 0;
    for (const auto &[name, run] : std::vector<std::pair<std::string, std::function<void()>>>{
             {"free-pad", freePad},
             {"taken-pad", takenPad},
             {"move", movedPad},
             {"clear", clearedPad},
             {"one-holds-it", onlyOneHoldsIt},
             {"alone", eachLibraryAlone},
             {"not-listed", notListed},
             {"own-files", oneLibrarysOwnFiles},
             {"several-rows", severalOneLibraryRows},
             {"failing", failingLibrary},
             {"second-not-recorded", secondNotRecorded},
             {"pulled", pulledMidSave},
             {"since-staged", changedSinceStaged},
             {"timelines", engineTimelines},
             {"two-changes", twoChanges},
             {"refused-staging", refusedAtStaging},
             {"refused-save", refusedAtTheSave}}) {
        if (only && name != only) {
            continue;
        }
        const int before = failures;
        run();
        ++ran;
        std::cout << name << (failures == before ? ": passed" : ": FAILED") << std::endl;
    }
    check(ran > 0, "a case of that name");
    testing::removeWithSticks(scratch);
    return failures == 0 ? 0 : 1;
}
