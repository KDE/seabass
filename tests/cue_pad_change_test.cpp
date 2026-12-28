// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// One hot cue pad of a track set, moved, named or cleared in every library of the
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
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iomanip>
#include <iostream>
#include <iterator>
#include <limits>
#include <locale>
#include <map>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include "application/path_key.hpp"
#include "domain/cue_origins.hpp"
#include "domain/matching_policy.hpp"
#include "domain/sync_planning.hpp"
#include "domain/track.hpp"
#include "gui/edit/changes/add_cue_change.hpp"
#include "gui/edit/changes/align_cues_change.hpp"
#include "gui/edit/changes/change_helpers.hpp"
#include "gui/edit/changes/cue_pad_change.hpp"
#include "gui/edit/changes/import_track_change.hpp"
#include "gui/edit/changes/put_back_cues_change.hpp"
#include "gui/edit/changes/reanalyse_track_change.hpp"
#include "gui/edit/changes/sync_plan_change.hpp"
#include "gui/edit/changes/track_field_edit_change.hpp"
#include "gui/edit/changes/track_rows.hpp"
#include "gui/edit/edit_session_registry.hpp"
#include "gui/edit/format_write_session.hpp"
#include "gui/edit/library_edit_session.hpp"
#include "gui/edit/save_context.hpp"
#include "gui/edit/save_loop.hpp"
#include "gui/library_catalog_cache.hpp"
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
#include "infrastructure/rekordbox/anlz_legacy_cue_codec.hpp"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"
#include "infrastructure/rekordbox/pdb_lookup.hpp"
#include "infrastructure/rekordbox/pdb_row_writer.hpp"
#include "infrastructure/rekordbox/rekordbox_cue_writer.hpp"
#include "infrastructure/work_counters.hpp"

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
    // The analysis file OneLibrary's row names.
    std::string oneLibraryAnalysis() const
    {
        return testing::oneLibraryRowWithCues(rootUtf8(), track.contentId).value().analysisFile;
    }
    PadHeld held(int pad) const
    {
        PadHeld held;
        if (has.rekordbox) {
            held.rekordbox = rb::hotCuePadOf(pathToUtf8(pioneer), track.analysisFile, pad).value();
        }
        if (has.oneLibrary) {
            held.oneLibrary = rb::hotCuePadOf(pathToUtf8(pioneer), oneLibraryAnalysis(), pad).value();
        }
        const std::vector<domain::CuePoint> engineCues = cuesIn("engine");
        held.engine = cueOnPad(engineCues, pad, "engine");
        // Engine's loop on the pad, as the page reads it (#516).
        for (const domain::CuePoint &cue : engineCues) {
            if (cue.kind == domain::CuePoint::Kind::Hot && cue.hotCueNumber == pad && cue.isLoop) {
                held.engineLoop = cue;
                break;
            }
        }
        return held;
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

std::uint32_t numberAt(const std::string &bytes, std::size_t at, int size = 4)
{
    std::uint32_t value = 0;
    for (int i = 0; i < size; ++i) {
        value = (value << 8) | static_cast<unsigned char>(bytes.at(at + static_cast<std::size_t>(i)));
    }
    return value;
}

constexpr std::uint32_t Pco2 = 0x50434F32u;
constexpr std::uint32_t Pcob = 0x50434F42u;

// What an analysis file holds, in its order: each entry of a cue list, the
// rest of a list, and any other section, by a name, in the bytes it has. Of
// a list's own bytes not its length and count, which follow its entries.
using Lines = std::vector<std::pair<std::string, std::string>>;
Lines linesOf(const std::string &file)
{
    Lines out;
    for (const auto &section : rb::AnlzFile::readRaw(file).sections) {
        const std::string &bytes = section.rawBytes;
        if (section.fourcc != Pco2 && section.fourcc != Pcob) {
            out.emplace_back(bytes.substr(0, 4), bytes);
            continue;
        }
        const bool newer = section.fourcc == Pco2;
        const std::string list = bytes.substr(0, 4) + " ";
        const std::size_t countAt = newer ? 16 : 18;
        std::size_t at = newer ? 20 : 24;
        std::string header = bytes.substr(0, at);
        testing::putBE(header, 8, 0);
        testing::putBE(header, countAt, 0, 2);
        out.emplace_back(list + "list " + std::to_string(numberAt(bytes, 12)), header);
        for (std::uint32_t left = numberAt(bytes, countAt, 2); left > 0; --left) {
            const std::uint32_t length = numberAt(bytes, at + 8);
            const std::uint32_t pad = numberAt(bytes, at + 12);
            out.emplace_back(list + (pad ? "pad " + std::to_string(pad) : "memory cue"), bytes.substr(at, length));
            at += length;
        }
        check(at == bytes.size() && numberAt(bytes, 8) == bytes.size(), file + ": the list's length and count are its entries'");
    }
    return out;
}

// The one entry newer players have on the pad, in its bytes.
std::string newerEntryOf(const Stick &stick, int pad)
{
    std::string out;
    for (const auto &[name, bytes] : linesOf(stick.ext())) {
        if (name == "PCO2 pad " + std::to_string(pad)) {
            check(out.empty(), "two entries for " + name);
            out = bytes;
        }
    }
    check(!out.empty(), "an entry for pad " + std::to_string(pad));
    return out;
}

// exportLibrary.db's cues and the bank lists they are in, whole, but for
// the pad `pad` of the track's own rows.
std::string oneLibraryBut(const Stick &stick, int pad)
{
    namespace ol = infrastructure::onelibrary;
    const std::string file = pathToUtf8(stick.oneLibraryDb());
    ol::SqlCipherLibrary lib;
    ol::SqlCipherDb db(lib, file, /*readOnly=*/true);
    db.exec(ol::oneLibraryKeyPragma(file));
    const std::string edited = "SELECT cue_id FROM cue WHERE kind = " + std::to_string(pad)
        + " AND content_id IN (SELECT content_id FROM content WHERE path = (SELECT path FROM content WHERE content_id = "
        + stick.track.contentId + "))";
    std::string out;
    for (const auto &[sql, columns] :
         {std::pair<std::string, int>{"SELECT cue_id, content_id, kind, inUsec, outUsec, colorTableIndex, isActiveLoop, "
                                      "cueComment FROM cue WHERE cue_id NOT IN (" + edited + ") ORDER BY cue_id", 8},
          std::pair<std::string, int>{"SELECT hotCueBankList_id, cue_id, sequenceNo FROM hotCueBankList_cue WHERE cue_id NOT IN ("
                                      + edited + ") ORDER BY hotCueBankList_id, cue_id", 3}}) {
        ol::SqlCipherStatement rows(db, sql);
        while (rows.step()) {
            for (int i = 0; i < columns; ++i) {
                out += (rows.columnIsNull(i) ? "NULL" : rows.columnText(i)) + "|";
            }
            out += "\n";
        }
        out += "\n";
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
    std::map<std::string, Lines> files;
    std::string oneLibrary;
    std::string engine;
};
Kept allBut(const Stick &stick, int pad)
{
    Kept kept;
    std::vector<std::string> analysis;
    if (stick.has.rekordbox) {
        analysis.push_back(stick.track.analysisFile);
    }
    if (stick.has.oneLibrary) {
        analysis.push_back(stick.oneLibraryAnalysis());
        kept.oneLibrary = oneLibraryBut(stick, pad);
    }
    for (const std::string &name : analysis) {
        for (const std::string &file : {rb::extAnlzPath(pathToUtf8(stick.pioneer), name), rb::datAnlzPath(pathToUtf8(stick.pioneer), name)}) {
            Lines lines = linesOf(file);
            std::erase_if(lines, [&](const auto &line) { return line.first.ends_with(" pad " + std::to_string(pad)); });
            kept.files[file] = std::move(lines);
        }
    }
    if (stick.has.engine) {
        kept.engine = stick.engineBut(pad);
    }
    return kept;
}
void sameBut(const Stick &stick, const Kept &before, int pad, const std::string &what)
{
    const Kept after = allBut(stick, pad);
    for (const auto &[file, lines] : before.files) {
        const auto now = after.files.find(file);
        if (now == after.files.end() || now->second.size() != lines.size()) {
            check(false, what + ": as many other cues and sections in " + file);
            continue;
        }
        for (std::size_t i = 0; i < lines.size(); ++i) {
            check(now->second[i] == lines[i], what + ": " + lines[i].first + " of " + file + " byte for byte, where it was");
        }
    }
    check(after.oneLibrary == before.oneLibrary,
          what + ": OneLibrary's other cues and bank links\n" + before.oneLibrary + "became\n" + after.oneLibrary);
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
        check(same(at(held.rekordbox.newer), ms, 0.51), what + ": DeviceLibrary has " + said(at(held.rekordbox.newer)));
        const auto legacy = legacyPads(stick);
        const auto in = legacy.find(static_cast<std::uint32_t>(pad));
        check(same(in == legacy.end() ? std::nullopt : std::optional<double>(in->second), ms, 0.51),
              what + ": and the list older players read");
        // Its own files, where OneLibrary has others.
        check(same(at(held.rekordbox.older), ms, 0.51), what + ": as the edit reads it " + said(at(held.rekordbox.older)));
    }
    if (stick.has.oneLibrary) {
        check(same(at(held.oneLibrary.newer), ms, 0.51), what + ": OneLibrary has " + said(at(held.oneLibrary.newer)));
        check(same(at(held.oneLibrary.older), ms, 0.51), what + ": and for older players " + said(at(held.oneLibrary.older)));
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
PadEdit label(int pad, std::optional<std::string> name, std::optional<std::string> color = {})
{
    return {PadEdit::Kind::Label, pad, 0.0, std::move(name), std::move(color)};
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
    check(now.rekordbox.newer && now.rekordbox.newer->color.empty() && now.rekordbox.newer->comment.empty(), "free pad: no colour or name of its own");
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
    check(now.rekordbox.newer && now.rekordbox.newer->comment.empty() && now.rekordbox.newer->color.empty(),
          "taken pad: neither name nor colour of the cue that was there");
    check(now.oneLibrary.newer && now.oneLibrary.newer->comment.empty() && now.oneLibrary.newer->color.empty(), "taken pad: nor in OneLibrary");
    check(stick.enginePad(1)->label != "Eins", "taken pad: nor in Engine");
    undone(stick, result, before, "taken pad");

    // Where the old one is, in its colour: still a new cue, the bytes one gets
    // on a pad that was free, but for its number in the list.
    saved(stick, {staged(stick, set(1, 1000.0, {}, "#305AFF"))}, "same place");
    const auto padOne = [&] { return newerEntryOf(stick, 1).replace(30, 2, "no"); };
    const std::string onTaken = padOne();
    saved(stick, {staged(stick, clear(1))}, "same place, cleared");
    saved(stick, {staged(stick, set(1, 1000.0, {}, "#305AFF"))}, "same place, on a free pad");
    check(padOne() == onTaken, "same place: nothing of the old cue is left");
    const Stick again("taken-pad-named");
    const auto beforeNamed = again.contents();
    const auto named = saved(again, {staged(again, set(2, 2500.0, "Einstieg", "#305AFF"))}, "named");
    padIs(again, 2, 2500.0, 110250.0, "named");
    const PadHeld with = again.held(2);
    check(with.rekordbox.newer && with.rekordbox.newer->comment == "Einstieg" && with.oneLibrary.newer && with.oneLibrary.newer->comment == "Einstieg"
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
    check(now.rekordbox.newer && now.rekordbox.newer->comment == testing::DjName && now.rekordbox.newer->color == was.rekordbox.newer->color,
          "move: DeviceLibrary keeps the name and the colour");
    check(now.oneLibrary.newer && now.oneLibrary.newer->comment == testing::DjName && now.oneLibrary.newer->color == was.oneLibrary.newer->color,
          "move: OneLibrary does");
    check(stick.enginePad(1)->label == "Eins" && stick.enginePad(1)->color == djinterop::pad_color(0x12, 0x34, 0x56, 0xff),
          "move: Engine does");
    check(stick.contents().at("cue origins") == "none", "move: a place chosen by hand is not recorded for Put Back");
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
    const auto ext = bytesOf(pathFromUtf8(stick.ext()));
    const auto dat = bytesOf(pathFromUtf8(stick.dat()));
    const auto result = saved(stick, {staged(stick, move(3, 5000.0))}, "one holds it");
    padIs(stick, 3, std::nullopt, 220500.0, "one holds it");
    check(bytesOf(pathFromUtf8(stick.ext())) == ext && bytesOf(pathFromUtf8(stick.dat())) == dat, "one holds it: the analysis files as they were");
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
                for (const auto *cue : {&now.rekordbox.newer, &now.oneLibrary.newer, &now.engine}) {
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
    const PadHeld held;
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
    const Kept others = allBut(stick, 6);
    const auto result = saved(stick, {staged(stick, set(6, 8000.0))}, "own files");
    padIs(stick, 6, 8000.0, 352800.0, "own files");
    sameBut(stick, others, 6, "own files");
    const PadHeld second = stick.held(2);
    check(second.rekordbox.newer && std::fabs(second.rekordbox.newer->positionMs - 2000.0) < 0.51 && second.oneLibrary.newer
              && std::fabs(second.oneLibrary.newer->positionMs - 2250.0) < 0.51,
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
        for (const std::string &row : {stick.track.contentId, second.value_or("0")}) {
            const auto table = cueTableOf(stick, row);
            const auto has = [&](std::array<std::int64_t, 3> cue) { return std::count(table.begin(), table.end(), cue) == 1; };
            check(table.size() == 2 && has({1, 1500000, 0}) && has({2, 2000000, 7}),
                  "rows together: row " + row + " has the new cue without the old one's colour, and the others with theirs");
        }
        undone(stick, result, before, "rows together");
        const auto recoloured = saved(stick, {staged(stick, label(1, {}, "#10B176"))}, "rows together, another colour");
        for (const std::string &row : {stick.track.contentId, second.value_or("0")}) {
            const auto table = cueTableOf(stick, row);
            const auto has = [&](std::array<std::int64_t, 3> cue) { return std::count(table.begin(), table.end(), cue) == 1; };
            check(table.size() == 2 && has({1, 1000000, 0}) && has({2, 2000000, 7}),
                  "rows together: row " + row + " has its cue where it was, without the old colour's number");
        }
        undone(stick, recoloured, before, "rows together, another colour");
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
    for (const std::string which : {"second", "second-own-files", "third"}) {
        const std::string what = which + " library fails";
        const bool third = which == "third";
        const Stick stick("fails-" + which);
        if (which == "second-own-files") {
            // Its analysis files are written before its table refuses.
            check(testing::giveOneLibraryItsOwnAnalysis(stick.rootUtf8(), stick.track.rekordboxId, false).has_value(), what + ": own files");
        }
        if (third) {
            check(sqlExec(stick.mdb(), "CREATE TRIGGER seabass_test_no_cues BEFORE UPDATE OF quickCues ON PerformanceData "
                                       "BEGIN SELECT RAISE(ABORT, 'refused by the test'); END;"),
                  what + ": the trigger");
        } else {
            for (const std::string on : {"INSERT", "UPDATE"}) {
                testing::execOnOneLibrary(stick.rootUtf8(), "CREATE TRIGGER seabass_test_no_" + on + " BEFORE " + on + " ON cue "
                                                            "BEGIN SELECT RAISE(ABORT, 'refused by the test'); END;");
            }
        }
        std::vector<PadEdit> edits{set(1, 1500.0), move(1, 3000.0)};
        if (third) {
            edits.push_back(label(1, "Neu"));
        }
        for (const PadEdit &edit : edits) {
            const auto change = staged(stick, edit);
            const auto before = stick.contents();
            int written = 0;
            rb::RekordboxCueWriter::setAfterWriteForTesting([&](const std::string &) { ++written; });
            const SaveLoopResult result = save(stick, {change});
            rb::RekordboxCueWriter::setAfterWriteForTesting({});
            check(written > 0, what + ": the first library was written");
            check(result.rolledBack && result.failedId == change->id() && result.error.contains("could not be written in")
                      && result.error.contains(third ? "Engine" : "OneLibrary") && !result.error.contains("refused by the test"),
                  what + ": the save fails and goes back: " + result.error.toStdString());
            sameContents(stick, before, what);
        }
    }
}

// The one hot list of a generation in an analysis file, changed by `change`,
// as something other than Seabass's save leaves it.
void changeList(const std::string &path, std::uint32_t fourcc, std::uint32_t type, const std::function<void(std::string &)> &change)
{
    rb::AnlzFile file = rb::AnlzFile::readRaw(path);
    bool found = false;
    for (auto &section : file.sections) {
        if (!found && section.fourcc == fourcc && numberAt(section.rawBytes, 12) == type) {
            change(section.rawBytes);
            found = true;
        }
    }
    check(found, "a list to change in " + path);
    file.writeRaw(path);
}
// The pad's cue moved for older players alone.
void moveOlder(const Stick &stick, int pad, int deltaMs)
{
    changeList(pad <= 3 ? stick.dat() : stick.ext(), Pcob, 1, [&](std::string &bytes) {
        for (std::size_t at = 24; at + 56 <= bytes.size(); at += 56) {
            if (numberAt(bytes, at + 12) == static_cast<std::uint32_t>(pad)) {
                testing::putBE(bytes, at + 32, numberAt(bytes, at + 32) + static_cast<std::uint32_t>(deltaMs));
            }
        }
    });
}
// The track with the analysis files of a real export.
void useExport(const Stick &stick, const std::string &folder)
{
    const fs::path from = fixture.parent_path() / "anonymized_library" / "rekordbox" / "USBANLZ" / pathFromUtf8(folder);
    for (const auto &[name, to] : {std::pair<const char *, std::string>{"ANLZ0000.EXT", stick.ext()},
                                   std::pair<const char *, std::string>{"ANLZ0000.DAT", stick.dat()}}) {
        fs::remove(pathFromUtf8(to));  // may be the fixture's own, linked
        fs::copy_file(from / name, pathFromUtf8(to));
    }
}

// Newer and older players' lists that disagree: only the edited pad's
// entries change, in both, and neither list is made from the other.
void differingLists()
{
    {
        // Every pad some 52 ms later for older players, and a memory cue
        // only newer ones have.
        const Stick stick("lists-52ms");
        useExport(stick, "P00E/000204C6");
        const PadHeld was = stick.held(2);
        check(was.rekordbox.newer && was.rekordbox.newer->positionMs == 1731.0 && was.rekordbox.older
                  && was.rekordbox.older->positionMs == 1783.0, "52 ms: the export has pad 2 at two places");
        const auto before = stick.contents();
        for (const PadEdit &edit : {move(2, 3000.0), set(1, 1500.0), move(5, 20000.0), clear(2), clear(8)}) {
            const std::string what = "52 ms: pad " + std::to_string(edit.pad);
            const Kept others = allBut(stick, edit.pad);
            const bool cleared = edit.kind == PadEdit::Kind::Clear;
            // Engine has no pad 8.
            const bool inEngine = !cleared && stick.held(edit.pad).engine.has_value();
            const auto result = saved(stick, {staged(stick, edit)}, what);
            padIs(stick, edit.pad, cleared ? std::nullopt : std::optional<double>(edit.positionMs),
                  inEngine ? std::optional<double>(edit.positionMs * 44.1) : std::nullopt, what);
            sameBut(stick, others, edit.pad, what);
            undone(stick, result, before, what);
        }
    }
    {
        // Pads 2 and 5 at one place, for newer players only.
        const Stick stick("lists-newer-only");
        useExport(stick, "P02B/0000658F");
        const PadHeld was = stick.held(2);
        check(was.rekordbox.newer && !was.rekordbox.older, "newer only: the export has pad 2 in one list");
        const auto before = stick.contents();
        for (const PadEdit &edit : {move(2, 3000.0), set(5, 8000.0), set(6, 8000.0), clear(5)}) {
            const std::string what = "newer only: pad " + std::to_string(edit.pad);
            const Kept others = allBut(stick, edit.pad);
            const bool cleared = edit.kind == PadEdit::Kind::Clear;
            const auto result = saved(stick, {staged(stick, edit)}, what);
            padIs(stick, edit.pad, cleared ? std::nullopt : std::optional<double>(edit.positionMs),
                  cleared ? std::nullopt : std::optional<double>(edit.positionMs * 44.1), what);
            sameBut(stick, others, edit.pad, what + ", the other one still in one list");
            undone(stick, result, before, what);
        }
    }

    // A memory cue only older players have, too near another for the reader
    // to tell it from that one.
    const Stick closeBy("lists-memory");
    changeList(closeBy.dat(), Pcob, 0, [](std::string &bytes) {
        auto cues = rb::AnlzLegacyCueCodec::decodeCues(bytes);
        rb::LegacyCueEntry second;
        second.timeMs = 4200;
        cues.insert(cues.begin() + 1, second);
        bytes = rb::AnlzLegacyCueCodec::encodeCues(cues, rb::CueListTypeMemory);
    });
    for (const PadEdit &edit : {set(6, 8000.0), move(1, 1500.0)}) {
        const Kept others = allBut(closeBy, edit.pad);
        saved(closeBy, {staged(closeBy, edit)}, "a second memory cue");
        sameBut(closeBy, others, edit.pad, "a second memory cue");
    }

    // The edited pad itself at two places: one cue up to 500 ms, two above.
    const Stick apart("lists-apart");
    const auto noticed = staged(apart, move(2, 3000.0));
    moveOlder(apart, 2, 500);
    leftAlone(apart, noticed, {"hot cue 2 in", "Open Browse Library again"}, "moved for older players only, since the edit");
    const auto before = apart.contents();
    const Kept others = allBut(apart, 2);
    const auto result = saved(apart, {staged(apart, move(2, 3000.0))}, "500 ms apart");
    padIs(apart, 2, 3000.0, 132300.0, "500 ms apart");
    sameBut(apart, others, 2, "500 ms apart");
    undone(apart, result, before, "500 ms apart");
    moveOlder(apart, 2, 1);
    const TrackRows rows = findTrackRows(apart.pioneerQ(), apart.engineQ(), apart.file());
    for (const PadEdit &edit : {set(2, 3000.0), move(2, 3000.0), clear(2)}) {
        leftAlone(apart, std::make_shared<CuePadChange>(apart.pioneerQ(), apart.engineQ(), apart.file(), "Nachtfahrt", edit, rows,
                                                        apart.held(2)),
                  {"two different cue points on pad 2", "newer players show a hot cue at 0:02.0", "older ones a hot cue at 0:02.5",
                   "Export the track again"},
                  "501 ms apart");
    }

    // The old list in the .EXT damaged: its pads are not known. With a count
    // too high the whole file does not read; with one too low (pads 4 and 5
    // there, one counted) it does, and only the look at that list notices.
    for (const std::uint32_t count : {7u, 1u}) {
        const std::string what = "a damaged old list in the .EXT, count " + std::to_string(count);
        const Stick damaged("lists-damaged-" + std::to_string(count));
        const auto onDamaged = staged(damaged, set(6, 8000.0));
        changeList(damaged.ext(), Pcob, 1, [&](std::string &bytes) {
            check(numberAt(bytes, 18, 2) == 2, what + ": two pads to start with");
            testing::putBE(bytes, 18, count, 2);
        });
        leftAlone(damaged, onDamaged, {"Analyse again repairs the file"}, what);
    }
}

// Rows of exportLibrary.db, value after value.
std::vector<std::string> oneLibraryValues(const Stick &stick, const std::string &sql, int columns)
{
    namespace ol = infrastructure::onelibrary;
    const std::string file = pathToUtf8(stick.oneLibraryDb());
    ol::SqlCipherLibrary lib;
    ol::SqlCipherDb db(lib, file, /*readOnly=*/true);
    db.exec(ol::oneLibraryKeyPragma(file));
    ol::SqlCipherStatement query(db, sql);
    std::vector<std::string> out;
    while (query.step()) {
        for (int i = 0; i < columns; ++i) {
            out.push_back(query.columnIsNull(i) ? "NULL" : query.columnText(i));
        }
    }
    return out;
}

// rekordbox's other ways of saying a cue's place, and a beat loop's length, all
// filled as no row of the fixture has them: gone with the old place, and another pad's stay.
void placeColumns()
{
    const Stick stick("place-columns");
    const std::string row = stick.track.contentId;
    // As rekordbox spells them, the one capital O among it.
    const std::vector<std::string> names{
        "in150FramePerSec",             "out150FramePerSec",
        "inMpegFrameNumber",            "outMpegFrameNumber",
        "inMpegAbs",                    "outMpegAbs",
        "inDecodingStartFramePosition", "outDecodingStartFramePosition",
        "inFileOffsetInBlock",          "OutFileOffsetInBlock",
        "inNumberOfSampleInBlock",      "outNumberOfSampleInBlock",
        "beatLoopNumerator",            "beatLoopDenominator"};
    std::string columns;
    for (const std::string &name : names) {
        columns += (columns.empty() ? "" : ", ") + name;
    }
    const int count = static_cast<int>(names.size());
    const auto placesOf = [&](int pad) {
        return oneLibraryValues(stick, "SELECT " + columns + " FROM cue WHERE content_id = " + row + " AND kind = "
                                           + std::to_string(pad), count);
    };
    testing::execOnOneLibrary(stick.rootUtf8(), "DELETE FROM cue WHERE content_id = " + row);
    std::map<int, std::vector<std::string>> was;
    for (const int pad : {1, 2}) {
        std::string values;
        for (int i = 0; i < count; ++i) {
            was[pad].push_back(std::to_string(pad * 100 + i));
            values += ", " + was[pad].back();
        }
        const std::string usec = std::to_string(pad * 1000000);
        testing::execOnOneLibrary(stick.rootUtf8(), "INSERT INTO cue (content_id, isActiveLoop, kind, colorTableIndex, inUsec, outUsec, "
                                                        + columns + ") VALUES (" + row + ", 0, " + std::to_string(pad) + ", 0, "
                                                        + usec + ", " + usec + values + ")");
        check(placesOf(pad) == was[pad], "place columns: all fourteen filled for pad " + std::to_string(pad));
    }
    const auto before = stick.contents();
    for (const PadEdit &edit : {move(1, 3000.0), set(1, 1500.0)}) {
        const std::string what = edit.kind == PadEdit::Kind::Move ? "place columns, moved" : "place columns, set";
        const auto result = saved(stick, {staged(stick, edit)}, what);
        const std::vector<std::string> now = placesOf(1);
        check(now.size() == names.size(), what + ": one row for the pad");
        for (std::size_t i = 0; i < now.size() && i < names.size(); ++i) {
            check(now[i] == "NULL", what + ": " + names[i] + " is not the old place's " + now[i]);
        }
        check(placesOf(2) == was[2], what + ": pad 2 keeps its own");
        undone(stick, result, before, what);
    }
}

// A bank link left naming the very cue_id SQLite would hand out next: a cue
// set on a free pad does not turn up in that bank.
void orphanLink()
{
    const Stick stick("orphan-link");
    const std::string row = stick.track.contentId;
    testing::execOnOneLibrary(stick.rootUtf8(), "DELETE FROM cue WHERE content_id = " + row);
    testing::execOnOneLibrary(stick.rootUtf8(), "DELETE FROM hotCueBankList_cue");
    testing::execOnOneLibrary(stick.rootUtf8(), "INSERT INTO hotCueBankList_cue (hotCueBankList_id, cue_id, sequenceNo) "
                                                "SELECT 1, ifnull(max(cue_id), 0) + 1, 1 FROM cue");
    const auto links = [&] { return oneLibraryValues(stick, "SELECT cue_id FROM hotCueBankList_cue", 1); };
    const std::vector<std::string> orphan = links();
    check(orphan.size() == 1, "orphan link: one link, to no cue");
    const auto before = stick.contents();
    const auto result = saved(stick, {staged(stick, set(6, 8000.0))}, "orphan link");
    const auto ids = oneLibraryValues(stick, "SELECT cue_id FROM cue WHERE kind = 6 AND content_id = " + row, 1);
    check(ids.size() == 1 && ids != orphan, "orphan link: the new cue has a cue_id the bank does not name");
    check(links() == orphan, "orphan link: the bank list is as it was");
    undone(stick, result, before, "orphan link");
}

// OneLibrary's own table: the pad's row stays the row it is, with its bank
// links, until it is cleared; no other row and link changes (sameBut()).
void bankLinks()
{
    const Stick stick("bank-links");
    const std::string row = stick.track.contentId;
    testing::execOnOneLibrary(stick.rootUtf8(), "DELETE FROM cue WHERE content_id = " + row);
    for (const char *cue : {"1, 5, 'Eins', 1000000, 1000000", "2, 7, 'Zwei', 2000000, 2000000", "0, 0, NULL, 4000000, 4000000"}) {
        testing::execOnOneLibrary(stick.rootUtf8(), "INSERT INTO cue (content_id, isActiveLoop, kind, colorTableIndex, cueComment, "
                                                    "inUsec, outUsec) VALUES (" + row + ", 0, " + cue + ")");
    }
    testing::execOnOneLibrary(stick.rootUtf8(), "INSERT INTO hotCueBankList_cue (hotCueBankList_id, cue_id, sequenceNo) "
                                                "SELECT 1, cue_id, kind FROM cue WHERE kind > 0 AND content_id = " + row);
    const auto rowsOf = [&](const std::string &sql, int columns) { return oneLibraryValues(stick, sql, columns); };
    const auto padRow = [&](int pad) {
        return rowsOf("SELECT cue_id, inUsec, colorTableIndex, cueComment, (SELECT count(*) FROM hotCueBankList_cue AS bank "
                      "WHERE bank.cue_id = cue.cue_id) FROM cue WHERE content_id = " + row + " AND kind = " + std::to_string(pad), 5);
    };
    const std::vector<std::string> was = padRow(1);
    check(was.size() == 5 && was[4] == "1", "bank links: pad 1 is in a bank list");
    const std::string id = was.empty() ? std::string() : was[0];
    const auto before = stick.contents();
    using Row = std::vector<std::string>;
    for (const auto &[edit, after] : {std::pair<PadEdit, Row>{move(1, 3000.0), {id, "3000000", "5", "Eins", "1"}},
                                      std::pair<PadEdit, Row>{set(1, 1500.0, "Neu"), {id, "1500000", "0", "Neu", "1"}},
                                      std::pair<PadEdit, Row>{label(1, "Neu"), {id, "1000000", "5", "Neu", "1"}},
                                      std::pair<PadEdit, Row>{label(1, ""), {id, "1000000", "5", "NULL", "1"}},
                                      std::pair<PadEdit, Row>{label(1, {}, "#10B176"), {id, "1000000", "0", "Eins", "1"}},
                                      std::pair<PadEdit, Row>{PadEdit{PadEdit::Kind::Move, 1, 3000.0, "Neu", {}},
                                                              {id, "3000000", "5", "Neu", "1"}},
                                      std::pair<PadEdit, Row>{clear(1), {}}}) {
        const Kept others = allBut(stick, 1);
        const auto result = saved(stick, {staged(stick, edit)}, "bank links");
        check(padRow(1) == after, "bank links: pad 1's row and link");
        const QString notes = result.notes.join('\n');
        check(edit.kind == PadEdit::Kind::Clear ? notes.contains("hot cue banks") && notes.contains("pad A at") : notes.isEmpty(),
              "bank links: the summary names a link that went, and no other: " + notes.toStdString());
        sameBut(stick, others, 1, "bank links");
        undone(stick, result, before, "bank links");
    }
    // The cleared pad's link goes with its row, not left without one.
    saved(stick, {staged(stick, clear(1))}, "bank links, cleared");
    check(rowsOf("SELECT count(*) FROM hotCueBankList_cue WHERE cue_id = " + id, 1) == std::vector<std::string>{"0"},
          "bank links: a cleared pad's link goes with it");
}

// The record of a track whose cues on `pads` Align moved in the library.
void alignMoved(const Stick &stick, const std::string &format, const std::vector<int> &pads)
{
    domain::Track row;
    row.format = format;
    row.filePath = stick.file();
    row.analysisFile = format == "engine" ? std::string() : stick.track.analysisFile;
    const std::vector<CuePoint> now = stick.cuesIn(format);
    std::vector<CuePoint> first = now;
    for (CuePoint &cue : first) {
        if (cue.kind == CuePoint::Kind::Hot && std::count(pads.begin(), pads.end(), cue.hotCueNumber)) {
            cue.positionMs += 20.0;
            cue.loopEndMs += cue.isLoop ? 20.0 : 0.0;
        }
    }
    infrastructure::local::recordCueMovesNow(pathToUtf8(format == "engine" ? stick.engine : stick.pioneer), row, first, now,
                                             "align-cues");
}

// Put Back offers no cue the user set, moved or cleared by hand, and the
// pad's older lines go; those of other pads and of Engine's loop stay.
void originsEnd()
{
    const Stick stick("origins");
    alignMoved(stick, "rekordbox", {1, 2});
    alignMoved(stick, "engine", {1});
    // The lines as "library, pad, loop".
    const auto lines = [&] {
        std::vector<std::string> out;
        for (const domain::CueOrigin &line : originsOf(stick)) {
            out.push_back((line.library == "engine" ? "engine " : "rekordbox ") + std::to_string(line.origin.hotCueNumber)
                          + (line.origin.isLoop ? " loop" : ""));
        }
        std::sort(out.begin(), out.end());
        return out;
    };
    using Names = std::vector<std::string>;
    check(lines() == Names{"engine 1", "engine 1 loop", "rekordbox 1", "rekordbox 2"}, "origins: Align's lines to start with");
    const auto before = stick.contents();
    for (const PadEdit &edit : {set(1, 1500.0), move(1, 3000.0), clear(1)}) {
        const auto result = saved(stick, {staged(stick, edit)}, "origins");
        check(lines() == Names{"engine 1 loop", "rekordbox 2"}, "origins: the pad's lines go, the others stay");
        undone(stick, result, before, "origins");
    }
    // Nothing of the pad in the record: it is not written.
    int written = 0;
    infrastructure::local::setCueOriginsAfterWriteHookForTesting([&](const std::string &) { ++written; });
    saved(stick, {staged(stick, set(6, 8000.0))}, "origins, another pad");
    check(written == 0 && stick.contents().at("cue origins") == before.at("cue origins"), "origins: another pad's edit leaves the record alone");
    // Both pads in one save, the last line of rekordbox's gone too.
    saved(stick, {staged(stick, move(2, 2500.0)), staged(stick, clear(1))}, "origins, two pads");
    infrastructure::local::setCueOriginsAfterWriteHookForTesting({});
    check(lines() == Names{"engine 1 loop"}, "origins: two pads in one save");
}

// --- another name or colour ---------------------------------------------------

// The pad's entries in the lists older players read, in their bytes.
Lines olderEntriesOf(const Stick &stick, int pad)
{
    Lines out;
    for (const std::string &file : {stick.ext(), stick.dat()}) {
        for (const auto &line : linesOf(file)) {
            if (line.first == "PCOB pad " + std::to_string(pad)) {
                out.push_back(line);
            }
        }
    }
    return out;
}

// Where the pad's cue is in each list of each library, to the last digit.
std::string placesOf(const Stick &stick, int pad)
{
    const PadHeld held = stick.held(pad);
    std::ostringstream out;
    // Read below with a point, in every language.
    out.imbue(std::locale::classic());
    out << std::fixed << std::setprecision(6);
    for (const std::optional<CuePoint> *cue :
         {&held.rekordbox.newer, &held.rekordbox.older, &held.oneLibrary.newer, &held.oneLibrary.older}) {
        if (*cue) {
            out << (*cue)->positionMs << " ";
        } else {
            out << "none ";
        }
    }
    const auto engine = stick.has.engine ? stick.enginePad(pad) : std::nullopt;
    out << "Engine ";
    if (engine) {
        out << std::defaultfloat << std::setprecision(17) << engine->sample_offset;
    }
    return out.str();
}

// The cue on the pad in another name or colour: no library's place for it
// changes, nor what was not chosen, nor where the record has it first.
void labelKeepsPlace()
{
    using Text = std::optional<std::string>;
    struct Case
    {
        PadEdit edit;
        Text name;  // nothing: the one each library has
        Text color;
        Text engineColor;
        const char *description;
    };
    {
        const Stick stick("label");
        alignMoved(stick, "rekordbox", {1, 2});
        alignMoved(stick, "engine", {1});
        const auto before = stick.contents();
        const std::vector<domain::CueOrigin> lines = originsOf(stick);
        check(lines.size() == 4, "label: a record to start with");
        const PadHeld was = stick.held(1);
        const std::string places = placesOf(stick, 1);
        const Lines older = olderEntriesOf(stick, 1);
        check(older.size() == 1, "label: one entry for older players");
        const std::string entry = newerEntryOf(stick, 1);
        const Kept others = allBut(stick, 1);
        for (const Case &one : std::vector<Case>{
                 {label(1, "Neu \xc3\xbc"), "Neu \xc3\xbc", {}, {}, "Change the name of hot cue 1 of \"Nachtfahrt\""},
                 {label(1, {}, "#10B176"), {}, "#10B176", "#10B176", "Change the colour of hot cue 1 of \"Nachtfahrt\""},
                 {label(1, "Neu", "#10B176"), "Neu", "#10B176", "#10B176",
                  "Change the name and colour of hot cue 1 of \"Nachtfahrt\""},
                 {label(1, ""), "", {}, {}, "Change the name of hot cue 1 of \"Nachtfahrt\""},
                 {label(1, "Cue 1"), "", {}, {}, "Change the name of hot cue 1 of \"Nachtfahrt\""},
                 {label(1, "Zwei\nZeilen"), "Zwei Zeilen", {}, {}, "Change the name of hot cue 1 of \"Nachtfahrt\""},
                 // Engine's own for pad 1, as it shows no cue without one.
                 {label(1, {}, ""), {}, "", "#F4D338", "Change the colour of hot cue 1 of \"Nachtfahrt\""}}) {
            const std::string what = "label, name " + one.edit.name.value_or("kept") + ", colour " + one.edit.color.value_or("kept");
            const auto change = staged(stick, one.edit);
            check(change->description() == one.description, what + ": " + change->description().toStdString());
            const auto result = saved(stick, {change}, what);
            check(result.notes.isEmpty() && result.infoClauses.isEmpty(), what + ": nothing to say");
            check(placesOf(stick, 1) == places, what + ": at " + placesOf(stick, 1) + ", was at " + places);
            check(olderEntriesOf(stick, 1) == older, what + ": older players' entry byte for byte");
            sameBut(stick, others, 1, what);
            const PadHeld now = stick.held(1);
            for (const auto &[is, had, color] :
                 {std::tuple<std::optional<CuePoint>, std::optional<CuePoint>, Text>{now.rekordbox.newer, was.rekordbox.newer, one.color},
                  std::tuple<std::optional<CuePoint>, std::optional<CuePoint>, Text>{now.oneLibrary.newer, was.oneLibrary.newer, one.color},
                  std::tuple<std::optional<CuePoint>, std::optional<CuePoint>, Text>{now.engine, was.engine, one.engineColor}}) {
                check(is && had && domain::withoutTrailingNuls(is->comment) == one.name.value_or(domain::withoutTrailingNuls(had->comment)),
                      what + ": the name is " + (is ? is->comment : "gone"));
                check(is && had && is->color == color.value_or(had->color), what + ": the colour is " + (is ? is->color : "gone"));
            }
            // All of the entry before its name but its length, and the colour's
            // number when that is new.
            const auto fixedPart = [&](std::string bytes) {
                if (one.edit.color) {
                    bytes.replace(28, 1, "c");
                }
                return bytes.substr(0, 8) + bytes.substr(12, 28);
            };
            check(fixedPart(newerEntryOf(stick, 1)) == fixedPart(entry), what + ": the rest of the entry is what it was");
            // And what follows the name, its colour with its number.
            const auto afterName = [](const std::string &bytes) { return bytes.substr(44 + numberAt(bytes, 40)); };
            if (!one.edit.color) {
                check(afterName(newerEntryOf(stick, 1)) == afterName(entry), what + ": and the colour's bytes");
            }
            // The places of the record stay, its lines of the pad's cue get
            // what was chosen.
            std::vector<domain::CueOrigin> expected = lines;
            for (domain::CueOrigin &line : expected) {
                const bool engine = line.library == "engine";
                if (line.origin.hotCueNumber == 1 && !(engine && line.origin.isLoop)) {
                    line.origin.comment = one.name.value_or(line.origin.comment);
                    line.origin.color = (engine ? one.engineColor : one.color).value_or(line.origin.color);
                }
            }
            check(originsOf(stick) == expected, what + ": the record keeps where it first was, with the new name and colour");
            undone(stick, result, before, what);
        }

        // With a Move, in one edit.
        const auto result = saved(stick, {staged(stick, {PadEdit::Kind::Move, 1, 3000.0, "Neu", "#10B176"})}, "moved and named");
        padIs(stick, 1, 3000.0, 132300.0, "moved and named");
        sameBut(stick, others, 1, "moved and named");
        const PadHeld now = stick.held(1);
        for (const std::optional<CuePoint> &cue : {now.rekordbox.newer, now.oneLibrary.newer, now.engine}) {
            check(cue && cue->comment == "Neu" && cue->color == "#10B176", "moved and named: in every library");
        }
        undone(stick, result, before, "moved and named");
    }
    {
        // An export with the cue some 52 ms later for older players.
        const Stick stick("label-52ms");
        useExport(stick, "P00E/000204C6");
        const std::string places = placesOf(stick, 2);
        const Kept others = allBut(stick, 2);
        saved(stick, {staged(stick, label(2, "Neu", "#10B176"))}, "label, 52 ms");
        check(placesOf(stick, 2) == places && places.starts_with("1731.000000 1783.000000 "), "label, 52 ms: at " + placesOf(stick, 2));
        const PadHeld now = stick.held(2);
        check(now.rekordbox.newer && now.rekordbox.newer->comment == "Neu" && now.rekordbox.newer->color == "#10B176", "label, 52 ms: named");
        sameBut(stick, others, 2, "label, 52 ms");
    }
    {
        // OneLibrary's cue elsewhere, in files of its own, and Engine's at a
        // sample no millisecond gives, behind an MP3's lead-in.
        const Stick stick("label-own-files");
        check(testing::giveOneLibraryItsOwnAnalysis(stick.rootUtf8(), stick.track.rekordboxId, false) && movePad(stick, 2, 250.0),
              "label, own files: OneLibrary's pad 2 moved");
        const fs::path song = pathFromUtf8(stick.file());
        fs::create_directories(song.parent_path());
        fs::copy_file(fixture.parent_path() / "mp3-lead-in" / "lame-cbr-44100.mp3", song, fs::copy_options::overwrite_existing);
        stick.setEnginePad(2, 88200.123456789, "Zwei");
        const std::string places = placesOf(stick, 2);
        const Kept others = allBut(stick, 2);
        saved(stick, {staged(stick, label(2, "Neu"))}, "label, own files");
        check(placesOf(stick, 2) == places && places.find("2250.0") != std::string::npos,
              "label, own files: at " + placesOf(stick, 2) + ", was at " + places);
        const PadHeld now = stick.held(2);
        for (const std::optional<CuePoint> &cue : {now.rekordbox.newer, now.oneLibrary.newer, now.engine}) {
            check(cue && cue->comment == "Neu", "label, own files: in every library");
        }
        sameBut(stick, others, 2, "label, own files");
    }
    {
        // A library without the cue gets none, and the summary says so.
        const Stick stick("label-lacking");
        stick.setEnginePad(2, std::nullopt);
        const auto result = saved(stick, {staged(stick, label(2, "Neu"))}, "label, not in Engine");
        check(!stick.enginePad(2) && result.infoClauses.join(' ').contains("no hot cue 2 in"),
              "label, not in Engine: none added: " + result.infoClauses.join(' ').toStdString());
        check(stick.held(2).rekordbox.newer->comment == "Neu", "label, not in Engine: named in the others");
    }
    {
        // Changed on the stick since: left alone. Only recoloured: named,
        // and the player's colour stays.
        const Stick stick("label-since");
        const auto named = staged(stick, label(1, "Neu"));
        stick.setEnginePad(1, EnginePad1 + 441.0, "Eins");
        leftAlone(stick, named, {"hot cue 1 in Engine", "Open Browse Library again"}, "label, moved since");
        stick.setEnginePad(1, EnginePad1, "Eins");
        saved(stick, {named}, "label, recoloured since");
        check(stick.enginePad(1)->label == "Neu" && stick.enginePad(1)->color == djinterop::pad_color(0xf4, 0xd3, 0x38, 0xff),
              "label, recoloured since: the player's colour stays");
    }
    // Only older players' list has the cue: nothing holds a name there.
    const Stick stick("label-older-only");
    changeList(stick.ext(), Pco2, 1, [](std::string &bytes) {
        auto entries = rb::AnlzCueCodec::decodeHotCues(bytes, rb::CueListTypeHot);
        std::erase_if(entries, [](const rb::RawHotCueEntry &entry) { return entry.hotCueNumber == 2; });
        bytes = rb::AnlzCueCodec::encodeHotCues(entries, rb::CueListTypeHot);
    });
    const TrackRows rows = findTrackRows(stick.pioneerQ(), stick.engineQ(), stick.file());
    const PadHeld held = stick.held(2);
    check(!held.rekordbox.newer && held.rekordbox.older, "older only: pad 2 in one list");
    for (const PadEdit &edit : {label(2, "Neu"), PadEdit{PadEdit::Kind::Move, 2, 3000.0, {}, "#10B176"}}) {
        leftAlone(stick, std::make_shared<CuePadChange>(stick.pioneerQ(), stick.engineQ(), stick.file(), "Nachtfahrt", edit, rows, held),
                  {"only in the list older players read", "Set the hot cue again"}, "older only");
    }
    check(padEditRefusal(move(2, 3000.0), held, rows).isEmpty(), "older only: it can be moved");
}

// A FLAC's cue: rekordbox says its place again after the colour, in forty
// bytes a player may seek by. Another name or colour leaves them, and so does
// none.
void labelKeepsSamplePlace()
{
    const Stick stick("label-flac");
    std::string place;
    for (int i = 0; i < 40; ++i) {
        place += static_cast<char>(i + 1);
    }
    changeList(stick.ext(), Pco2, 1, [&](std::string &bytes) {
        for (std::size_t at = 20; at < bytes.size(); at += numberAt(bytes, at + 8)) {
            if (numberAt(bytes, at + 12) == 1) {
                bytes.replace(at + 48 + numberAt(bytes, at + 40), place.size(), place);
            }
        }
    });
    const auto afterName = [&] {
        const std::string entry = newerEntryOf(stick, 1);
        return entry.substr(44 + numberAt(entry, 40));
    };
    const std::string had = afterName();
    check(had.size() == 44 && had.substr(4) == place, "label, FLAC: the place after the colour, to start with");
    const auto before = stick.contents();
    const std::string places = placesOf(stick, 1);
    const Kept others = allBut(stick, 1);
    for (const auto &[edit, colour] : {std::pair<PadEdit, std::string>{label(1, {}, ""), std::string(4, '\0')},
                                       std::pair<PadEdit, std::string>{label(1, "", ""), std::string(4, '\0')},
                                       std::pair<PadEdit, std::string>{label(1, {}, "#10B176"), std::string("\0\x10\xb1\x76", 4)},
                                       std::pair<PadEdit, std::string>{label(1, "Ein langer Name"), had.substr(0, 4)},
                                       std::pair<PadEdit, std::string>{label(1, ""), had.substr(0, 4)}}) {
        const std::string what = "label, FLAC, name " + edit.name.value_or("kept") + ", colour " + edit.color.value_or("kept");
        const auto result = saved(stick, {staged(stick, edit)}, what);
        const std::string now = afterName();
        check(now.size() == 44 && now.substr(4) == place, what + ": the forty bytes after the colour are what they were");
        // Of the first four, one is the colour's number in rekordbox's palette.
        check(now.substr(1, 3) == colour.substr(1) && (edit.color || now[0] == colour[0]), what + ": the colour's bytes");
        const PadHeld held = stick.held(1);
        for (const std::optional<CuePoint> &cue : {held.rekordbox.newer, held.oneLibrary.newer}) {
            check(cue && (!edit.color || cue->color == *edit.color), what + ": reads as " + (cue ? cue->color : "no cue"));
        }
        check(placesOf(stick, 1) == places, what + ": at " + placesOf(stick, 1));
        sameBut(stick, others, 1, what);
        undone(stick, result, before, what);
    }
}

// Align moves a cue, the user gives it another name or takes its name away,
// and Put Back then brings the place back alone, never the older name.
void labelThenPutBack()
{
    const Stick stick("label-put-back");
    // A cue Seabass wrote: without its name nothing in it tells that the
    // user took it away, and Put Back would take it for lost.
    saved(stick, {staged(stick, set(1, 1500.0, "Alt", "#E62828"))}, "put back: set");
    struct Row
    {
        QString path;
        domain::Track track;
        std::string library;
        std::vector<CuePoint> cues;  // on the library's own timeline
    };
    const auto shiftOf = [](const Row &row) { return row.track.format == "engine" ? row.track.cueTimelineShiftMs : 0.0; };
    const auto rows = [&] {
        std::vector<Row> out;
        out.push_back({stick.pioneerQ(), testing::deviceLibraryRowWithCues(stick.rootUtf8(), stick.track.rekordboxId).value(), {}, {}});
        for (const domain::Track &row : infrastructure::engine::LibdjinteropEngineReader(pathToUtf8(stick.engine)).readAll()) {
            if (row.sourceId == stick.engineId) {
                out.push_back({stick.engineQ(), row, {}, {}});
            }
        }
        check(out.size() == 2, "put back: a row in each library");
        for (Row &row : out) {
            row.library = infrastructure::local::cueOriginsLibraryOf(row.track.format, row.track.analysisFile);
            row.cues = infrastructure::local::onEngineTimeline(row.track.cues, shiftOf(row));
        }
        return out;
    };
    std::vector<std::shared_ptr<PendingChange>> aligned;
    for (const Row &row : rows()) {
        std::vector<CuePoint> cues = row.cues;
        for (CuePoint &cue : cues) {
            cue.positionMs += cue.kind == CuePoint::Kind::Hot && !cue.isLoop && cue.hotCueNumber == 1 ? 30.0 : 0.0;
        }
        aligned.push_back(std::make_shared<AlignCuesChange>(row.path, row.track, cues, shiftOf(row), 1));
    }
    saved(stick, aligned, "put back: Align");
    padIs(stick, 1, 1530.0, 67473.0, "put back: aligned");
    const std::vector<domain::CueOrigin> lines = originsOf(stick);
    check(lines.size() == 2 && lines[0].origin.comment == "Alt" && lines[1].origin.comment == "Alt", "put back: a line in each library");

    // A colour in small letters is the same one.
    for (const auto &[edit, name, color] :
         {std::tuple<PadEdit, std::string, std::string>{label(1, ""), "", "#E62828"},
          std::tuple<PadEdit, std::string, std::string>{label(1, "Neu", "#10b176"), "Neu", "#10B176"}}) {
        const std::string what = "put back after the name \"" + name + "\"";
        const auto before = stick.contents();
        const auto labelled = saved(stick, {staged(stick, edit)}, what);
        std::vector<domain::CueOrigin> expected = lines;
        for (domain::CueOrigin &line : expected) {
            line.origin.comment = name;
            line.origin.color = color;
        }
        check(originsOf(stick) == expected, what + ": the lines stay, with the new name and colour");
        undone(stick, labelled, before, what);

        saved(stick, {staged(stick, edit)}, what + ", again");
        const domain::CueOrigins record{{}, {}, originsOf(stick)};
        std::vector<std::shared_ptr<PendingChange>> back;
        for (const Row &row : rows()) {
            for (const domain::CueOriginLineState &state : domain::cueOriginStandings(record, row.library, row.cues)) {
                check(state.changes && !state.offersName && !state.offersColour, what + ": " + row.library + " offers the place alone");
            }
            // With all that a person can ask for.
            const domain::CueOriginsRestore restored = domain::restoredCues(
                record, row.library, row.cues, {}, [](std::size_t) { return domain::CueOriginLook{true, true}; });
            check(restored.restored == 1, what + ": " + row.library + " offers one cue");
            back.push_back(std::make_shared<PutBackCuesChange>(row.path, row.track, restored.cues, shiftOf(row), restored.restored));
        }
        const auto result = saved(stick, back, what);
        padIs(stick, 1, 1500.0, 66150.0, what);
        const PadHeld held = stick.held(1);
        for (const std::optional<CuePoint> &cue : {held.rekordbox.newer, held.oneLibrary.newer, held.engine}) {
            check(cue && domain::withoutTrailingNuls(cue->comment) == name && cue->color == color,
                  what + ": named " + (cue ? "\"" + cue->comment + "\", " + cue->color : "nothing"));
        }
        // To Align's end again, for the next.
        testing::undoSave(result, stick.pioneerQ(), stick.engineQ());
        saved(stick, {staged(stick, label(1, "Alt", "#E62828"))}, what + ", as before");
        check(originsOf(stick) == lines, what + ": and the lines with it");
    }

    // A record that does not read offers nothing: the cue is named all the
    // same, and the record stays.
    domain::Track row;
    row.filePath = stick.file();
    const fs::path record = pathFromUtf8(infrastructure::local::cueOriginsFileOf(pathToUtf8(stick.pioneer), row));
    std::ofstream(record, std::ios::binary | std::ios::trunc) << "no record";
    saved(stick, {staged(stick, label(1, "Neu"))}, "label, record damaged");
    check(stick.held(1).rekordbox.newer->comment == "Neu" && bytesOf(record) == "no record", "label, record damaged: named, the record as it was");
}

// --- all pads at once ---------------------------------------------------------

bool sameCue(const std::optional<CuePoint> &a, const std::optional<CuePoint> &b)
{
    if (!a || !b) {
        return !a && !b;
    }
    return a->kind == b->kind && a->hotCueNumber == b->hotCueNumber && a->isLoop == b->isLoop
        && std::fabs(a->positionMs - b->positionMs) < 1e-6 && std::fabs(a->loopEndMs - b->loopEndMs) < 1e-6
        && a->comment == b->comment && a->color == b->color;
}

// All pads read at once are the pads read one by one, with each analysis
// file read once, `reads` in all, and nothing written.
std::array<PadHeld, 8> allPads(const Stick &stick, std::uint64_t reads, const std::string &what)
{
    const auto before = stick.contents();
    const TrackRows rows = findTrackRows(stick.pioneerQ(), stick.engineQ(), stick.file());
    const auto count = [] { return infrastructure::WorkCounters::instance().snapshot().analysisFileReads; };
    const std::uint64_t start = count();
    const TrackPads all = readTrackPads(stick.pioneerQ(), stick.engineQ(), rows);
    const std::uint64_t did = count() - start;
    check(did == reads, what + ": " + std::to_string(did) + " analysis files read, not " + std::to_string(reads));
    sameContents(stick, before, what + ": read");
    if (!all.held) {
        check(false, what + ": reads: " + all.why.toStdString() + " " + all.detail);
        return {};
    }
    check(all.why.isEmpty(), what + ": no reason beside an answer");
    for (int pad = 1; pad <= 8; ++pad) {
        const PadHeld &is = (*all.held)[static_cast<std::size_t>(pad - 1)];
        const PadHeld one = stick.held(pad);
        check(sameCue(is.rekordbox.newer, one.rekordbox.newer) && sameCue(is.rekordbox.older, one.rekordbox.older)
                  && is.rekordbox.twice == one.rekordbox.twice && sameCue(is.oneLibrary.newer, one.oneLibrary.newer)
                  && sameCue(is.oneLibrary.older, one.oneLibrary.older) && is.oneLibrary.twice == one.oneLibrary.twice
                  && sameCue(is.engine, one.engine),
              what + ": pad " + std::to_string(pad) + " as it reads alone");
    }
    return *all.held;
}

// No answer, for any pad, and why.
void noPads(const Stick &stick, const TrackRows &rows, const char *word, const std::string &what)
{
    const TrackPads all = readTrackPads(stick.pioneerQ(), stick.engineQ(), rows);
    check(!all.held, what + ": no pad is given, a free one least of all");
    check(all.why.contains(QString::fromUtf8(word)), what + ": says \"" + word + "\": " + all.why.toStdString());
    check(!all.why.contains("--") && !all.why.contains(QChar(0x2014)), what + ": no dashes");
}

void allPadsAsOneByOne()
{
    const auto at = [](const std::optional<CuePoint> &cue, double ms) { return cue && std::fabs(cue->positionMs - ms) < 1e-3; };
    {
        const Stick stick("all-pads");
        const auto pads = allPads(stick, 2, "all pads");
        // By hand: what the test put there.
        for (const auto lists : {&PadHeld::rekordbox, &PadHeld::oneLibrary}) {
            const auto of = [&](int pad) { return pads[static_cast<std::size_t>(pad - 1)].*lists; };
            check(at(of(1).newer, 1000.0) && at(of(1).older, 1000.0) && of(1).newer->comment == testing::DjName
                      && of(1).newer->color == "#305AFF", "all pads: pad 1");
            check(at(of(2).newer, 2000.0) && at(of(2).older, 2000.0) && of(2).newer->comment.empty(), "all pads: pad 2");
            check(of(4).newer && of(4).newer->isLoop && of(4).older && of(4).older->isLoop && of(4).newer->loopEndMs == 5007.0,
                  "all pads: the loop on pad 4");
            check(at(of(5).newer, 6000.0) && at(of(5).older, 6000.0), "all pads: pad 5");
            for (const int pad : {3, 6, 7, 8}) {
                check(!of(pad).any(), "all pads: pad " + std::to_string(pad) + " is free");
            }
        }
        check(at(pads[0].engine, EnginePad1 / 44.1) && at(pads[1].engine, EnginePad2 / 44.1) && at(pads[4].engine, EnginePad5 / 44.1),
              "all pads: Engine's");
        // A loop alone there, which is not the pad's cue.
        check(!pads[6].engine && !pads[2].engine, "all pads: pads 3 and 7 are free in Engine");
    }
    {
        // Files of its own for OneLibrary, one list twice, an MP3's lead-in.
        const Stick stick("all-pads-own-files");
        check(testing::giveOneLibraryItsOwnAnalysis(stick.rootUtf8(), stick.track.rekordboxId, false) && movePad(stick, 2, 250.0),
              "all pads, own files: OneLibrary's pad 2 moved");
        changeList(stick.ext(), Pco2, 1, [](std::string &bytes) {
            auto entries = rb::AnlzCueCodec::decodeHotCues(bytes, rb::CueListTypeHot);
            entries.push_back(entries.front());
            bytes = rb::AnlzCueCodec::encodeHotCues(entries, rb::CueListTypeHot);
        });
        const fs::path song = pathFromUtf8(stick.file());
        fs::create_directories(song.parent_path());
        fs::copy_file(fixture.parent_path() / "mp3-lead-in" / "lame-cbr-44100.mp3", song, fs::copy_options::overwrite_existing);
        const auto pads = allPads(stick, 4, "all pads, own files");
        check(at(pads[1].rekordbox.newer, 2000.0) && at(pads[1].oneLibrary.newer, 2250.0), "all pads, own files: each its own pad 2");
        check(pads[0].rekordbox.twice && !pads[0].oneLibrary.twice && !pads[1].rekordbox.twice, "all pads, own files: pad 1 twice in one");
        check(at(pads[0].engine, (EnginePad1 + 2257.0) / 44.1), "all pads, own files: Engine's behind the lead-in");
    }
    {
        const Stick stick("all-pads-52ms");
        useExport(stick, "P00E/000204C6");
        const auto pads = allPads(stick, 2, "all pads, 52 ms");
        check(at(pads[1].rekordbox.newer, 1731.0) && at(pads[1].rekordbox.older, 1783.0), "all pads, 52 ms: pad 2 at both places");
    }
    for (const auto &[name, libraries, reads] : {std::tuple<const char *, Libraries, std::uint64_t>{"engine", {false, false, true}, 0},
                                                 std::tuple<const char *, Libraries, std::uint64_t>{"onelibrary", {false, true, false}, 2}}) {
        const auto pads = allPads(Stick(std::string("all-pads-") + name, libraries), reads, std::string("all pads, only ") + name);
        check(!pads[0].rekordbox.any() && pads[0].engine.has_value() == libraries.engine
                  && pads[0].oneLibrary.any() == libraries.oneLibrary, std::string("all pads, only ") + name + ": in that one");
    }

    // Damaged, unreadable or missing in one library: no answer for any.
    const auto replaced = [](const std::string &file, const std::string &bytes) {
        fs::remove(pathFromUtf8(file));
        std::ofstream(pathFromUtf8(file), std::ios::binary) << bytes;
    };
    for (const bool own : {false, true}) {
        const std::string whose = own ? "OneLibrary's own" : "the shared";
        const Stick stick(own ? "no-pads-own" : "no-pads");
        if (own) {
            check(testing::giveOneLibraryItsOwnAnalysis(stick.rootUtf8(), stick.track.rekordboxId, false).has_value(), "own files");
        }
        const TrackRows rows = findTrackRows(stick.pioneerQ(), stick.engineQ(), stick.file());
        const std::string analysis = stick.oneLibraryAnalysis();
        const char *library = own ? "OneLibrary" : "DeviceLibrary";
        for (const std::string &file : {rb::extAnlzPath(pathToUtf8(stick.pioneer), analysis), rb::datAnlzPath(pathToUtf8(stick.pioneer), analysis)}) {
            const std::string what = whose + " " + pathToUtf8(pathFromUtf8(file).extension());
            const std::string whole = bytesOf(pathFromUtf8(file));
            replaced(file, whole.substr(0, whole.size() / 2));
            noPads(stick, rows, "damaged or empty", what + " cut in half");
            noPads(stick, rows, library, what + " cut in half");
            replaced(file, {});
            noPads(stick, rows, "damaged or empty", what + " empty");
            fs::remove(pathFromUtf8(file));
            noPads(stick, rows, "is not on the stick", what + " missing");
            replaced(file, whole);
            check(readTrackPads(stick.pioneerQ(), stick.engineQ(), rows).held.has_value(), what + " back: they read again");
            if (testing::makeUnlookable(pathFromUtf8(file))) {
                noPads(stick, rows, "could not be read", what + " cannot be looked at");
                replaced(file, whole);
            }
        }
        // One pad counted where two are: the file reads, that list does not.
        changeList(rb::extAnlzPath(pathToUtf8(stick.pioneer), analysis), Pcob, 1, [](std::string &bytes) { testing::putBE(bytes, 18, 1, 2); });
        check(!rb::hotCuePadOf(pathToUtf8(stick.pioneer), analysis, 6), whose + " old list: nor does pad 6 read alone");
        noPads(stick, rows, "cannot all be read", whose + " old list with a wrong count");
    }
    {
        const Stick stick("no-pads-unnamed");
        const TrackRows rows = findTrackRows(stick.pioneerQ(), stick.engineQ(), stick.file());
        testing::execOnOneLibrary(stick.rootUtf8(), "UPDATE content SET analysisDataFilePath = '' WHERE content_id = " + stick.track.contentId);
        noPads(stick, rows, "is not on the stick", "OneLibrary names no analysis file");
    }
    {
        const Stick stick("no-pads-rows-apart");
        check(testing::giveOneLibraryItsOwnAnalysis(stick.rootUtf8(), stick.track.rekordboxId, true).has_value(), "a second row");
        TrackRows rows = findTrackRows(stick.pioneerQ(), stick.engineQ(), stick.file());
        noPads(stick, rows, "OneLibrary lists its file 2 times", "two rows with cues of their own");
        rows.engine.state = CatalogRows::State::Ambiguous;
        noPads(stick, rows, "spelled in different ways", "two spellings");
        noPads(stick, findTrackRows(stick.pioneerQ(), stick.engineQ(), stick.rootUtf8() + "/Contents/none.mp3"),
               "no library on the stick lists its file", "a track nowhere");
    }
    const Stick blob("no-pads-engine");
    const TrackRows rows = findTrackRows(blob.pioneerQ(), blob.engineQ(), blob.file());
    check(sqlExec(blob.mdb(), "UPDATE PerformanceData SET trackData = NULL WHERE trackId = " + blob.engineId), "the rate");
    noPads(blob, rows, "its audio file is not on the stick", "an Engine row whose rate nothing says");
    check(sqlExec(blob.mdb(), "UPDATE PerformanceData SET quickCues = x'0000008078' WHERE trackId = " + blob.engineId), "the blob");
    noPads(blob, rows, "damaged", "a damaged Engine row");
    check(sqlExec(blob.mdb(), "ALTER TABLE PerformanceData RENAME COLUMN quickCues TO quickCuesGone"), "the column");
    noPads(blob, rows, "could not be read", "trouble reading Engine");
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

// `atTheSecond`: with the first library written whole and OneLibrary's own
// analysis file just written, before its table and Engine. Otherwise after the
// very first file.
void pulledMidSave(bool atTheSecond)
{
    const Stick stick(atTheSecond ? "pulled-second" : "pulled", {}, true);
    if (atTheSecond) {
        check(testing::giveOneLibraryItsOwnAnalysis(stick.rootUtf8(), stick.track.rekordboxId, false).has_value(), "pulled: own files");
    }
    pulled = false;
    fs::path away = stick.root;
    away += ".away";
    const auto before = stick.contents();
    const fs::path locks = testing::scratchRoot() / "cue_pad_change_test" / (atTheSecond ? "locks-second" : "locks");
    EditSessionRegistry::setStickIdentityProbeForTesting(
        [atTheSecond](const QString &) {
            return EditSessionRegistry::ProbedIdentity{atTheSecond ? QStringLiteral("uuid-cue-pad-2") : QStringLiteral("uuid-cue-pad"), true};
        });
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
    rb::RekordboxCueWriter::setAfterWriteForTesting([&](const std::string &file) {
        if (!pulled && (!atTheSecond || file.find("P0OW") != std::string::npos)) {
            pulled = true;
            pullFailed = testing::pullStick(stick.root, away);
        }
    });
    session->save();
    const QVariantMap cut = finishOne(finished);
    rb::RekordboxCueWriter::setAfterWriteForTesting({});
    session->setStickPresent(false, QStringLiteral("hardware"));
    check(pulled && pullFailed.empty(), "pulled: the stick is away: " + pullFailed);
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
    leftAlone(stick, sets, {"\"Nachtfahrt\"", "hot cue 1 in Engine", "Open Browse Library again"}, "pad moved in Engine");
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
    const auto cues = leadIn.cuesIn("rekordbox").size();
    saved(leadIn, {staged(leadIn, set(6, 8000.0)), staged(leadIn, move(1, 3000.0))}, "lead-in");
    padIs(leadIn, 6, 8000.0, 8000.0 * 44.1 - 2257.0, "lead-in, taken off once");
    padIs(leadIn, 1, 3000.0, 3000.0 * 44.1 - 2257.0, "lead-in, a moved cue");
    check(leadIn.enginePad(2)->sample_offset == EnginePad2 && leadIn.enginePad(5)->sample_offset == EnginePad5,
          "lead-in: the other cues at the very sample they were");
    check(leadIn.cuesIn("rekordbox").size() == cues + 1, "lead-in: no cue lost");

    // Inside the lead-in: at 0 in Engine, and the next edit of the pad lands.
    const Stick early("early");
    song(early, "lame-cbr-44100.mp3");
    saved(early, {staged(early, set(6, 20.0))}, "inside the lead-in");
    padIs(early, 6, 20.0, 0.0, "inside the lead-in");
    saved(early, {staged(early, move(6, 4000.0))}, "from inside the lead-in");
    padIs(early, 6, 4000.0, 4000.0 * 44.1 - 2257.0, "from inside the lead-in");
    saved(early, {staged(early, move(1, 20.0))}, "moved into the lead-in");
    padIs(early, 1, 20.0, 0.0, "moved into the lead-in");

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

// The catalog cache with every write inside one step of FAT32's times: no file
// looks changed, so what it holds goes only when it is told.
class CacheThatSeesNoWrite
{
public:
    CacheThatSeesNoWrite()
        : cache(LibraryCatalogCache::realStageForTesting(),
                [](const std::string &, const std::string &) { return LibraryCatalogCache::CatalogStamp(); })
    {
        cache.setNowFnForTesting([] { return std::chrono::steady_clock::time_point(std::chrono::hours(1)); });
        LibraryCatalogCache::setInstanceForTesting(&cache);
    }
    ~CacheThatSeesNoWrite() { LibraryCatalogCache::setInstanceForTesting(nullptr); }
    CacheThatSeesNoWrite(const CacheThatSeesNoWrite &) = delete;
    CacheThatSeesNoWrite &operator=(const CacheThatSeesNoWrite &) = delete;

    std::optional<CuePoint> padOf(const std::string &format, const QString &path, const std::string &id, int pad)
    {
        for (const domain::Track &row : cache.tracksFor(format, path.toStdString())) {
            if (row.sourceId == id) {
                return cueOnPad(row.cues, pad, format);
            }
        }
        return std::nullopt;
    }

    LibraryCatalogCache cache;
};

bool isAt(const std::optional<CuePoint> &cue, double ms)
{
    return cue && std::fabs(cue->positionMs - ms) <= 1.0;
}

QString pathOf(const Stick &stick, const std::string &format)
{
    return format == "engine" ? stick.engineQ() : stick.pioneerQ();
}
std::string rowIn(const Stick &stick, const std::string &format)
{
    return format == "engine" ? stick.engineId : format == "rekordbox" ? stick.track.rekordboxId : stick.track.contentId;
}

// Add Cue at 12 seconds.
std::shared_ptr<AddCueChange> addCue(const Stick &stick, const std::string &format, int pad)
{
    return std::make_shared<AddCueChange>(QString::fromStdString(format), pathOf(stick, format),
                                          QString::fromStdString(rowIn(stick, format)), 12000.0, QStringLiteral("hot"), pad,
                                          QString(), QString(), false, 0.0, QStringLiteral("Nachtfahrt"));
}

// Add Cue on the track after an edit of a pad, in one save, with the library
// read by a page just before: it writes the whole list, and the pad stays
// where the edit put it.
void besideAddCue()
{
    for (const std::string format : {"rekordbox", "onelibrary", "engine"}) {
        const std::string what = "Add Cue in " + format;
        const Stick stick("add-cue-" + format);
        const QString path = pathOf(stick, format);
        const std::string id = rowIn(stick, format);
        const auto before = stick.contents();
        const auto edit = staged(stick, move(1, 3000.0));
        const auto add = addCue(stick, format, 6);
        check(add->owner() == edit->owner(), what + ": can be staged beside the edit");
        CacheThatSeesNoWrite pages;
        check(isAt(pages.padOf(format, path, id, 1), 1000.0), what + ": a page has the pad where it was");
        const auto result = saved(stick, {edit, add}, what);
        padIs(stick, 1, 3000.0, 132300.0, what);
        check(isAt(cueOnPad(stick.cuesIn(format), 6, format), 12000.0), what + ": and the added cue is there");
        undone(stick, result, before, what);
    }

    // A page reads DeviceLibrary between its write and OneLibrary's, which
    // fails: once all is put back, no page is shown the pad as written.
    const Stick stick("add-cue-put-back");
    for (const std::string on : {"INSERT", "UPDATE"}) {
        testing::execOnOneLibrary(stick.rootUtf8(), "CREATE TRIGGER seabass_test_no_" + on + " BEFORE " + on + " ON cue "
                                                    "BEGIN SELECT RAISE(ABORT, 'refused by the test'); END;");
    }
    const auto edit = staged(stick, move(1, 3000.0));
    const auto before = stick.contents();
    CacheThatSeesNoWrite pages;
    const auto shown = [&] { return pages.padOf("rekordbox", stick.pioneerQ(), stick.track.rekordboxId, 1); };
    bool readBetween = false;
    rb::RekordboxCueWriter::setAfterWriteForTesting([&](const std::string &file) {
        // As paths: on Windows the two are spelled with different slashes.
        if (pathFromUtf8(file) == pathFromUtf8(stick.ext())) {
            pages.cache.invalidate("rekordbox", stick.pioneerQ().toStdString());
            readBetween = isAt(shown(), 3000.0);
        }
    });
    const SaveLoopResult result = save(stick, {edit});
    rb::RekordboxCueWriter::setAfterWriteForTesting({});
    check(readBetween, "put back: a page read the pad as written");
    check(result.rolledBack && result.failedId == edit->id(), "put back: the save fails and goes back");
    sameContents(stick, before, "put back");
    check(isAt(shown(), 1000.0), "put back: the pages have the pad where it is");
}

// Whether an Add Cue is staged on a pad, and whether an edit is.
void stagedOnOnePad()
{
    const Stick stick("staged-on-one-pad");
    const TrackRows rows = findTrackRows(stick.pioneerQ(), stick.engineQ(), stick.file());
    const auto hasAddCue = [&](const QStringList &ids, int pad) {
        return addCueStagedOn(ids, pad, rows, stick.pioneerQ(), stick.engineQ());
    };
    const QString edit = staged(stick, set(6, 8000.0))->id();
    for (const std::string format : {"rekordbox", "onelibrary", "engine"}) {
        const QStringList ids{QStringLiteral("addcue:something else"), addCue(stick, format, 6)->id()};
        check(hasAddCue(ids, 6), "an Add Cue on pad 6 in " + format);
        check(!hasAddCue(ids, 5) && !hasAddCue(ids, 1), "none on another pad in " + format);
        check(!addCueStagedOn(ids, 6, rows, stick.pioneerQ() + "2", stick.engineQ() + "2"), "none on another stick in " + format);
        check(!padEditStagedOn(ids, 6, stick.file()), "an Add Cue is no edit of the pad in " + format);
    }
    check(!hasAddCue({edit}, 6), "an edit of the pad is no Add Cue");
    check(padEditStagedOn({edit}, 6, stick.file()), "an edit of pad 6");
    check(!padEditStagedOn({edit}, 5, stick.file()) && !padEditStagedOn({edit}, 6, stick.rootUtf8() + "/Contents/none.mp3"),
          "none on another pad or track");
}

// Stands for a change of many Engine rows: the save writes Engine through a
// copy of m.db from here on, and the stick's own is the one from before it.
class EngineInACopy : public PendingChange
{
public:
    QString id() const override { return QStringLiteral("addcue:engine-in-a-copy"); }
    QString description() const override { return QStringLiteral("Engine in a copy"); }
    QString unit() const override { return QStringLiteral("test"); }
    QStringList formatsTouched() const override { return {QStringLiteral("engine")}; }
    ChangeOutcome apply(SaveContext &ctx) override
    {
        check(sharedFormatWriteSession(ctx, "engine", ctx.enginePath().toStdString(), 1000, "test").usesScratch(),
              "Engine is written in a copy");
        return ChangeOutcome::success();
    }
};

std::vector<std::string> placesOf(const std::vector<CuePoint> &cues)
{
    std::vector<std::string> out;
    for (const CuePoint &cue : cues) {
        out.push_back((cue.kind == CuePoint::Kind::Hot ? "pad " + std::to_string(cue.hotCueNumber) : std::string("memory cue"))
                      + (cue.isLoop ? " loop " : " ") + std::to_string(std::llround(cue.positionMs)));
    }
    std::sort(out.begin(), out.end());
    return out;
}

// An edit of a pad after another change of the track in one save, both staged
// on the stick as it was before it. The edit goes by what the first change
// left: another pad's is kept, and its own pad, no longer what it was when
// the edit was made, is left alone.
void afterAnotherChange()
{
    using Changes = std::vector<std::shared_ptr<PendingChange>>;
    // No pad of the track, before or after: allBut() it is all there is.
    constexpr int FreePad = 8;
    const auto saveOf = [](const Stick &stick, bool inACopy, Changes changes) {
        if (inACopy) {
            changes.insert(changes.begin(), std::make_shared<EngineInACopy>());
        }
        CacheThatSeesNoWrite pages;
        return save(stick, std::move(changes));
    };
    const auto landed = [](const SaveLoopResult &result, std::size_t count, const std::string &what) {
        check(result.error.isEmpty() && result.skippedIds.isEmpty() && result.appliedIds.size() == static_cast<qsizetype>(count),
              what + ": saved: " + result.error.toStdString() + result.notes.join(' ').toStdString());
    };
    // What the stick holds, all but `pad`, once `first` is saved alone; the
    // stick is then as it was.
    const auto leftBy = [&](const Stick &stick, bool inACopy, const std::shared_ptr<PendingChange> &first, int pad,
                            const std::string &what) {
        const auto before = stick.contents();
        const SaveLoopResult result = saveOf(stick, inACopy, {first});
        landed(result, inACopy ? 2 : 1, what + ", the first alone");
        Kept kept = allBut(stick, pad);
        undone(stick, result, before, what + ", the first alone");
        return kept;
    };
    const auto bothLand = [&](const Stick &stick, bool inACopy, const std::function<std::shared_ptr<PendingChange>()> &first,
                              const PadEdit &edit, const std::string &what) {
        const Kept others = leftBy(stick, inACopy, first(), edit.pad, what);
        const auto before = stick.contents();
        const auto change = staged(stick, edit);
        const SaveLoopResult result = saveOf(stick, inACopy, {first(), change});
        landed(result, inACopy ? 3 : 2, what);
        padIs(stick, edit.pad, edit.positionMs, edit.positionMs * 44.1, what);
        sameBut(stick, others, edit.pad, what);
        // What Sync takes for the track's cues at the last save.
        const std::vector<RekordboxWrite> writes = change->rekordboxWrites();
        check(writes.size() == 1 && writes[0].cues && placesOf(*writes[0].cues) == placesOf(stick.cuesIn("rekordbox")),
              what + ": the edit tells the save the cues DeviceLibrary now has");
        undone(stick, result, before, what);
    };

    for (const auto &[format, inACopy] : std::vector<std::pair<std::string, bool>>{
             {"rekordbox", false}, {"onelibrary", false}, {"engine", false}, {"engine", true}}) {
        const std::string name = format + (inACopy ? "-copy" : "");
        const std::string in = " in " + format + (inACopy ? ", written in a copy" : "");
        {
            const Stick stick("add-cue-first-" + name);
            bothLand(stick, inACopy, [&, format = format] { return addCue(stick, format, 6); }, move(1, 3000.0),
                     "Add Cue on another pad" + in + ", then the edit");
        }
        // A pad that had a cue when the edit was made, and one that was free.
        for (const PadEdit &edit : {move(2, 2500.0), set(6, 8000.0)}) {
            const std::string pad = std::to_string(edit.pad);
            const std::string what = "Add Cue on pad " + pad + in + ", then the edit of it";
            const Stick stick("add-cue-same-pad-" + pad + "-" + name);
            const Kept added = leftBy(stick, inACopy, addCue(stick, format, edit.pad), FreePad, what);
            const auto before = stick.contents();
            const auto change = staged(stick, edit);
            const auto add = addCue(stick, format, edit.pad);
            check(add->id() != change->id(), what + ": both can be staged");
            const SaveLoopResult result = saveOf(stick, inACopy, {add, change});
            check(result.error.isEmpty() && result.appliedIds.contains(add->id()) && result.leftAloneIds == QStringList{change->id()},
                  what + ": Add Cue is saved and the edit left alone: " + result.error.toStdString());
            const std::string notes = result.notes.join('\n').toStdString();
            for (const std::string &words : {"\"Nachtfahrt\" was left alone in every library: hot cue " + pad + " in ",
                                             std::string(" is not what it was when you made this change")}) {
                check(notes.find(words) != std::string::npos, what + ": the summary says \"" + words + "\": " + notes);
            }
            check(isAt(cueOnPad(stick.cuesIn(format), edit.pad, format), 12000.0), what + ": the cue added is there");
            sameBut(stick, added, FreePad, what);
            check(change->rekordboxWrites().empty(), what + ": an edit left alone tells of no cues");
            undone(stick, result, before, what);
        }
    }

    for (const bool inACopy : {false, true}) {
        for (const auto &[one, other] : {std::pair{move(1, 3000.0), move(2, 2500.0)}, std::pair{move(2, 2500.0), move(1, 3000.0)}}) {
            const std::string pads = std::to_string(one.pad) + "-" + std::to_string(other.pad);
            const Stick stick("two-pads-" + pads + (inACopy ? "-copy" : ""));
            bothLand(stick, inACopy, [&, one = one] { return staged(stick, one); }, other,
                     "pads " + pads + (inACopy ? ", Engine written in a copy" : ""));
        }
    }
}

// The row of the track in the library under `root` names `relative`, a path
// as long as its own.
void pointRowAt(const Stick &stick, const std::string &library, const std::string &root, const std::string &relative)
{
    const std::string name = pathToUtf8(pathFromUtf8(relative).filename());
    if (library == "engine") {
        check(sqlExec(engineDbOf(root), "UPDATE Track SET path = '../" + relative + "' WHERE id = " + stick.engineId),
              "Engine's row names " + relative);
        return;
    }
    rb::PdbRowWriter rows(exportPdbOf(root));
    const auto id = static_cast<std::uint32_t>(std::stoul(stick.track.rekordboxId));
    // The fixture's names are padded with spaces, which readers leave out.
    const auto room = rows.trackPathCapacity(id).value();
    const auto filling = [](std::string text, std::size_t size) {
        text.resize(std::max(text.size(), size), ' ');
        return text;
    };
    std::string refusal;
    check(rows.setTrackFilePath(id, filling(name, room.filename), filling("/" + relative, room.filePath), &refusal) && rows.commit(),
          "DeviceLibrary's row names " + relative + ": " + refusal);
}

// Stands for Import: gives a library that did not list the track a row for it.
class ListsTheTrack : public PendingChange
{
public:
    ListsTheTrack(const Stick &stick, std::string library, std::string listedAs)
        : m_stick(stick), m_library(std::move(library)), m_listedAs(std::move(listedAs))
    {
    }
    QString id() const override { return QStringLiteral("addcue:lists-the-track"); }
    QString description() const override { return QStringLiteral("List the track"); }
    QString unit() const override { return QStringLiteral("test"); }
    QStringList formatsTouched() const override { return {QString::fromStdString(m_library)}; }
    ChangeOutcome apply(SaveContext &ctx) override
    {
        const std::string pioneer = ctx.rekordboxPath().toStdString();
        const std::string engine = ctx.enginePath().toStdString();
        // As the edit of another track before this one looks.
        oneLibraryRowsNow(ctx, pioneer, m_stick.file(), false);
        engineRowsNow(ctx, engine, m_stick.file(), nullptr);
        if (m_library == "onelibrary") {
            ctx.backupOnce(pathToUtf8(m_stick.oneLibraryDb()), "test");
            sharedOneLibraryWriter(ctx, pioneer).setTrackPath(pathToUtf8(m_stick.root / pathFromUtf8(m_listedAs)), m_stick.file());
            return ChangeOutcome::success();
        }
        // export.pdb in a copy: the stick's own does not list the track yet.
        const bool rekordbox = m_library == "rekordbox";
        FormatWriteSession &session =
            sharedFormatWriteSession(ctx, m_library, rekordbox ? pioneer : engine, rekordbox ? 100000 : 0, "test");
        check(!rekordbox || session.usesScratch(), "export.pdb is written in a copy");
        pointRowAt(m_stick, m_library, session.writeRoot(), m_stick.track.relative);
        session.noteItemApplied();
        return ChangeOutcome::success();
    }

private:
    const Stick &m_stick;
    std::string m_library;
    std::string m_listedAs;
};

// A library that did not list the track when the edit was made, and does by
// the time it is written: it may hold a cue on the pad nobody was shown, and
// the others are not written without it.
void listedEarlierInTheSave()
{
    for (const auto &[library, inACopy] : std::vector<std::pair<std::string, bool>>{
             {"rekordbox", false}, {"onelibrary", false}, {"engine", false}, {"engine", true}}) {
        const std::string what = "listed by " + library + " earlier in the save" + (inACopy ? ", written in a copy" : "");
        const Stick stick("listed-" + library + (inACopy ? "-copy" : ""));
        std::string elsewhere = stick.track.relative;
        elsewhere.at(std::string("Contents/").size()) = 'q';
        check(elsewhere != stick.track.relative, what + ": another path");
        if (library == "onelibrary") {
            testing::execOnOneLibrary(stick.rootUtf8(), "UPDATE content SET path = '/" + elsewhere + "' WHERE content_id = "
                                                            + stick.track.contentId);
        } else {
            pointRowAt(stick, library, pathToUtf8(library == "engine" ? stick.engine : stick.pioneer), elsewhere);
        }
        const auto listed = [&, library = library] {
            const TrackRows rows = findTrackRows(stick.pioneerQ(), stick.engineQ(), stick.file());
            return (library == "engine" ? rows.engine : library == "rekordbox" ? rows.rekordbox : rows.oneLibrary).state
                == CatalogRows::State::Listed;
        };
        check(!listed(), what + ": not when the edit is made");
        const Kept others = allBut(stick, 8);
        const auto edit = staged(stick, set(6, 8000.0));
        std::vector<std::shared_ptr<PendingChange>> changes{std::make_shared<ListsTheTrack>(stick, library, elsewhere), edit};
        if (inACopy) {
            changes.insert(changes.begin(), std::make_shared<EngineInACopy>());
        }
        const SaveLoopResult result = save(stick, changes);
        check(listed(), what + ": but after the save");
        check(result.error.isEmpty() && result.leftAloneIds == QStringList{edit->id()},
              what + ": the edit is left alone: " + result.error.toStdString());
        const std::string notes = result.notes.join('\n').toStdString();
        const std::string words = "\"Nachtfahrt\" was left alone in every library: " + formatLabel(library).toStdString()
            + " does not list it the way it did when you made this change";
        check(notes.find(words) != std::string::npos, what + ": the summary says \"" + words + "\": " + notes);
        sameBut(stick, others, 8, what);
    }
}

// Analyse again on the track beside an edit of a pad, in either order: each
// reads what the other left.
void besideAnalyseAgain()
{
    for (const bool editFirst : {true, false}) {
        const std::string what = editFirst ? "edit, then Analyse again" : "Analyse again, then edit";
        const Stick stick(editFirst ? "analyse-after" : "analyse-before");
        const fs::path song = pathFromUtf8(stick.file());
        fs::create_directories(song.parent_path());
        fs::copy_file(fixture.parent_path() / "mp3-lead-in" / "lame-cbr-44100.mp3", song, fs::copy_options::overwrite_existing);
        auto analysis = std::make_shared<ImportAnalysis>();
        analysis->waveform.sampleRateHz = 44100;
        analysis->waveform.sampleCount = 10 * 44100;
        analysis->waveform.entries.assign(1500, domain::WaveformEntry{0.5f, 0.5f, 0.5f, 0.5f});
        for (int i = 0; i < 20; ++i) {
            analysis->beats.push_back({i * 500.0, i % 4 + 1});
        }
        analysis->bpm = 120.0;
        const auto again = std::make_shared<ReanalyseTrackChange>(
            stick.file(), "/" + stick.track.relative, pathToQString(stick.root), stick.pioneerQ(), stick.engineQ(),
            std::vector<ReanalyseTrackChange::AnalysisFileOf>{{QStringLiteral("rekordbox"), stick.track.analysisFile},
                                                              {QStringLiteral("onelibrary"), stick.track.analysisFile}},
            analysis, std::string(), QStringLiteral("Nachtfahrt"), QString(), 1);
        const auto edit = staged(stick, set(6, 8000.0));
        check(again->owner() == edit->owner(), what + ": can be staged beside it");
        const auto before = stick.contents();
        const auto grid = [&] {
            std::string out;
            for (const auto &section : rb::AnlzFile::readRaw(stick.dat()).sections) {
                out += section.rawBytes.starts_with("PQTZ") ? section.rawBytes : std::string();
            }
            return out;
        };
        const std::string oldGrid = grid();
        const auto result = editFirst ? saved(stick, {edit, again}, what) : saved(stick, {again, edit}, what);
        check(grid() != oldGrid, what + ": the grid is the new one");
        for (int pad = 1; pad <= 8; ++pad) {
            const PadHeld held = stick.held(pad);
            const bool there = pad == 1 || pad == 2 || (pad >= 4 && pad <= 6);
            for (const rb::PadInLists *lists : {&held.rekordbox, &held.oneLibrary}) {
                check(lists->newer.has_value() == there && lists->older.has_value() == there && !lists->twice
                          && (!there || std::fabs(lists->newer->positionMs - lists->older->positionMs) <= 1.0),
                      what + ": pad " + std::to_string(pad) + " once in each list, at one place");
            }
        }
        if (!editFirst) {
            padIs(stick, 6, 8000.0, 8000.0 * 44.1 - 2257.0, what);
        }
        undone(stick, result, before, what);
    }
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
    refused(label(6, "Neu"), "no library holds");
    refused(label(1, {}), "neither a name nor a colour");
    // rekordbox has a loop on pad 4; Engine's loop 7 is no obstacle.
    for (const PadEdit &edit : {set(4, 1000.0), move(4, 1000.0), clear(4), label(4, "Neu")}) {
        refused(edit, "holds a loop in");
    }
    check(padEditRefusal(set(7, 1000.0), stick.held(7), rows).isEmpty(), "Engine's loop 7 stands beside a cue 7");
    // MP3 cue timing switched in Preferences since the pad was read.
    {
        const PadHeld held = stick.held(6);
        const PadHeld stickAsRead = stick.held(1);
        TrackRows mp3 = rows;
        mp3.engine.spelling = "../Contents/a.mp3";
        TrackRows flac = rows;
        flac.engine.spelling = "../Contents/a.flac";
        TrackRows withoutEngine = mp3;
        withoutEngine.engine = {};
        const auto why = [&](const TrackRows &of) { return padEditRefusal(set(6, 8000.0), held, of); };
        check(why(mp3).isEmpty(), "the setting as it was: no obstacle");
        domain::MatchingPolicy::setCorrectMp3CueTiming(!held.mp3TimesCorrected);
        check(why(mp3).contains("Correct MP3 cue timing") && why(mp3).contains("make the change again"),
              "an MP3 and the setting changed: " + why(mp3).toStdString());
        check(why(mp3).contains("than the one chosen"), "a place was chosen");
        for (const PadEdit &edit : {clear(1), label(1, "Neu")}) {
            const QString text = padEditRefusal(edit, stickAsRead, mp3);
            check(text.contains("Correct MP3 cue timing") && text.contains("make the change again") && !text.contains("chosen"),
                  "no place was chosen: " + text.toStdString());
        }
        check(why(flac).isEmpty() && why(withoutEngine).isEmpty(), "nothing moves for a FLAC, or without Engine");
        domain::MatchingPolicy::setCorrectMp3CueTiming(held.mp3TimesCorrected);
        check(why(mp3).isEmpty(), "and back again");
    }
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

    // Engine's row cannot be asked for its cues: trouble while everything is
    // still only read leaves the track alone, in words without the raw text.
    const Stick asked("trouble-reading");
    const auto onAsked = staged(asked, set(6, 8000.0));
    check(sqlExec(asked.mdb(), "ALTER TABLE PerformanceData RENAME COLUMN quickCues TO quickCuesGone"), "the column");
    leftAlone(asked, onAsked, {"\"Nachtfahrt\" was left alone in every library", "could not read all it has to know"}, "trouble reading Engine");

    // A track no library lists, and one listed under two spellings: a next
    // step that is not a scan alone.
    TrackRows nowhere = findTrackRows(asked.pioneerQ(), asked.engineQ(), asked.rootUtf8() + "/Contents/none.mp3");
    const QString unlisted = padEditRefusal(set(6, 8000.0), {}, nowhere);
    check(unlisted.contains("no library on the stick lists its file") && unlisted.contains("Add it to the stick"),
          "listed nowhere: " + unlisted.toStdString());
    nowhere.oneLibrary.state = CatalogRows::State::Ambiguous;
    const QString spelled = padEditRefusal(set(6, 8000.0), {}, nowhere);
    check(spelled.contains("spelled in different ways") && spelled.contains("In rekordbox, remove the track"),
          "two spellings: " + spelled.toStdString());

    // A library that will not say what it holds: no undo copy can be made of
    // it, so the save stops and nothing has been written.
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

// --- a hot cue and a loop on one pad (#516) ----------------------------------

// Engine's loop 1 (100000.5 to 120000.75 samples at 44.1 kHz) as a Sync wrote
// it into the rekordbox libraries: on pad 1, beside the hot cue there.
constexpr std::uint32_t PairLoopMs = 2268;
constexpr std::uint32_t PairLoopEndMs = 2721;

void putPairOnPad1(const Stick &stick)
{
    std::vector<testing::DressedCue> cues = testing::dressedCues();
    cues.insert(cues.begin() + 1, testing::DressedCue{1, PairLoopMs, PairLoopEndMs, "Loop 1", 0, 0, 0, 0x010203});
    testing::dressAnalysisFiles(stick.ext(), stick.dat(), cues);
    const std::string row = stick.track.contentId;
    testing::execOnOneLibrary(stick.rootUtf8(), "DELETE FROM cue WHERE content_id = " + row);
    for (const std::string cue : {"0, 1, 1000000, 1000000", "0, 1, 2268000, 2721000", "0, 2, 2000000, 2000000",
                                  "0, 4, 3352000, 5007000", "0, 5, 6000000, 6000000", "0, 0, 4000000, 4000000",
                                  "0, 0, 7000000, 7000000"}) {
        testing::execOnOneLibrary(stick.rootUtf8(), "INSERT INTO cue (content_id, isActiveLoop, kind, colorTableIndex, inUsec, "
                                                    "outUsec) VALUES (" + row + ", " + cue.substr(0, 1) + ", " + cue.substr(3, 1)
                                                        + ", 0, " + cue.substr(6) + ")");
    }
    testing::execOnOneLibrary(stick.rootUtf8(), "INSERT INTO hotCueBankList_cue (hotCueBankList_id, cue_id, sequenceNo) "
                                                "SELECT 1, cue_id, kind FROM cue WHERE kind > 0 AND content_id = " + row);
    // Engine's loops as the rekordbox libraries have them, so that a Sync
    // can only differ on what the edit changes: loop 1 beside hot cue 1, the
    // dressed loop on pad 4, no loop 7.
    auto engineRow = djinterop::engine::load_database(pathToUtf8(stick.engine)).track_by_id(std::stoll(stick.engineId));
    std::vector<std::optional<djinterop::loop>> loops(8);
    loops[0] = djinterop::loop{"Loop 1", 100000.5, 120000.75, djinterop::pad_color{0x01, 0x02, 0x03, 0xff}};
    loops[3] = djinterop::loop{"", 3352 * 44.1, 5007 * 44.1, djinterop::pad_color{0x24, 0xff, 0x8c, 0xff}};
    engineRow->set_loops(loops);
}

PadEdit split(PadEdit::Kind kind, int pad, int toPad = 0)
{
    PadEdit edit{kind, pad, 0.0, {}, {}};
    edit.toPad = toPad;
    return edit;
}

// The eight pads as a page reads them.
std::array<PadHeld, 8> heldPads(const Stick &stick)
{
    std::array<PadHeld, 8> out;
    for (int pad = 1; pad <= 8; ++pad) {
        out[static_cast<std::size_t>(pad - 1)] = stick.held(pad);
    }
    return out;
}

std::vector<std::optional<djinterop::loop>> engineLoops(const Stick &stick)
{
    auto loops = djinterop::engine::load_database(pathToUtf8(stick.engine)).track_by_id(std::stoll(stick.engineId))->loops();
    loops.resize(8);
    return loops;
}

// The table's rows of the track: kind, inUsec, outUsec and whether the bank
// list links them, by cue_id.
std::map<std::string, std::string> pairTable(const Stick &stick)
{
    const auto values = oneLibraryValues(stick, "SELECT cue_id, kind, inUsec, outUsec, (SELECT count(*) FROM hotCueBankList_cue "
                                                "AS bank WHERE bank.cue_id = cue.cue_id) FROM cue WHERE content_id = "
                                                    + stick.track.contentId,
                                         5);
    std::map<std::string, std::string> out;
    for (std::size_t i = 0; i + 4 < values.size(); i += 5) {
        out[values[i]] = values[i + 1] + " " + values[i + 2] + " " + values[i + 3] + " " + values[i + 4];
    }
    return out;
}

// What is not on pads 1 and `other` stays byte for byte: the memory lists
// with their end markers, every other pad's entries, and the rest.
Lines restOf(const Stick &stick, int other)
{
    Lines out;
    for (const std::string &file : {stick.ext(), stick.dat()}) {
        for (auto &line : linesOf(file)) {
            if (!line.first.ends_with(" pad 1") && !line.first.ends_with(" pad " + std::to_string(other))
                && !line.first.ends_with(" list 1")) {
                out.push_back(std::move(line));
            }
        }
    }
    return out;
}

// No Sync difference between DeviceLibrary and Engine, nor OneLibrary and
// Engine, in their hot cues and loops: each on the same pad, at the same
// place, a loop as long.
void syncFindsNothing(const Stick &stick, const std::string &what)
{
    const auto key = [](const CuePoint &cue) { return std::pair{cue.hotCueNumber, cue.isLoop}; };
    std::map<std::pair<int, bool>, CuePoint> engine;
    for (const CuePoint &cue : stick.cuesIn("engine")) {
        if (cue.kind == CuePoint::Kind::Hot) {
            engine[key(cue)] = cue;
        }
    }
    for (const std::string format : {"rekordbox", "onelibrary"}) {
        std::map<std::pair<int, bool>, CuePoint> mine;
        for (const CuePoint &cue : stick.cuesIn(format)) {
            if (cue.kind == CuePoint::Kind::Hot) {
                check(mine.emplace(key(cue), cue).second, what + ": " + format + " has one of a kind on pad "
                                                              + std::to_string(cue.hotCueNumber));
            }
        }
        check(mine.size() == engine.size(), what + ": " + format + " has as many hot cues and loops as Engine");
        for (const auto &[at, cue] : mine) {
            const auto there = engine.find(at);
            check(there != engine.end() && std::fabs(there->second.positionMs - cue.positionMs) < 2.0
                      && (!cue.isLoop || std::fabs(there->second.loopEndMs - cue.loopEndMs) < 2.0),
                  what + ": " + format + "'s " + (cue.isLoop ? "loop" : "hot cue") + " on pad "
                      + std::to_string(cue.hotCueNumber) + " is Engine's");
        }
        domain::Track a;
        domain::Track b;
        for (const domain::Track &row : infrastructure::engine::LibdjinteropEngineReader(pathToUtf8(stick.engine)).readAll()) {
            if (row.sourceId == stick.engineId) {
                b = row;
            }
        }
        a = format == "rekordbox" ? testing::deviceLibraryRowWithCues(stick.rootUtf8(), stick.track.rekordboxId).value()
                                  : testing::oneLibraryRowWithCues(stick.rootUtf8(), stick.track.contentId).value();
        a.format = format;
        b.format = "engine";
        const auto now = std::chrono::system_clock::now();
        const domain::SyncPlan plan = domain::SyncPlanner::plan(domain::SyncMatch{a, b}, now, now);
        std::string pads;
        for (const CuePoint &cue : plan.cuesIfAWins) {
            pads += " " + std::to_string(cue.hotCueNumber) + (cue.isLoop ? "L" : "");
        }
        check(!plan.needsChoice, what + ": Sync of " + format + " and Engine asks nothing: " + plan.reasonText + pads);
    }
}

void pairMoveLoop()
{
    const Stick stick("pair-move");
    putPairOnPad1(stick);
    const PadHeld was = stick.held(1);
    check(was.rekordbox.cueAndLoop() && was.oneLibrary.cueAndLoop(), "pair, move: pad 1 holds a hot cue and a loop");
    const std::optional<CueAndLoop> both = cueAndLoopOn(was);
    check(both && both->hot.positionMs == 1000.0 && both->loop.positionMs == PairLoopMs,
          "pair, move: the hot cue at 1000 and the loop at 2268");
    const TrackRows rows = findTrackRows(stick.pioneerQ(), stick.engineQ(), stick.file());
    check(padEditRefusal(move(1, 3000.0), was, rows).contains("holds a hot cue at 0:01.0 and a loop at 0:02.3"),
          "pair, move: another edit of pad 1 says what it holds: " + padEditRefusal(move(1, 3000.0), was, rows).toStdString());
    // Pad 3: Engine has hot cues on 1, 2 and 5 and loops on 1 and 4, rekordbox
    // pads 1, 2, 4 and 5.
    check(firstFreePad(heldPads(stick), 1) == 3, "pair, move: pad 3 is the first free one everywhere, not "
                                                     + std::to_string(firstFreePad(heldPads(stick), 1)));
    const auto before = stick.contents();
    const Lines rest = restOf(stick, 3);
    const auto table = pairTable(stick);
    const std::string loopEntry = [&] {
        for (const auto &[name, bytes] : linesOf(stick.ext())) {
            if (name == "PCO2 pad 1" && bytes[16] == 2) {
                return bytes;
            }
        }
        return std::string();
    }();
    const auto engineBefore = engineLoops(stick);
    const auto result = saved(stick, {staged(stick, split(PadEdit::Kind::MoveLoop, 1, 3))}, "pair, move");

    const PadHeld one = stick.held(1);
    const PadHeld three = stick.held(3);
    check(!one.rekordbox.twice && one.rekordbox.newer && !one.rekordbox.newer->isLoop && one.rekordbox.newer->positionMs == 1000.0
              && one.rekordbox.older && one.rekordbox.older->positionMs == 1000.0,
          "pair, move: DeviceLibrary keeps the hot cue alone on pad 1");
    check(three.rekordbox.newer && three.rekordbox.newer->isLoop && three.rekordbox.newer->positionMs == PairLoopMs
              && three.rekordbox.newer->loopEndMs == PairLoopEndMs && three.rekordbox.older && three.rekordbox.older->isLoop
              && three.rekordbox.older->positionMs == PairLoopMs,
          "pair, move: the loop is on pad 3 for newer and older players");
    check(!one.oneLibrary.twice && three.oneLibrary.newer && three.oneLibrary.newer->isLoop, "pair, move: and in OneLibrary's files");
    // Older players keep pads 1 to 3 in the .DAT.
    bool inDat = false;
    for (const auto &[name, bytes] : linesOf(stick.dat())) {
        inDat = inDat || name == "PCOB pad 3";
    }
    check(inDat, "pair, move: the older list's loop is in the .DAT, with pads 1 to 3");
    std::string moved;
    for (const auto &[name, bytes] : linesOf(stick.ext())) {
        if (name == "PCO2 pad 3") {
            moved = bytes;
        }
    }
    std::string expected = loopEntry;
    if (expected.size() > 16) {
        testing::putBE(expected, 12, 3);
    }
    check(!moved.empty() && moved == expected, "pair, move: the newer list's loop is the entry it was, all but its pad");
    check(restOf(stick, 3) == rest, "pair, move: every other entry, the memory lists and their end markers byte for byte");

    auto tableNow = table;
    for (auto &[id, line] : tableNow) {
        if (line.starts_with("1 2268000")) {
            line.replace(0, 1, "3");
        }
    }
    check(pairTable(stick) == tableNow, "pair, move: OneLibrary's loop row is on pad 3, its cue_id and bank link kept");

    const auto engineAfter = engineLoops(stick);
    check(!engineAfter[0] && engineAfter[2] && engineBefore[0] && *engineAfter[2] == *engineBefore[0] && engineAfter[3] && engineAfter[3] == engineBefore[3],
          "pair, move: Engine's loop 1 is its loop 3, every number, name and colour kept");
    padIs(stick, 1, 1000.0, EnginePad1, "pair, move: the hot cue stays");
    check(result.notes.isEmpty(), "pair, move: nothing to say: " + result.notes.join(' ').toStdString());
    syncFindsNothing(stick, "pair, move");
    undone(stick, result, before, "pair, move");
}

void pairKeepOne()
{
    for (const bool keepHot : {true, false}) {
        const std::string what = keepHot ? "pair, keep the hot cue" : "pair, keep the loop";
        const Stick stick(keepHot ? "pair-keep-hot" : "pair-keep-loop");
        putPairOnPad1(stick);
        const auto before = stick.contents();
        const Lines rest = restOf(stick, 1);
        const auto engineBefore = engineLoops(stick);
        const auto result =
            saved(stick, {staged(stick, split(keepHot ? PadEdit::Kind::KeepHot : PadEdit::Kind::KeepLoop, 1))}, what);
        const PadHeld one = stick.held(1);
        for (const auto &[library, lists] : {std::pair{"DeviceLibrary", &one.rekordbox}, std::pair{"OneLibrary", &one.oneLibrary}}) {
            check(!lists->twice && lists->newer && lists->older && lists->newer->isLoop == !keepHot
                      && lists->older->isLoop == !keepHot
                      && lists->newer->positionMs == (keepHot ? 1000.0 : static_cast<double>(PairLoopMs)),
                  what + ": " + library + " has only the one kept on pad 1");
        }
        check(restOf(stick, 1) == rest, what + ": every other entry, the memory lists and their end markers byte for byte");
        const auto table = pairTable(stick);
        check(table.size() == 6, what + ": one row of the table less");
        for (const auto &[id, line] : table) {
            check(!line.starts_with(keepHot ? "1 2268000" : "1 1000000"), what + ": the row that went is gone: " + line);
        }
        check(result.notes.join('\n').contains("hot cue banks"), what + ": the summary names the bank link that went");
        const auto engineAfter = engineLoops(stick);
        check(keepHot ? !engineAfter[0] : engineAfter[0] == engineBefore[0], what + ": Engine's loop 1");
        check(keepHot ? stick.enginePad(1).has_value() : !stick.enginePad(1).has_value(), what + ": Engine's hot cue 1");
        check(engineAfter[3] && engineAfter[3] == engineBefore[3] && stick.enginePad(2) && stick.enginePad(5), what + ": Engine's others stay");
        syncFindsNothing(stick, what);
        undone(stick, result, before, what);
    }
}

void pairNoFreePad()
{
    const Stick stick("pair-no-free");
    putPairOnPad1(stick);
    // Pads 3, 6, 7 and 8 taken in Engine: none is free everywhere.
    for (const int pad : {3, 6, 7, 8}) {
        stick.setEnginePad(pad, 50000.0 * pad);
    }
    check(firstFreePad(heldPads(stick), 1) == 0, "no free pad: none is free in every library");
    // Pad 3 free once more, then taken after the edit was made.
    stick.setEnginePad(3, std::nullopt);
    const auto noticed = staged(stick, split(PadEdit::Kind::MoveLoop, 1, 3));
    stick.setEnginePad(3, 150000.0);
    leftAlone(stick, noticed, {"Engine DJ has a cue point on pad 3 now", "Open Browse Library again"}, "no free pad, since the edit");
    // Keep one of the two still can.
    const auto kept = saved(stick, {staged(stick, split(PadEdit::Kind::KeepHot, 1))}, "no free pad, keep the hot cue");
    check(!stick.held(1).rekordbox.twice, "no free pad: the loop went");
}

void pairNotAPair()
{
    // Two hot cues on one pad stay refused, and so does a pad without a loop.
    const Stick stick("pair-two-hot");
    std::vector<testing::DressedCue> cues = testing::dressedCues();
    cues.insert(cues.begin() + 1, testing::DressedCue{1, 1500, 0, "Zweite", 0, 0, 0, 0x010203});
    testing::dressAnalysisFiles(stick.ext(), stick.dat(), cues);
    const TrackRows rows = findTrackRows(stick.pioneerQ(), stick.engineQ(), stick.file());
    const PadHeld held = stick.held(1);
    check(held.rekordbox.twice && held.rekordbox.twiceOfAKind && !held.rekordbox.cueAndLoop() && !cueAndLoopOn(held),
          "two hot cues: not a hot cue and a loop");
    for (const PadEdit &edit : {split(PadEdit::Kind::MoveLoop, 1, 3), split(PadEdit::Kind::KeepHot, 1)}) {
        check(padEditRefusal(edit, held, rows).contains("does not hold a hot cue and a loop"), "two hot cues: refused");
    }
    check(padEditRefusal(move(1, 3000.0), held, rows).contains("more than one hot cue"), "two hot cues: as refused as before");
    check(padEditRefusal(split(PadEdit::Kind::KeepLoop, 2), stick.held(2), rows).contains("does not hold a hot cue and a loop"),
          "pad 2 without a loop: refused");
}

// Engine's loop 1 at another place than the one the rekordbox libraries
// have, as one set anew on the player leaves it, or none.
void setEngineLoop1(const Stick &stick, std::optional<std::pair<double, double>> ms)
{
    auto row = djinterop::engine::load_database(pathToUtf8(stick.engine)).track_by_id(std::stoll(stick.engineId));
    auto loops = row->loops();
    loops.resize(8);
    loops[0].reset();
    if (ms) {
        loops[0] = djinterop::loop{"Loop 1", ms->first * 44.1, ms->second * 44.1, djinterop::pad_color{0x01, 0x02, 0x03, 0xff}};
    }
    row->set_loops(loops);
}

void pairEngineDiffers()
{
    // a. A loop set anew on the Prime at 2:30: no choice moves or takes away
    // a loop nobody named, and each says what Engine has.
    {
        const Stick stick("pair-engine-other-loop");
        putPairOnPad1(stick);
        setEngineLoop1(stick, std::pair{150000.0, 152000.0});
        const TrackRows rows = findTrackRows(stick.pioneerQ(), stick.engineQ(), stick.file());
        const PadHeld held = stick.held(1);
        check(cueAndLoopOn(held).has_value(), "Engine's other loop: still a pair in rekordbox's libraries");
        for (const PadEdit &edit : {split(PadEdit::Kind::MoveLoop, 1, 3), split(PadEdit::Kind::KeepHot, 1),
                                    split(PadEdit::Kind::KeepLoop, 1)}) {
            const QString why = padEditRefusal(edit, held, rows);
            check(why.contains("Engine DJ has a loop from 2:30.0 to 2:32.0 on pad 1") && why.contains("Sync the track first"),
                  "Engine's other loop: refused, saying what Engine has: " + why.toStdString());
        }
    }
    // The same at Save: the loop set anew after the choice was made.
    {
        const Stick stick("pair-engine-loop-since");
        putPairOnPad1(stick);
        const auto noticed = staged(stick, split(PadEdit::Kind::KeepHot, 1));
        setEngineLoop1(stick, std::pair{150000.0, 152000.0});
        leftAlone(stick, noticed, {"Engine DJ", "Open Browse Library again"}, "Engine's loop set anew since the edit");
    }
    // b. Engine has hot cue 1 and no loop 1: keeping only the loop would
    // empty pad 1 there. Moving and keeping the hot cue still can.
    {
        const Stick stick("pair-engine-no-loop");
        putPairOnPad1(stick);
        setEngineLoop1(stick, std::nullopt);
        const TrackRows rows = findTrackRows(stick.pioneerQ(), stick.engineQ(), stick.file());
        const PadHeld held = stick.held(1);
        const QString why = padEditRefusal(split(PadEdit::Kind::KeepLoop, 1), held, rows);
        check(why.contains("Engine DJ has only the hot cue on pad 1") && why.contains("Move the loop instead"),
              "no Engine loop: keep the loop refused: " + why.toStdString());
        check(padEditRefusal(split(PadEdit::Kind::KeepHot, 1), held, rows).isEmpty(), "no Engine loop: keep the hot cue can");
        (void)saved(stick, {staged(stick, split(PadEdit::Kind::MoveLoop, 1, 3))}, "no Engine loop, move");
        check(stick.enginePad(1) && engineLoops(stick).size() >= 4 && !engineLoops(stick)[2] && engineLoops(stick)[3],
              "no Engine loop, move: Engine keeps its hot cue 1 and gets no loop 3");
        check(rb::hotCuePadOf(pathToUtf8(stick.pioneer), stick.track.analysisFile, 3)->newer.has_value(),
              "no Engine loop, move: moved in DeviceLibrary");
    }
    // c. Engine's hot cue 1 at 0:30: it is not the one named.
    {
        const Stick stick("pair-engine-other-hot");
        putPairOnPad1(stick);
        stick.setEnginePad(1, 30000.0 * 44.1, "Eins");
        const TrackRows rows = findTrackRows(stick.pioneerQ(), stick.engineQ(), stick.file());
        const PadHeld held = stick.held(1);
        for (const PadEdit &edit : {split(PadEdit::Kind::KeepLoop, 1), split(PadEdit::Kind::KeepHot, 1)}) {
            const QString why = padEditRefusal(edit, held, rows);
            check(why.contains("Engine DJ has a hot cue at 0:30.0 on pad 1"), "Engine's other hot cue: refused: " + why.toStdString());
        }
        check(padEditRefusal(split(PadEdit::Kind::MoveLoop, 1, 3), held, rows).isEmpty(),
              "Engine's other hot cue: moving the loop leaves it alone, so can");
    }
}

void addTableRow(const Stick &stick, int kind, std::int64_t inUsec, std::int64_t outUsec)
{
    testing::execOnOneLibrary(stick.rootUtf8(), "INSERT INTO cue (content_id, isActiveLoop, kind, colorTableIndex, inUsec, outUsec) "
                                                "VALUES (" + stick.track.contentId + ", 0, " + std::to_string(kind) + ", 0, "
                                                    + std::to_string(inUsec) + ", " + std::to_string(outUsec) + ")");
}

void pairTableRows()
{
    // A row on pad 3 only OneLibrary's table has: pad 3 is not free, and it
    // stays where it is.
    {
        const Stick stick("pair-table-row");
        putPairOnPad1(stick);
        addTableRow(stick, 3, 9000000, 9000000);
        // As the page reads the pads: the analysis files have nothing there.
        const TrackPads read =
            readTrackPads(stick.pioneerQ(), stick.engineQ(), findTrackRows(stick.pioneerQ(), stick.engineQ(), stick.file()));
        check(read.held.has_value(), "table row: the pads read: " + read.why.toStdString());
        if (read.held) {
            check((*read.held)[2].inOneLibraryTable && !(*read.held)[2].isFree() && !(*read.held)[2].any(),
                  "table row: pad 3 is not free, and holds no cue");
            check(firstFreePad(*read.held, 1) == 6,
                  "table row: pad 6 is the first free one, not " + std::to_string(firstFreePad(*read.held, 1)));
        }
        const std::size_t rows = pairTable(stick).size();
        (void)saved(stick, {staged(stick, split(PadEdit::Kind::MoveLoop, 1, 6))}, "table row, move to 6");
        check(pairTable(stick).size() == rows, "table row: no row went");
    }
    // ... and one that comes after the edit was made.
    {
        const Stick stick("pair-table-row-since");
        putPairOnPad1(stick);
        const auto noticed = staged(stick, split(PadEdit::Kind::MoveLoop, 1, 3));
        addTableRow(stick, 3, 9000000, 9000000);
        leftAlone(stick, noticed, {"OneLibrary has a cue point on pad 3 now"}, "table row since the edit");
    }
    // Two loops on pad 1 in the table: the track alone is left alone, asked
    // before anything is written.
    {
        const Stick stick("pair-table-two-loops");
        putPairOnPad1(stick);
        addTableRow(stick, 1, 9000000, 9500000);
        leftAlone(stick, staged(stick, split(PadEdit::Kind::KeepHot, 1)), {"OneLibrary's cue table has two loops on pad 1"},
                  "two loops in the table");
    }
    // The table's loop at another place than the one named.
    {
        const Stick stick("pair-table-other-loop");
        putPairOnPad1(stick);
        testing::execOnOneLibrary(stick.rootUtf8(), "UPDATE cue SET inUsec = 8000000, outUsec = 8500000 WHERE kind = 1 AND "
                                                    "outUsec > inUsec AND content_id = " + stick.track.contentId);
        leftAlone(stick, staged(stick, split(PadEdit::Kind::KeepHot, 1)),
                  {"OneLibrary's cue table has a loop from 0:08.0 to 0:08.5 on pad 1"}, "the table's loop elsewhere");
    }
}

// What the rules say of pads read, without a stick to write.
void pairRules()
{
    const Stick stick("pair-rules");
    const TrackRows rows = findTrackRows(stick.pioneerQ(), stick.engineQ(), stick.file());
    const auto at = [](double ms, double endMs = 0.0) {
        CuePoint cue;
        cue.kind = CuePoint::Kind::Hot;
        cue.hotCueNumber = 1;
        cue.positionMs = ms;
        cue.isLoop = endMs > 0.0;
        cue.loopEndMs = endMs;
        return cue;
    };
    PadHeld pair;
    pair.rekordbox.newer = at(1000);
    pair.rekordbox.newerLoop = at(2268, 2721);
    pair.rekordbox.older = at(1000);
    pair.rekordbox.olderLoop = at(2268, 2721);
    pair.rekordbox.twice = true;
    check(cueAndLoopOn(pair).has_value(), "rules: a pair");
    // The loop's end counts as its start does.
    PadHeld ends = pair;
    ends.rekordbox.olderLoop = at(2268, 4000);
    check(!cueAndLoopOn(ends), "rules: a loop ending 1.3 s apart in the two lists is not one loop");
    // Only in the older list: not offered, as it could not be split there.
    PadHeld older;
    older.rekordbox.older = at(1000);
    older.rekordbox.olderLoop = at(2268, 2721);
    older.rekordbox.twice = true;
    check(!cueAndLoopOn(older), "rules: a pair only in the older list is not offered");
    const QString why = padEditRefusal(move(1, 3000.0), older, rows);
    check(why.contains("has a hot cue and a loop on pad 1 only in the list older players read"),
          "rules: and said so: " + why.toStdString());
    // DeviceLibrary with both, OneLibrary with only the hot cue: said as it is.
    PadHeld apart = pair;
    apart.oneLibrary.newer = at(1000);
    apart.oneLibrary.older = at(1000);
    const QString whyApart = padEditRefusal(move(1, 3000.0), apart, rows);
    check(whyApart.contains("DeviceLibrary has a hot cue and a loop on pad 1") && !whyApart.contains("more than one"),
          "rules: a pair in one library: " + whyApart.toStdString());
    // A pad with a row only in OneLibrary's table is not free.
    std::array<PadHeld, 8> pads;
    pads[0] = pair;
    pads[1].inOneLibraryTable = true;
    check(firstFreePad(pads, 1) == 3, "rules: a table row takes its pad");
}

// --- #516 slice 2: Sync and a loop on another pad ----------------------------

// Engine's loops as the case wants them, each (start, end) in ms or none.
void setEngineLoops(const Stick &stick, const std::map<int, std::pair<double, double>> &loops)
{
    auto row = djinterop::engine::load_database(pathToUtf8(stick.engine)).track_by_id(std::stoll(stick.engineId));
    std::vector<std::optional<djinterop::loop>> loopSlots(8);
    for (const auto &[pad, ms] : loops) {
        loopSlots[static_cast<std::size_t>(pad - 1)] = djinterop::loop{"Loop " + std::to_string(pad), ms.first * 44.1,
                                                                   ms.second * 44.1,
                                                                   djinterop::pad_color{0x01, 0x02, 0x03, 0xff}};
    }
    row->set_loops(loopSlots);
}

// What Sync plans for DeviceLibrary against Engine, read as Sync reads them.
domain::SyncPlan syncPlanOf(const Stick &stick)
{
    domain::Track a = testing::deviceLibraryRowWithCues(stick.rootUtf8(), stick.track.rekordboxId).value();
    domain::Track b;
    for (const domain::Track &row : infrastructure::engine::LibdjinteropEngineReader(pathToUtf8(stick.engine)).readAll()) {
        if (row.sourceId == stick.engineId) {
            b = row;
        }
    }
    a.format = "rekordbox";
    b.format = "engine";
    const auto now = std::chrono::system_clock::now();
    return domain::SyncPlanner::plan(domain::SyncMatch{a, b}, now, now);
}

std::shared_ptr<SyncPlanChange> syncChange(const Stick &stick, domain::SyncPlan plan)
{
    auto change = std::make_shared<SyncPlanChange>(stick.pioneerQ(), stick.engineQ(), std::move(plan), 1);
    change->setCheckTargetAsRead(true);
    return change;
}

std::string padsOf(const std::vector<CuePoint> &cues)
{
    std::string out;
    for (const CuePoint &cue : cues) {
        if (cue.kind == CuePoint::Kind::Hot) {
            out += " " + std::to_string(cue.hotCueNumber) + (cue.isLoop ? "L" : "") + "@"
                + std::to_string(std::llround(cue.positionMs));
        }
    }
    return out;
}

// The loop each list of the analysis files holds on `pad`, at its place.
void loopOnPadEverywhere(const Stick &stick, int pad, double ms, double endMs, const std::string &what)
{
    const PadHeld held = stick.held(pad);
    check(held.rekordbox.newer && held.rekordbox.newer->isLoop && std::fabs(held.rekordbox.newer->positionMs - ms) < 2.0
              && std::fabs(held.rekordbox.newer->loopEndMs - endMs) < 2.0,
          what + ": newer players' list (.EXT) has the loop on pad " + std::to_string(pad));
    check(held.rekordbox.older && held.rekordbox.older->isLoop && std::fabs(held.rekordbox.older->positionMs - ms) < 2.0,
          what + ": older players' list has the loop on pad " + std::to_string(pad));
    check(held.oneLibrary.newer && held.oneLibrary.newer->isLoop, what + ": and OneLibrary's files");
    if (pad <= 3) {
        bool inDat = false;
        for (const auto &[name, bytes] : linesOf(stick.dat())) {
            inDat = inDat || name == "PCOB pad " + std::to_string(pad);
        }
        check(inDat, what + ": the older list's loop is in the .DAT, with pads 1 to 3");
    }
}

// The memory lists' end markers: the .DAT's PCOB memory list names its last
// entry (or none), as the RX2 needs.
void memoryListEnds(const Stick &stick, const std::string &what)
{
    for (const auto &section : rb::AnlzFile::readRaw(stick.dat()).sections) {
        if (section.fourcc != Pcob || numberAt(section.rawBytes, 12) != 0) {
            continue;
        }
        const std::uint32_t entries = numberAt(section.rawBytes, 18, 2);
        const std::uint32_t last = rb::AnlzLegacyCueCodec::memoryCountOf(section.rawBytes);
        check(entries == 0 ? last == 0xFFFFFFFFu : last == entries - 1,
              what + ": the memory list's end marker names its last entry (" + std::to_string(last) + " of "
                  + std::to_string(entries) + ")");
    }
}

// 8. Engine has hot cue 1 and loop 1, rekordbox hot cue 1 alone: the Sync
// puts Engine's loop on the first pad free everywhere in every rekordbox
// list, never beside hot cue 1, leaves Engine as it is, settles, and Undo
// puts every byte back. The fixture's rekordbox memory cues sit on Engine
// pads 3 and 6 once a Sync has put them there, so that pad is 7 (#516's plan
// said 3, from the slice 1 fixture, whose Engine had not had that Sync).
// Then the DJ changes the loop on the player: replacing the loop on pad 7 is
// a choice, and choosing it writes pad 7 again.
void syncMovedLoop()
{
    const std::string what = "sync, moved loop";
    const Stick stick("sync-moved-loop");
    setEngineLoops(stick, {{4, {3352.0, 5007.0}}});
    const domain::SyncPlan settle = syncPlanOf(stick);
    if (settle.direction != domain::SyncPlan::Direction::None) {
        (void)saved(stick, {syncChange(stick, settle)}, what + ", the fixture settled");
    }
    const domain::SyncPlan settled = syncPlanOf(stick);
    check(!settled.needsChoice && settled.direction == domain::SyncPlan::Direction::None,
          what + ": the fixture is settled first: " + settled.reasonText + " / Engine" + padsOf(settled.match.trackB.cues));

    setEngineLoops(stick, {{1, {PairLoopMs, PairLoopEndMs}}, {4, {3352.0, 5007.0}}});
    const domain::SyncPlan plan = syncPlanOf(stick);
    check(!plan.needsChoice && plan.direction == domain::SyncPlan::Direction::ToA,
          what + ": a write onto rekordbox: " + plan.reasonText + " / rekordbox" + padsOf(plan.match.trackA.cues)
              + " / Engine" + padsOf(plan.match.trackB.cues) + " / planned" + padsOf(plan.cuesToApply));
    check(plan.padNote.find("Pad 1 loop goes onto pad 7 in rekordbox") != std::string::npos,
          what + ": the row says where the loop goes: " + plan.padNote);
    const auto before = stick.contents();
    // Pad 2 has no name in rekordbox and one somebody typed in Engine, which
    // the write brings along (#549). As rekordbox writes that cue with this
    // name: nothing else of the entry is another.
    const testing::DressedCue unnamed = testing::dressedCues()[1];
    testing::DressedCue named = unnamed;
    named.name = "Zwei";
    check(unnamed.pad == 2 && std::string(unnamed.name).empty()
              && newerEntryOf(stick, 2) == testing::asRekordboxWrites(unnamed),
          what + ": pad 2 is as rekordbox wrote it, without a name");
    Lines rest = restOf(stick, 7);
    std::replace(rest.begin(), rest.end(), std::pair{std::string("PCO2 pad 2"), testing::asRekordboxWrites(unnamed)},
                 std::pair{std::string("PCO2 pad 2"), testing::asRekordboxWrites(named)});
    const auto engineBefore = engineLoops(stick);
    const std::string engineRest = stick.engineBut(0);
    const auto result = saved(stick, {syncChange(stick, plan)}, what);

    loopOnPadEverywhere(stick, 7, PairLoopMs, PairLoopEndMs, what);
    const PadHeld one = stick.held(1);
    check(one.rekordbox.newer && !one.rekordbox.newer->isLoop && !one.rekordbox.twice && !one.oneLibrary.twice,
          what + ": pad 1 keeps its hot cue alone");
    const Lines restNow = restOf(stick, 7);
    std::string differs;
    for (const auto &line : restNow) {
        if (std::find(rest.begin(), rest.end(), line) == rest.end()) {
            differs += " [" + line.first + "]";
        }
    }
    for (const auto &line : rest) {
        if (std::find(restNow.begin(), restNow.end(), line) == restNow.end()) {
            differs += " [gone: " + line.first + "]";
        }
    }
    // Each entry byte for byte; their order in a list is the writer's (the
    // fixture's dressed lists were not in it, and nothing reads the order).
    Lines sortedNow = restNow;
    Lines sortedBefore = rest;
    std::sort(sortedNow.begin(), sortedNow.end());
    std::sort(sortedBefore.begin(), sortedBefore.end());
    check(newerEntryOf(stick, 2) == testing::asRekordboxWrites(named), what + ": pad 2 gets the name typed in Engine alone");
    check(sortedNow == sortedBefore, what + ": every other entry and the memory lists byte for byte:" + differs);
    memoryListEnds(stick, what);
    bool tableRow = false;
    for (const auto &[id, line] : pairTable(stick)) {
        tableRow = tableRow || line.starts_with("7 2268000 2721000");
    }
    check(tableRow, what + ": OneLibrary's cue table has the loop as a row of kind 7");
    check(engineLoops(stick) == engineBefore && stick.engineBut(0) == engineRest, what + ": Engine is as it was (loop 1)");
    const domain::SyncPlan again = syncPlanOf(stick);
    check(!again.needsChoice && again.direction == domain::SyncPlan::Direction::None,
          what + ": a second Sync plans nothing: " + again.reasonText + " / planned" + padsOf(again.cuesToApply));
    undone(stick, result, before, what);

    // Saved again, then the loop changed on the Prime: asked, and Engine's
    // answer replaces the loop on pad 7, twice over.
    (void)saved(stick, {syncChange(stick, syncPlanOf(stick))}, what + ", again");
    for (const double start : {20000.0, 30000.0}) {
        const std::string round = what + ", changed on the player to " + std::to_string(std::llround(start));
        setEngineLoops(stick, {{1, {start, start + 2000.0}}, {4, {3352.0, 5007.0}}});
        const domain::SyncPlan choice = syncPlanOf(stick);
        check(choice.needsChoice && choice.reason == domain::SyncPlan::Reason::LoopOnOtherPad,
              round + ": a choice: " + choice.reasonText);
        domain::SyncPlan replace = choice;
        replace.needsChoice = false;
        replace.direction = domain::SyncPlan::Direction::ToA;
        replace.cuesToApply = choice.cuesIfBWins;
        (void)saved(stick, {syncChange(stick, replace)}, round);
        loopOnPadEverywhere(stick, 7, start, start + 2000.0, round);
        check(!stick.held(1).rekordbox.twice && !stick.held(8).rekordbox.newer, round + ": nothing onto pads 1 or 8");
        memoryListEnds(stick, round);
        const domain::SyncPlan quiet = syncPlanOf(stick);
        check(!quiet.needsChoice && quiet.direction == domain::SyncPlan::Direction::None,
              round + ": then nothing: " + quiet.reasonText);
    }

    // rekordbox's answer, saved onto Engine: the pad 7 loop's place goes on
    // Engine's loop 1 (not as a loop 7), and the track settles.
    const auto engineLoopAt = [&stick](int pad) -> std::optional<std::pair<double, double>> {
        const auto loop = engineLoops(stick)[static_cast<std::size_t>(pad - 1)];
        if (!loop) {
            return std::nullopt;
        }
        return std::pair{loop->start_sample_offset / 44.1, loop->end_sample_offset / 44.1};
    };
    const auto loopNear = [](const std::optional<std::pair<double, double>> &loop, double ms, double endMs) {
        return loop && std::fabs(loop->first - ms) < 2.0 && std::fabs(loop->second - endMs) < 2.0;
    };
    {
        const std::string round = what + ", rekordbox's answer";
        setEngineLoops(stick, {{1, {40000.0, 42000.0}}, {4, {3352.0, 5007.0}}});
        const domain::SyncPlan choice = syncPlanOf(stick);
        check(choice.needsChoice && choice.reason == domain::SyncPlan::Reason::LoopOnOtherPad,
              round + ": a choice: " + choice.reasonText);
        domain::SyncPlan keep = choice;
        keep.needsChoice = false;
        keep.direction = domain::SyncPlan::Direction::ToB;
        keep.cuesToApply = choice.cuesIfAWins;
        (void)saved(stick, {syncChange(stick, keep)}, round);
        check(loopNear(engineLoopAt(1), 30000.0, 32000.0) && !engineLoopAt(7) && loopNear(engineLoopAt(4), 3352.0, 5007.0),
              round + ": Engine's loop 1 at the pad 7 loop's place, no loop 7");
        loopOnPadEverywhere(stick, 7, 30000.0, 32000.0, round);
        const domain::SyncPlan quiet = syncPlanOf(stick);
        check(!quiet.needsChoice && quiet.direction == domain::SyncPlan::Direction::None,
              round + ": then nothing: " + quiet.reasonText);
    }
    // Keep both, saved onto Engine: Engine keeps its loop 1 and gets the
    // pad 7 loop as its loop 7 (name and colour from rekordbox); the next
    // Sync puts Engine's loop 1 on a free pad in rekordbox, then settles.
    {
        const std::string round = what + ", keep both";
        setEngineLoops(stick, {{1, {50000.0, 52000.0}}, {4, {3352.0, 5007.0}}});
        const domain::SyncPlan choice = syncPlanOf(stick);
        check(choice.needsChoice && !choice.cuesIfKeepBoth.empty()
                  && choice.keepBothDirection == domain::SyncPlan::Direction::ToB,
              round + ": a choice with a third way out: " + choice.reasonText);
        domain::SyncPlan both = choice;
        both.needsChoice = false;
        both.direction = choice.keepBothDirection;
        both.cuesToApply = choice.cuesIfKeepBoth;
        (void)saved(stick, {syncChange(stick, both)}, round);
        check(loopNear(engineLoopAt(1), 50000.0, 52000.0) && loopNear(engineLoopAt(7), 30000.0, 32000.0)
                  && loopNear(engineLoopAt(4), 3352.0, 5007.0),
              round + ": Engine holds loops 1, 4 and 7");
        const auto seven = engineLoops(stick)[6];
        const auto ownSeven = stick.held(7).rekordbox.newer;
        check(seven && ownSeven && (ownSeven->comment.empty() || seven->label == ownSeven->comment),
              round + ": loop 7 carries rekordbox's name");
        const domain::SyncPlan next = syncPlanOf(stick);
        check(!next.needsChoice && next.direction == domain::SyncPlan::Direction::ToA && !next.padNote.empty(),
              round + ": the next Sync puts Engine's loop 1 on a free pad: " + next.reasonText + " / " + next.padNote);
        (void)saved(stick, {syncChange(stick, next)}, round + ", next");
        check(!stick.held(1).rekordbox.twice, round + ": nothing beside pad 1's hot cue");
        memoryListEnds(stick, round);
        const domain::SyncPlan quiet = syncPlanOf(stick);
        check(!quiet.needsChoice && quiet.direction == domain::SyncPlan::Direction::None,
              round + ": then nothing: " + quiet.reasonText + " / " + quiet.padNote);
    }
}

// 9. Slice 1's Move the Loop, with Engine keeping its loop 1 (as when
// Engine did not list the track then): Sync plans nothing, and the loop
// does not come back to pad 1. Settled first, as in 8, so Engine holds
// pads 3 and 6 and the loop goes to pad 7.
void moveLoopThenSync()
{
    const std::string what = "move the loop, then Sync";
    const Stick stick("move-then-sync");
    putPairOnPad1(stick);
    const domain::SyncPlan settle = syncPlanOf(stick);
    if (settle.direction != domain::SyncPlan::Direction::None) {
        (void)saved(stick, {syncChange(stick, settle)}, what + ", the fixture settled");
    }
    check(syncPlanOf(stick).direction == domain::SyncPlan::Direction::None, what + ": the fixture is settled first");
    (void)saved(stick, {staged(stick, split(PadEdit::Kind::MoveLoop, 1, 7))}, what);
    setEngineLoops(stick, {{1, {PairLoopMs, PairLoopEndMs}}, {4, {3352.0, 5007.0}}});
    const domain::SyncPlan plan = syncPlanOf(stick);
    check(!plan.needsChoice && plan.direction == domain::SyncPlan::Direction::None,
          what + ": nothing planned: " + plan.reasonText + " / planned" + padsOf(plan.cuesToApply));
    check(!stick.held(1).rekordbox.twice && stick.held(7).rekordbox.newer && stick.held(7).rekordbox.newer->isLoop,
          what + ": pad 1 holds the hot cue alone, pad 7 the loop");
}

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
             {"differing-lists", differingLists},
             {"place-columns", placeColumns},
             {"orphan-link", orphanLink},
             {"bank-links", bankLinks},
             {"origins", originsEnd},
             {"labelKeepsPlace", labelKeepsPlace},
             {"label-flac", labelKeepsSamplePlace},
             {"label-put-back", labelThenPutBack},
             {"allPadsAsOneByOne", allPadsAsOneByOne},
             {"pulled", [] { pulledMidSave(false); }},
             {"pulled-second", [] { pulledMidSave(true); }},
             {"since-staged", changedSinceStaged},
             {"timelines", engineTimelines},
             {"two-changes", twoChanges},
             {"add-cue", besideAddCue},
             {"staged-on-one-pad", stagedOnOnePad},
             {"after-another", afterAnotherChange},
             {"listed-meanwhile", listedEarlierInTheSave},
             {"analyse-again", besideAnalyseAgain},
             {"refused-staging", refusedAtStaging},
             {"refused-save", refusedAtTheSave},
             {"pair-move", pairMoveLoop},
             {"pair-keep", pairKeepOne},
             {"pair-no-free", pairNoFreePad},
             {"pair-not-a-pair", pairNotAPair},
             {"pair-engine-differs", pairEngineDiffers},
             {"pair-table", pairTableRows},
             {"pair-rules", pairRules},
             {"sync-moved-loop", syncMovedLoop},
             {"move-then-sync", moveLoopThenSync}}) {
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
