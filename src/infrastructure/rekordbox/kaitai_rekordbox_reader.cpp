// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"

#include <algorithm>
#include <map>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <unordered_map>
#include <unordered_set>

#include "domain/local_restore.hpp"
#include "infrastructure/paths/file_times.hpp"
#include "infrastructure/file_clock.hpp"
#include "infrastructure/rekordbox/generated/rekordbox_anlz.h"
#include "infrastructure/rekordbox/generated/rekordbox_pdb.h"
#include "infrastructure/rekordbox/anlz_cue_codec.hpp"
#include "infrastructure/rekordbox/anlz_source_for_root.hpp"
#include "infrastructure/rekordbox/big_endian.hpp"
#include "infrastructure/rekordbox/cue_list_check.hpp"
#include "infrastructure/rekordbox/export_ext_tags.hpp"
#include "infrastructure/rekordbox/pdb_lookup.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"

namespace seabass::infrastructure::rekordbox
{

using Pdb = rekordbox_pdb_t;
using Anlz = rekordbox_anlz_t;

constexpr uint32_t PcobFourcc = 0x50434f42;  // "PCOB"
constexpr uint32_t Pco2Fourcc = 0x50434f32;  // "PCO2"
namespace domain = seabass::domain;

std::string rekordboxCueColor(bool hasRgb, unsigned char r, unsigned char g, unsigned char b, int colorId,
                              bool longHotEntry)
{
    if (hasRgb && (r != 0 || g != 0 || b != 0 || (colorId == 0 && !longHotEntry))) {
        char buf[8];
        std::snprintf(buf, sizeof(buf), "#%02X%02X%02X", r, g, b);
        return buf;
    }
    // color_id == 0 is documented (community ANLZ reverse-engineering,
    // e.g. crate-digger) as "no color", the same nxs1-era legacy slot
    // Rekordbox itself falls back to displaying an uncolored pad from.
    // Previously returned as the literal string "0", which doesn't match
    // any other format's own "no color" representation (see
    // libdjinterop_engine_reader.cpp's colorHex()) -- cueSetsEqual()'s
    // exact color comparison was treating every uncolored cue pair as a
    // real conflict because of this string mismatch alone, confirmed as
    // the actual cause of a full batch of "genuine" cross-source sync
    // conflicts that weren't genuine at all.
    if (colorId == 0) {
        return "";
    }
    return std::to_string(colorId);
}

namespace
{

// Non-const reference because the generated _is_null_*()/accessor
// methods are not declared const (they lazily compute and cache the
// field on first access). Thin wrapper around rekordboxCueColor() (see
// that function's own doc comment in the header for the actual logic
// and why it matters) -- extracted there specifically so it has direct
// unit test coverage without needing a full parsed ANLZ file.
std::string cueColor(Anlz::cue_extended_entry_t &cue)
{
    bool hasRgb = !cue._is_null_color_red() && !cue._is_null_color_green() && !cue._is_null_color_blue();
    const bool longHotEntry = hasRgb && cue.hot_cue() != 0
        && cue.len_entry() > std::uint64_t{48} + cue.len_comment();
    return rekordboxCueColor(hasRgb, hasRgb ? cue.color_red() : 0, hasRgb ? cue.color_green() : 0,
                              hasRgb ? cue.color_blue() : 0, static_cast<int>(cue.color_id()), longHotEntry);
}

// isBareSeabassEntry() on a parsed entry: its stored bytes, put together
// again from the parsed fields that function looks at.
bool bareSeabassEntry(Anlz::cue_extended_entry_t &cue)
{
    const std::string &pad = cue._unnamed9();
    if (cue.len_comment() != 0 || (cue.len_entry() != 44 && cue.len_entry() != 48) || pad.size() != 7) {
        return false;
    }
    std::string raw(cue.len_entry(), '\0');
    raw[28] = static_cast<char>(cue.color_id());
    raw.replace(29, pad.size(), pad);
    raw[37] = static_cast<char>(cue.loop_numerator() != 0);
    raw[39] = static_cast<char>(cue.loop_denominator() != 0);
    if (raw.size() == 48) {
        raw[44] = static_cast<char>(cue.color_code());
    }
    return isBareSeabassEntry(raw);
}

// The legacy PCOB lists, for anything they hold that PCO2 does not.
//
// On a modern export PCO2 is a superset and this adds nothing. It is not
// always a modern export: a track last written by an older rekordbox can
// carry hot cues in PCOB alone, and a player of that generation shows
// them. Reading only PCO2 under-reported such a track -- one real stick
// showed one cue here and three on an XDJ-RX2 -- and, now that
// RekordboxCueWriter rewrites the legacy lists too, under-reporting
// would be worse than cosmetic: a save would write back a set that never
// contained them and take them off the player. Read everything that is
// there, and writing it back is safe.
//
// Called for the .EXT and again for the .DAT, because the two hold
// different halves of the legacy set: slots 4-8 live in the .EXT and 1-3
// in the .DAT (see anlz_legacy_cue_codec.hpp).
//
// "The same cue" is decided exactly as LocalRestorePlanner decides it,
// and the reason is visible in the fixture: rekordbox stores one cue in
// both lists at slightly different positions. One real track has all
// eight of its pads recorded 52 ms earlier in the legacy list than in
// PCO2; others differ by 1 ms or by half a second. Comparing positions
// exactly would read that track as sixteen hot cues when a player shows
// eight. So a hot cue is keyed by its slot, because the hardware has one
// cue per pad and two entries for pad 3 are one cue however far apart
// they sit; a memory cue has no slot, so it is the same cue when it is
// within PositionToleranceMs. PCO2 wins either way -- it is the list
// rekordbox refines, and the one modern players read.
void appendLegacyCues(Anlz &anlz, std::vector<domain::CuePoint> &cues)
{
    auto alreadyKnown = [&cues](const domain::CuePoint &candidate) {
        for (const auto &have : cues) {
            if (have.kind != candidate.kind) {
                continue;
            }
            if (candidate.kind == domain::CuePoint::Kind::Hot) {
                if (have.hotCueNumber == candidate.hotCueNumber) {
                    return true;
                }
                continue;
            }
            if (std::abs(have.positionMs - candidate.positionMs) <= domain::LocalRestorePlanner::PositionToleranceMs) {
                return true;
            }
        }
        return false;
    };

    for (const auto &section : *anlz.sections()) {
        if (section->fourcc() != Anlz::SECTION_TAGS_CUES) {
            continue;
        }
        auto *tag = dynamic_cast<Anlz::cue_tag_t *>(section->body());
        if (!tag) {
            continue;
        }
        const bool isHot = tag->type() == Anlz::CUE_LIST_TYPE_HOT_CUES;
        for (const auto &cue : *tag->cues()) {
            domain::CuePoint cp;
            cp.kind = (isHot && cue->hot_cue() != 0) ? domain::CuePoint::Kind::Hot
                                                      : domain::CuePoint::Kind::Memory;
            cp.hotCueNumber = static_cast<int>(cue->hot_cue());
            cp.positionMs = static_cast<double>(cue->time());
            cp.isLoop = cue->type() == Anlz::CUE_ENTRY_TYPE_LOOP;
            if (cp.isLoop) {
                cp.loopEndMs = static_cast<double>(cue->loop_time());
                domain::clampLoopEndToStart(cp);
            }
            // A legacy entry carries no colour or comment of its own.
            if (!alreadyKnown(cp)) {
                cues.push_back(std::move(cp));
            }
        }
    }
}

// Whether the file says it is longer than it is: cut off between two
// sections it parses as a whole one, without the lists that came after.
bool cutShort(const std::string &anlzBytes)
{
    return anlzBytes.size() >= 12 && readU32BE(anlzBytes, 8) > anlzBytes.size();
}

// The generated parser uses a PCO2 entry's comment length without having
// read it when the entry says it is shorter than 44 bytes, so it took or
// refused such a file by what was in memory before (#263). Every entry is
// checked here first; throws for one that is not whole.
void refuseDamagedCueEntries(const std::string &anlzBytes)
{
    if (cutShort(anlzBytes)) {
        throw std::runtime_error("the analysis file is shorter than its header says");
    }
    for (const AnlzRawSection &section : cueSectionsOfBytes(anlzBytes, "the analysis file")) {
        if (section.fourcc == Pco2Fourcc && section.rawBytes.size() >= 20) {
            AnlzCueCodec::decodeHotCues(section.rawBytes, readU32BE(section.rawBytes, 12));
        }
    }
}

// Whether `cues` has at least as many cues of each kind as the .DAT's
// lists, for a .DAT that could not be read: then they are the same cues in
// the modern list. Counted by what a list says and by its size, whichever
// is more, as either can be the damaged part.
bool holdsEveryLegacyCue(const std::vector<domain::CuePoint> &cues, const std::string &datBytes)
{
    constexpr std::size_t HeaderSize = 24;
    constexpr std::size_t EntrySize = 56;
    if (cutShort(datBytes)) {
        return false;
    }
    try {
        for (const AnlzRawSection &section : cueSectionsOfBytes(datBytes, "the .DAT")) {
            if (section.fourcc != PcobFourcc) {
                continue;
            }
            if (section.rawBytes.size() < HeaderSize) {
                return false;
            }
            const bool memory = readU32BE(section.rawBytes, 12) == CueListTypeMemory;
            const std::size_t listed = std::max<std::size_t>(readU16BE(section.rawBytes, 18),
                                                             (section.rawBytes.size() - HeaderSize) / EntrySize);
            // The .DAT's hot cues are pads 1 to 3.
            const auto held = std::count_if(cues.begin(), cues.end(), [memory](const domain::CuePoint &cue) {
                return memory ? cue.kind == domain::CuePoint::Kind::Memory
                              : cue.kind == domain::CuePoint::Kind::Hot && cue.hotCueNumber <= 3;
            });
            if (static_cast<std::size_t>(held) < listed) {
                return false;
            }
        }
    } catch (const std::exception &) {
        return false;
    }
    return true;
}

// Takes the file's bytes rather than its path: where they came from is
// the AnlzByteSource's business (a real PIONEER folder, or an entry in a
// stick backup being browsed). Kaitai parses from any std::istream, so
// this is the same parse either way.
//
// `datBytes` is the same track's .DAT file when the caller has it. It is
// optional only because one caller (the waveform reader) has no use for
// cues at all; a caller reading cues to write them back later must pass
// it, or the legacy slots 1-3 are invisible and the next save deletes
// them.
//
// `legacyUnread` is set when a legacy list could not be read and the
// result may lack cues it holds.
std::vector<domain::CuePoint> readCues(const std::string &anlzBytes, const std::string &datBytes, bool &legacyUnread)
{
    std::vector<domain::CuePoint> cues;
    if (anlzBytes.empty()) {
        return cues;
    }
    refuseDamagedCueEntries(anlzBytes);
    std::istringstream ifs(anlzBytes, std::ios::binary);
    kaitai::kstream ks(&ifs);
    Anlz anlz(&ks);
    for (const auto &section : *anlz.sections()) {
        if (section->fourcc() != Anlz::SECTION_TAGS_CUES_2) {
            continue;
        }
        auto *tag = dynamic_cast<Anlz::cue_extended_tag_t *>(section->body());
        if (!tag) {
            continue;
        }

        bool isHot = tag->type() == Anlz::CUE_LIST_TYPE_HOT_CUES;
        for (const auto &cue : *tag->cues()) {
            domain::CuePoint cp;
            cp.kind = (isHot && cue->hot_cue() != 0) ? domain::CuePoint::Kind::Hot
                                                      : domain::CuePoint::Kind::Memory;
            cp.hotCueNumber = static_cast<int>(cue->hot_cue());
            cp.positionMs = static_cast<double>(cue->time());
            cp.isLoop = cue->type() == Anlz::CUE_ENTRY_TYPE_LOOP;
            if (cp.isLoop) {
                cp.loopEndMs = static_cast<double>(cue->loop_time());
                domain::clampLoopEndToStart(cp);
            }
            cp.color = cueColor(*cue);
            cp.paletteCode = cue->_is_null_color_code() ? 0 : cue->color_code();
            if (!cue->_is_null_comment()) {
                cp.comment = domain::withoutTrailingNuls(cue->comment());
            }
            cp.bareSeabassEntry = bareSeabassEntry(*cue);
            cues.push_back(std::move(cp));
        }
    }
    // The same parse: parsing the .EXT a second time for its legacy list
    // was half of this function's CPU, and every section, waveforms
    // included, is materialised by a parse.
    //
    // The legacy lists add only what the modern list above does not
    // already hold, so a damaged one costs nothing that matters: a
    // section rekordbox's own PCO2 list covers. A real stick (WHALESHARK,
    // 2026-09-26) carried two .DAT files whose memory PCOB claimed one
    // entry that did not start with PCPT; kaitai threw, and until here
    // that one exception threw away every cue of the track AND the whole
    // library, since the caller stopped at the first track it could not
    // read. The modern list is kept; the damaged legacy one is reported.
    try {
        appendLegacyCues(anlz, cues);
    } catch (const std::exception &e) {
        std::cerr << "warning: a legacy cue list could not be read, the modern list stands alone: " << e.what()
                  << "\n";
    }
    if (!datBytes.empty()) {
        try {
            if (cutShort(datBytes)) {
                throw std::runtime_error("the .DAT is shorter than its header says");
            }
            std::istringstream datStream(datBytes, std::ios::binary);
            kaitai::kstream datKs(&datStream);
            Anlz dat(&datKs);
            appendLegacyCues(dat, cues);
        } catch (const std::exception &e) {
            legacyUnread = !holdsEveryLegacyCue(cues, datBytes);
            std::cerr << "warning: a legacy cue list could not be read, the modern list stands alone: " << e.what()
                      << "\n";
        }
    }
    return cues;
}

struct PlaylistTreeInfo
{
    std::string name;
    uint32_t parentId = 0;
    bool isFolder = false;
    uint32_t sortOrder = 0;
};

// The titles of a playlist id and of every folder above it, top level
// first, by walking parent_id links up to the root. Guards against a
// malformed/cyclic parent chain rather than looping forever.
std::vector<std::string> playlistTitles(uint32_t id, const std::unordered_map<uint32_t, PlaylistTreeInfo> &tree)
{
    std::vector<std::string> parts;
    uint32_t current = id;
    for (int guard = 0; current != 0 && guard < 64; ++guard) {
        auto it = tree.find(current);
        if (it == tree.end()) {
            break;
        }
        parts.push_back(it->second.name);
        current = it->second.parentId;
    }
    std::reverse(parts.begin(), parts.end());
    return parts;
}

// The full path (e.g. "Techno/Peak Time"): playlistTitles joined with "/".
std::string playlistPath(uint32_t id, const std::unordered_map<uint32_t, PlaylistTreeInfo> &tree)
{
    const std::vector<std::string> parts = playlistTitles(id, tree);
    std::string path;
    for (size_t i = 0; i < parts.size(); ++i) {
        if (i != 0) {
            path += "/";
        }
        path += parts[i];
    }
    return path;
}

// Every track's playlist memberships in export.pdb, by track id: id ->
// {name, parent, isFolder} from PLAYLIST_TREE, then track id -> playlist
// path(s) from PLAYLIST_ENTRIES. Both tables are small, so this is done
// fully upfront rather than per-track. readCatalog() fills each track's
// playlists from it, and rekordboxPlaylistMemberships() hands it out for
// a refresh of the playlists alone.
std::unordered_map<uint32_t, std::vector<domain::PlaylistMembership>> playlistMembershipsOf(Pdb &pdb)
{
    std::unordered_map<uint32_t, PlaylistTreeInfo> playlistTreeById;
    for (const auto &table : *pdb.tables()) {
        if (table->type() != Pdb::PAGE_TYPE_PLAYLIST_TREE) {
            continue;
        }
        forEachDataPage(*table, [&](Pdb::page_t *page) {
            for (const auto &group : *page->row_groups()) {
                for (const auto &row : *group->rows()) {
                    if (!row->present()) {
                        continue;
                    }
                    auto *rowPlaylist = dynamic_cast<Pdb::playlist_tree_row_t *>(row->body());
                    if (!rowPlaylist) {
                        continue;
                    }
                    playlistTreeById[rowPlaylist->id()] = PlaylistTreeInfo{
                        sqlText(rowPlaylist->name()),
                        rowPlaylist->parent_id(),
                        rowPlaylist->raw_is_folder() != 0,
                    };
                }
            }
        });
    }

    std::unordered_map<uint32_t, std::vector<domain::PlaylistMembership>> playlistsByTrackId;
    for (const auto &table : *pdb.tables()) {
        if (table->type() != Pdb::PAGE_TYPE_PLAYLIST_ENTRIES) {
            continue;
        }
        forEachDataPage(*table, [&](Pdb::page_t *page) {
            for (const auto &group : *page->row_groups()) {
                for (const auto &row : *group->rows()) {
                    if (!row->present()) {
                        continue;
                    }
                    auto *rowEntry = dynamic_cast<Pdb::playlist_entry_row_t *>(row->body());
                    if (!rowEntry) {
                        continue;
                    }
                    auto it = playlistTreeById.find(rowEntry->playlist_id());
                    if (it == playlistTreeById.end() || it->second.isFolder) {
                        continue;
                    }
                    playlistsByTrackId[rowEntry->track_id()].push_back(domain::PlaylistMembership{
                        playlistPath(rowEntry->playlist_id(), playlistTreeById),
                        static_cast<int>(rowEntry->entry_index()),
                        rowEntry->playlist_id(),
                        playlistTitles(rowEntry->playlist_id(), playlistTreeById),
                    });
                }
            }
        });
    }
    return playlistsByTrackId;
}

// The .DAT's own (legacy) lists, of its bytes; nothing where they do not
// read whole.
std::optional<std::vector<domain::CuePoint>> legacyCuesOfDat(const std::string &bytes)
{
    if (bytes.empty() || cutShort(bytes)) {
        return std::nullopt;
    }
    try {
        std::istringstream stream(bytes, std::ios::binary);
        kaitai::kstream ks(&stream);
        Anlz dat(&ks);
        std::vector<domain::CuePoint> cues;
        appendLegacyCues(dat, cues);
        return cues;
    } catch (const std::exception &) {
        return std::nullopt;
    }
}

}  // namespace

std::optional<std::vector<domain::CuePoint>> readAnalysisFileCues(AnlzByteSource &source,
                                                                 const std::string &analyzePath,
                                                                 domain::Track::CueListsCheck *cueLists,
                                                                 bool *cuesDamaged,
                                                                 std::optional<std::vector<domain::CuePoint>> *datCues)
{
    if (datCues) {
        datCues->reset();
    }
    using CueListsCheck = domain::Track::CueListsCheck;
    // Set by the source when a file is there but its bytes will not read:
    // damage, not a missing file, so the cues it holds are reported as
    // possibly missing rather than as never analysed.
    bool damaged = false;
    // A caller that does not ask for it must not take the file for one
    // without cues: an undo would be planned on that.
    const auto refuseDamaged = [&](bool wantExt) {
        if (damaged && !cuesDamaged) {
            if (cueLists) {
                *cueLists = CueListsCheck::Unreadable;
            }
            throw AnalysisFileUnreadable(anlzRelativePath(analyzePath, wantExt) + " could not be read whole");
        }
    };
    auto bytes = source.read(anlzRelativePath(analyzePath, /*wantExt=*/true), &damaged);
    refuseDamaged(true);
    // A pulled stick leaves files of 0 bytes: no file, and none to write to.
    if (!bytes || bytes->empty()) {
        if (cueLists) {
            *cueLists = CueListsCheck::Unreadable;
        }
        if (cuesDamaged) {
            *cuesDamaged = damaged;
        }
        return std::nullopt;
    }
    // The .DAT as well: hot cues 1-3 live only in its legacy list, and a
    // save writes that list back from what was read here. It is the small
    // one of the pair (8 KB against 167 KB on a real track), and a missing
    // one just yields nothing.
    auto datBytes = source.read(anlzRelativePath(analyzePath, /*wantExt=*/false), &damaged);
    refuseDamaged(false);
    if (cueLists) {
        // The cue list audit's own comparison, of the bytes in hand. A
        // file missing or not an analysis file is unreadable there too.
        *cueLists = CueListsCheck::Unreadable;
        if (datBytes) {
            try {
                const std::string datLabel = anlzRelativePath(analyzePath, /*wantExt=*/false);
                const std::string extLabel = anlzRelativePath(analyzePath, /*wantExt=*/true);
                const CueListsCompared compared = compareCueSections(cueSectionsOfBytes(*datBytes, datLabel),
                                                                     cueSectionsOfBytes(*bytes, extLabel), datLabel,
                                                                     extLabel);
                // Lists the check could not compare (a memory list it
                // cannot read, a list that does not decode) are not lists
                // that agree: the cue list audit names them, and the summary
                // counts them with the files it could not read.
                if (!compared.shape.malformed.empty() || !compared.listsMalformed.empty()) {
                    *cueLists = CueListsCheck::Unreadable;
                } else {
                    *cueLists = compared.disagreement && compared.disagreement->any() ? CueListsCheck::Disagree
                                                                                       : CueListsCheck::Examined;
                }
            } catch (const std::exception &) {
                // Left Unreadable.
            }
        }
    }
    try {
        bool legacyUnread = false;
        auto cues = readCues(*bytes, datBytes ? *datBytes : std::string(), legacyUnread);
        if (cuesDamaged) {
            *cuesDamaged = legacyUnread || damaged;
        } else if (legacyUnread) {
            throw std::runtime_error("a legacy cue list could not be read");
        }
        if (datCues && datBytes && !legacyUnread && !damaged) {
            *datCues = legacyCuesOfDat(*datBytes);
        }
        return cues;
    } catch (const std::exception &e) {
        if (cuesDamaged) {
            *cuesDamaged = true;
        }
        throw AnalysisFileUnreadable(e.what());
    }
}

std::vector<domain::CuePoint> readDatCues(AnlzByteSource &source, const std::string &analyzePath)
{
    bool damaged = false;
    const auto bytes = source.read(anlzRelativePath(analyzePath, /*wantExt=*/false), &damaged);
    if (damaged || !bytes) {
        return {};
    }
    return legacyCuesOfDat(*bytes).value_or(std::vector<domain::CuePoint>{});
}

std::optional<std::int64_t> analysisFileModifiedAt(const std::string &pioneerRoot, const std::string &analyzePath)
{
    // The conversion is spelled out here rather than borrowed from
    // stick_tree_walker's toUnixSeconds: this reader is compiled into
    // narrow test targets that list their own sources, and the walker
    // would drag its directory reader in with it.
    std::error_code ec;
    const auto written = seabass::infrastructure::lastWriteTime(
        pathFromUtf8(pioneerRoot) / pathFromUtf8(anlzRelativePath(analyzePath, /*wantExt=*/true)), ec);
    if (ec) {
        return std::nullopt;
    }
    const auto asSystem = infrastructure::toSystemClock(written);
    return std::chrono::duration_cast<std::chrono::seconds>(asSystem.time_since_epoch()).count();
}

// Resolves the analysis-file source from the root itself rather than
// taking one: a browsed stick backup's extracted catalogs carry a marker
// naming their archive, so every existing construction of this reader --
// the CLI, the catalog cache, the corpus runner -- reads a backup
// correctly without knowing backups exist. See anlzSourceForPioneerRoot().
KaitaiRekordboxReader::KaitaiRekordboxReader(std::string pioneerRoot)
    : m_pioneerRoot(pioneerRoot), m_anlzSource(anlzSourceForPioneerRoot(pioneerRoot))
{
}

KaitaiRekordboxReader::KaitaiRekordboxReader(std::string pioneerRoot, std::shared_ptr<AnlzByteSource> anlzSource)
    : m_pioneerRoot(std::move(pioneerRoot)), m_anlzSource(std::move(anlzSource))
{
    if (!m_anlzSource) {
        m_anlzSource = std::make_shared<FilesystemAnlzSource>(m_pioneerRoot);
    }
}

std::vector<domain::Track> KaitaiRekordboxReader::readAll()
{
    // The catalog pass is a tenth of a second against the ANLZ pass's
    // seconds, so the one progress bar a caller of readAll() has always
    // seen follows the ANLZ pass, under the label it always had. The
    // catalog pass still checks the cancellation token per track.
    auto tracks = readCatalog(application::NullProgressReporter::instance());
    readAnalysis(tracks, *m_progress, "Scanning rekordbox tracks");
    return tracks;
}

std::optional<size_t> KaitaiRekordboxReader::countTracks()
{
    const std::filesystem::path pdbPath = pathFromUtf8(m_pioneerRoot) / "rekordbox" / "export.pdb";
    std::ifstream ifs(pdbPath, std::ifstream::binary);
    if (!ifs.is_open()) {
        return std::nullopt;
    }
    try {
        kaitai::kstream ks(&ifs);
        Pdb pdb(false, &ks);
        // The same pre-pass readCatalog() makes before it announces:
        // page headers only, no row parsed.
        size_t totalRows = 0;
        for (const auto &table : *pdb.tables()) {
            if (table->type() != Pdb::PAGE_TYPE_TRACKS) {
                continue;
            }
            forEachDataPage(*table, [&totalRows](Pdb::page_t *page) { totalRows += page->num_rows(); });
        }
        return totalRows;
    } catch (const std::exception &) {
        return std::nullopt;
    }
}

std::vector<domain::Track> KaitaiRekordboxReader::readTracks()
{
    return readCatalog(*m_progress);
}

void KaitaiRekordboxReader::fillCues(std::vector<domain::Track> &tracks)
{
    readAnalysis(tracks, *m_progress, "Reading rekordbox cues");
}

std::vector<domain::Track> KaitaiRekordboxReader::readCatalog(application::ProgressReporter &progress)
{
    std::vector<domain::Track> tracks;
    m_analyzePathBySourceId.clear();
    m_damage = {};

    const std::filesystem::path pdbPath = pathFromUtf8(m_pioneerRoot) / "rekordbox" / "export.pdb";
    std::ifstream ifs(pdbPath, std::ifstream::binary);
    if (!ifs.is_open()) {
        throw std::runtime_error("could not open " + pathToUtf8(pdbPath));
    }

    kaitai::kstream ks(&ifs);
    Pdb pdb(false, &ks);

    // file_path (e.g. "/Contents/Artist/Album/01_track.mp3") is relative to
    // the stick root, i.e. the PIONEER folder's parent. Normalized before
    // the parent is taken: of "STICK/PIONEER/", parent_path() is the
    // PIONEER folder itself (#87).
    const std::string stickRoot = paths::normalStickRootForCatalogPath(m_pioneerRoot);

    // One damaged row in a lookup table must not stop the whole list (#506).
    // Kaitai parses a row's strings when the row body is first touched, so a
    // bogus string length throws from row->body() and the row's id is not
    // readable either. The row is skipped and named on stderr; a track that
    // points at it finds no row: a genre then comes back genreUnread (the
    // "could not be read" state), an artist, album or key leaves its name
    // empty and the track namesUnread.
    const auto warnDamagedRow = [](const char *table, const std::exception &e) {
        std::cerr << "warning: export.pdb " << table << " row is damaged and was skipped: " << e.what() << "\n";
    };

    // Artist names live in their own normalized table; track rows only
    // carry an artist_id foreign key into it.
    std::unordered_map<uint32_t, std::string> artistNameById;
    for (const auto &table : *pdb.tables()) {
        if (table->type() != Pdb::PAGE_TYPE_ARTISTS) {
            continue;
        }
        forEachDataPage(*table, [&](Pdb::page_t *page) {
            for (const auto &group : *page->row_groups()) {
                for (const auto &row : *group->rows()) {
                    if (!row->present()) {
                        continue;
                    }
                    try {
                        auto *rowArtist = dynamic_cast<Pdb::artist_row_t *>(row->body());
                        if (!rowArtist) {
                            continue;
                        }
                        artistNameById[rowArtist->id()] = sqlText(rowArtist->name());
                    } catch (const std::exception &e) {
                        warnDamagedRow("artists", e);
                    }
                }
            }
        });
    }

    // Album titles, same shape as artists above: their own normalized
    // table, with track rows carrying an album_id into it. A track with
    // no album has album_id 0, which matches no row and correctly leaves
    // the field empty.
    std::unordered_map<uint32_t, std::string> albumNameById;
    for (const auto &table : *pdb.tables()) {
        if (table->type() != Pdb::PAGE_TYPE_ALBUMS) {
            continue;
        }
        forEachDataPage(*table, [&](Pdb::page_t *page) {
            for (const auto &group : *page->row_groups()) {
                for (const auto &row : *group->rows()) {
                    if (!row->present()) {
                        continue;
                    }
                    try {
                        auto *rowAlbum = dynamic_cast<Pdb::album_row_t *>(row->body());
                        if (!rowAlbum) {
                            continue;
                        }
                        albumNameById[rowAlbum->id()] = sqlText(rowAlbum->name());
                    } catch (const std::exception &e) {
                        warnDamagedRow("albums", e);
                    }
                }
            }
        });
    }

    // Genre names (#368): a track's genre_id 0 means none and matches no
    // row; a row with an empty name stays empty, which also means none.
    std::unordered_map<uint32_t, std::string> genreNameById;
    for (const auto &table : *pdb.tables()) {
        if (table->type() != Pdb::PAGE_TYPE_GENRES) {
            continue;
        }
        forEachDataPage(*table, [&](Pdb::page_t *page) {
            for (const auto &group : *page->row_groups()) {
                for (const auto &row : *group->rows()) {
                    if (!row->present()) {
                        continue;
                    }
                    try {
                        auto *rowGenre = dynamic_cast<Pdb::genre_row_t *>(row->body());
                        if (!rowGenre) {
                            continue;
                        }
                        genreNameById[rowGenre->id()] = sqlText(rowGenre->name());
                    } catch (const std::exception &e) {
                        warnDamagedRow("genres", e);
                    }
                }
            }
        });
    }

    // Musical key names live in their own table; track rows only carry a
    // key_id foreign key into it.
    std::unordered_map<uint32_t, std::string> keyNameById;
    for (const auto &table : *pdb.tables()) {
        if (table->type() != Pdb::PAGE_TYPE_KEYS) {
            continue;
        }
        forEachDataPage(*table, [&](Pdb::page_t *page) {
            for (const auto &group : *page->row_groups()) {
                for (const auto &row : *group->rows()) {
                    if (!row->present()) {
                        continue;
                    }
                    try {
                        auto *rowKey = dynamic_cast<Pdb::key_row_t *>(row->body());
                        if (!rowKey) {
                            continue;
                        }
                        keyNameById[rowKey->id()] = sqlText(rowKey->name());
                    } catch (const std::exception &e) {
                        warnDamagedRow("keys", e);
                    }
                }
            }
        });
    }

    // Cover art images live in their own table; track rows only carry an
    // artwork_id foreign key into it.
    std::unordered_map<uint32_t, std::string> artworkPathById;
    for (const auto &table : *pdb.tables()) {
        if (table->type() != Pdb::PAGE_TYPE_ARTWORK) {
            continue;
        }
        forEachDataPage(*table, [&](Pdb::page_t *page) {
            for (const auto &group : *page->row_groups()) {
                for (const auto &row : *group->rows()) {
                    if (!row->present()) {
                        continue;
                    }
                    try {
                        auto *rowArtwork = dynamic_cast<Pdb::artwork_row_t *>(row->body());
                        if (!rowArtwork) {
                            continue;
                        }
                        artworkPathById[rowArtwork->id()] = sqlText(rowArtwork->path());
                    } catch (const std::exception &e) {
                        warnDamagedRow("artwork", e);
                    }
                }
            }
        });
    }

    // Playlists: track id -> playlist path(s), see playlistMembershipsOf.
    // A damaged playlist entry (#508) costs the playlists, all of them: a
    // track in some of its playlists would say it left the others. The
    // tracks come back in none, and m_damage says why.
    std::unordered_map<uint32_t, std::vector<domain::PlaylistMembership>> playlistsByTrackId;
    try {
        playlistsByTrackId = playlistMembershipsOf(pdb);
    } catch (const std::exception &e) {
        playlistsByTrackId.clear();
        m_damage.playlistsUnread = e.what();
        if (m_damage.playlistsUnread.empty()) {
            m_damage.playlistsUnread = "a playlist entry does not read";
        }
        std::cerr << "warning: export.pdb playlists are damaged and were not read: " << e.what() << "\n";
    }

    // Pre-pass: count rows across the tracks table's pages (cheap -- just
    // reads page headers, no per-row parsing) so progress can show a real
    // percentage rather than an indeterminate count.
    size_t totalRows = 0;
    for (const auto &table : *pdb.tables()) {
        if (table->type() != Pdb::PAGE_TYPE_TRACKS) {
            continue;
        }
        forEachDataPage(*table, [&totalRows](Pdb::page_t *page) { totalRows += page->num_rows(); });
    }

    progress.start("Scanning rekordbox tracks", totalRows);
    size_t processed = 0;

    for (const auto &table : *pdb.tables()) {
        if (table->type() != Pdb::PAGE_TYPE_TRACKS) {
            continue;
        }

        forEachDataPage(*table, [&](Pdb::page_t *page) {
            for (const auto &group : *page->row_groups()) {
                for (const auto &row : *group->rows()) {
                    if (!row->present()) {
                        continue;
                    }
                    // A damaged track entry (#508): one whose file path
                    // does not read is left out and counted, since nothing
                    // says which file it is; a damaged title, file name,
                    // comment or analysis path keeps the track, marked.
                    Pdb::track_row_t *rowTrack = nullptr;
                    std::string trackFilePath;
                    try {
                        rowTrack = dynamic_cast<Pdb::track_row_t *>(row->body());
                        if (!rowTrack) {
                            continue;
                        }
                        trackFilePath = sqlText(rowTrack->file_path());
                    } catch (const std::exception &e) {
                        ++m_damage.tracksLeftOut;
                        std::cerr << "warning: export.pdb track row";
                        if (rowTrack) {
                            std::cerr << " id=" << rowTrack->id();
                        }
                        std::cerr << " is damaged and was left out, its file path does not read: " << e.what() << "\n";
                        continue;
                    }
                    const auto textOf = [&](auto read, const char *field, bool &unread) -> std::string {
                        try {
                            return sqlText(read());
                        } catch (const std::exception &e) {
                            unread = true;
                            std::cerr << "warning: export.pdb track row id=" << rowTrack->id() << ": its " << field
                                      << " is damaged and was not read: " << e.what() << "\n";
                            return {};
                        }
                    };

                    domain::Track track;
                    track.sourceId = std::to_string(rowTrack->id());
                    track.format = "rekordbox";
                    track.title = textOf([&] { return rowTrack->title(); }, "title", track.namesUnread);
                    // A file name that does not read is the file path's
                    // last part, filled in below once that is read (#508):
                    // no name the DJ gave is missing.
                    bool filenameUnread = false;
                    track.filename = textOf([&] { return rowTrack->filename(); }, "file name", filenameUnread);
                    auto albumIt = albumNameById.find(rowTrack->album_id());
                    if (albumIt != albumNameById.end()) {
                        track.album = albumIt->second;
                    } else if (rowTrack->album_id() != 0) {
                        track.namesUnread = true;  // names an album row that is not there
                    }
                    auto genreIt = genreNameById.find(rowTrack->genre_id());
                    if (genreIt != genreNameById.end()) {
                        track.genre = genreIt->second;
                    } else if (rowTrack->genre_id() != 0) {
                        track.genreUnread = true;  // names a genre row that is not there
                    }
                    auto artistIt = artistNameById.find(rowTrack->artist_id());
                    if (artistIt != artistNameById.end()) {
                        track.artist = artistIt->second;
                    } else if (rowTrack->artist_id() != 0) {
                        track.namesUnread = true;
                    }
                    if (!trackFilePath.empty()) {
                        // make_preferred(): trackFilePath is rekordbox's own
                        // forward-slash convention regardless of platform,
                        // while stickRoot (built from a real fs::path, see
                        // above) is already native. The plain concatenation
                        // this used to be is a fine path for actual file
                        // I/O -- Windows accepts either slash -- but not for
                        // string equality, which is exactly how this same
                        // path gets matched against OneLibraryReader's own
                        // (already-normalized, see its own make_preferred()
                        // call) filePath elsewhere: onelibrary_wal_checkpoint_
                        // test's cross-catalog match silently found nothing
                        // on Windows and every downstream assertion failed
                        // on a fixture precondition instead, confirmed
                        // directly. The same mismatch this project already
                        // fixed once for OneLibraryReader::readAll(), missed
                        // here.
                        //
                        // make_preferred() alone was not enough: it rewrites
                        // which character a separator uses, not how many
                        // appear together. trackFilePath already carries its
                        // own leading "/" (this is a stick-root-relative
                        // path, see the comment above stickRoot's own
                        // definition) and stickRoot -- the PIONEER folder's
                        // parent -- ends in one too whenever PIONEER sits
                        // directly under the stick root, which every real
                        // stick does. The two leading separators surviving
                        // make_preferred() as "E:\\\Contents\..." (three
                        // backslashes after the drive, not one) is why a
                        // live rig test comparing this against
                        // OneLibraryReader's own (correctly single-slash-
                        // stripped) filePath on Windows found the same file
                        // listed under two different strings and matched
                        // nothing -- confirmed directly, counting the
                        // backslashes either side. Stripped the same way
                        // OneLibraryReader::readAll() already strips relPath.
                        // fs::path's own operator/ rather than string
                        // concatenation, too: it inserts a separator only
                        // when stickRoot doesn't already end with one, so
                        // this stays correct on whichever of the two shapes
                        // stickRoot happens to be. The join itself lives in
                        // trackFilePathOnStick(), which deleted rows and
                        // OneLibraryReader::readAll() share.
                        // No stat for the size here: that is a file per
                        // track, and a stage of its own (fillFileSizes).
                        track.filePath = trackFilePathOnStick(stickRoot, trackFilePath);
                    }
                    if (filenameUnread) {
                        track.filename = pathToUtf8(pathFromUtf8(track.filePath).filename());
                    }
                    auto artworkIt = artworkPathById.find(rowTrack->artwork_id());
                    if (artworkIt != artworkPathById.end() && !artworkIt->second.empty()) {
                        // The track's own join: artwork is compared by
                        // string too, and a join of its own kept a "." or a
                        // doubled separator filePath lost (#88).
                        track.artworkPath = trackFilePathOnStick(stickRoot, artworkIt->second);
                    } else if (artworkIt == artworkPathById.end() && rowTrack->artwork_id() != 0) {
                        // Names an artwork row that is not there: a damaged
                        // one, skipped above (#508). No cover is not "none".
                        track.artworkUnread = true;
                    }
                    track.durationSeconds = rowTrack->duration();
                    track.catalogFileBytes = rowTrack->file_size();
                    track.bpm = rowTrack->tempo() / 100.0;
                    track.bitrate = static_cast<int>(rowTrack->bitrate());
                    auto keyIt = keyNameById.find(rowTrack->key_id());
                    if (keyIt != keyNameById.end()) {
                        track.key = keyIt->second;
                    } else if (rowTrack->key_id() != 0) {
                        track.namesUnread = true;
                        track.keyUnread = true;
                    }
                    track.playCount = rowTrack->play_count();
                    if (rowTrack->rating() > 0) {
                        track.rating = rowTrack->rating();
                    }
                    track.comment = textOf([&] { return rowTrack->comment(); }, "comment", track.commentUnread);
                    auto playlistsIt = playlistsByTrackId.find(rowTrack->id());
                    if (playlistsIt != playlistsByTrackId.end()) {
                        track.playlists = playlistsIt->second;
                    }

                    // The analysis files are read by readAnalysis(), not
                    // here: one folder per track, fifty times this pass.
                    // One that does not read leaves the cues unread, not
                    // none.
                    std::string analyzePath =
                        textOf([&] { return rowTrack->analyze_path(); }, "analysis path", track.cuesDamaged);
                    if (!analyzePath.empty()) {
                        track.analysisFile = analyzePath;
                        m_analyzePathBySourceId[track.sourceId] = std::move(analyzePath);
                    }
                    tracks.push_back(std::move(track));

                    progress.tick(++processed);
                    m_cancel.throwIfCancelled();
                }
            }
        });
    }

    progress.finish();
    if (m_damage.any() && !m_tolerateDamage) {
        throw domain::CatalogDamaged(m_damage);
    }

    // My Tags are in a file of their own (#369), by the ids read here. What is
    // wrong with that file costs the tags alone.
    std::unordered_set<uint32_t> trackIds;
    for (const auto &track : tracks) {
        trackIds.insert(static_cast<uint32_t>(std::stoul(track.sourceId)));
    }
    const domain::MyTagCatalog myTags =
        readExportExtTags(m_pioneerRoot, [&trackIds](std::uint32_t id) { return trackIds.count(id) > 0; });
    for (const std::string &note : myTags.notes()) {
        std::cerr << "warning: exportExt.pdb: " << note << "\n";
    }
    for (auto &track : tracks) {
        track.myTags = myTags.of(static_cast<uint32_t>(std::stoul(track.sourceId)));
    }
    return tracks;
}

std::unordered_map<std::string, std::string> KaitaiRekordboxReader::analyzePathsFromPdb() const
{
    std::unordered_map<std::string, std::string> result;

    const std::filesystem::path pdbPath = pathFromUtf8(m_pioneerRoot) / "rekordbox" / "export.pdb";
    std::ifstream ifs(pdbPath, std::ifstream::binary);
    if (!ifs.is_open()) {
        throw std::runtime_error("could not open " + pathToUtf8(pdbPath));
    }
    kaitai::kstream ks(&ifs);
    Pdb pdb(false, &ks);

    for (const auto &table : *pdb.tables()) {
        if (table->type() != Pdb::PAGE_TYPE_TRACKS) {
            continue;
        }
        forEachDataPage(*table, [&](Pdb::page_t *page) {
            for (const auto &group : *page->row_groups()) {
                for (const auto &row : *group->rows()) {
                    if (!row->present()) {
                        continue;
                    }
                    // A damaged entry has no path to give (#508): the
                    // catalog pass left it out or marked its cues unread.
                    try {
                        auto *rowTrack = dynamic_cast<Pdb::track_row_t *>(row->body());
                        if (!rowTrack) {
                            continue;
                        }
                        std::string analyzePath = sqlText(rowTrack->analyze_path());
                        if (!analyzePath.empty()) {
                            result[std::to_string(rowTrack->id())] = std::move(analyzePath);
                        }
                    } catch (const std::exception &) {
                        continue;
                    }
                }
            }
        });
    }
    return result;
}

void KaitaiRekordboxReader::readAnalysis(std::vector<domain::Track> &tracks, application::ProgressReporter &progress,
                                         const std::string &label)
{
    // A reader that has not read the catalog itself (the cache may hand
    // the second stage to a fresh one) asks export.pdb for the paths. The
    // same file the tracks came from: a row that is not in it has no
    // analysis files to read.
    if (m_analyzePathBySourceId.empty()) {
        m_analyzePathBySourceId = analyzePathsFromPdb();
    }

    progress.start(label, tracks.size());
    size_t processed = 0;
    for (auto &track : tracks) {
        auto pathIt = track.format == "rekordbox" ? m_analyzePathBySourceId.find(track.sourceId)
                                                  : m_analyzePathBySourceId.end();
        if (pathIt != m_analyzePathBySourceId.end()) {
            const std::string &analyzePath = pathIt->second;
            track.analysisFile = analyzePath;
            // One track's analysis file that does not parse is that
            // track's problem: its cues are not read and the warning
            // names it. It used to abort the read of every other track in
            // the library.
            try {
                if (auto cues = readAnalysisFileCues(*m_anlzSource, analyzePath, &track.cueLists, &track.cuesDamaged,
                                                     &track.datCues)) {
                    track.cues = std::move(*cues);
                    if (track.datCues) {
                        track.datCuesFile = analyzePath;
                    }
                } else if (!track.cuesDamaged) {
                    // Damaged is not missing: an analysis file that is
                    // there but unreadable is not "nothing analysed it".
                    track.cueFileMissing = true;
                }
            } catch (const AnalysisFileUnreadable &e) {
                track.cues.clear();
                std::cerr << "warning: rekordbox track id=" << track.sourceId << ": analysis file "
                          << anlzRelativePath(analyzePath, /*wantExt=*/true)
                          << " unreadable, its cues were not read: " << e.what() << "\n";
            }
            // The track's own edit time: rekordbox keeps a track's cues in
            // its ANLZ .EXT file, so that file's mtime moves when this
            // track's cues change and for no other track. Sync resolves a
            // hot cue conflict with it instead of export.pdb's mtime, which
            // moves for the whole library at once.
            //
            // Left at 0 (unknown) when the bytes did not come from a file
            // on disk -- a browsed backup reads them out of an archive,
            // where there is no mtime to take -- and Sync then falls back
            // to the catalog dates for this track.
            if (auto modified = analysisFileModifiedAt(m_pioneerRoot, analyzePath)) {
                track.metadataModifiedAt = *modified;
            }
        }
        progress.tick(++processed);
        m_cancel.throwIfCancelled();
    }
    progress.finish();
}

namespace
{

// A playlist read alone (#508): an entry that does not parse is said as
// the catalog read says it, with what to do, the parser's words on stderr.
// A failure of the file itself stays what it is.
template<typename Read>
auto playlistsOrDamaged(Read &&read) -> decltype(read())
{
    try {
        return read();
    } catch (const std::ios_base::failure &) {
        throw;
    } catch (const domain::CatalogDamaged &) {
        throw;
    } catch (const std::exception &e) {
        std::cerr << "warning: export.pdb playlists are damaged and were not read: " << e.what() << "\n";
        domain::CatalogDamage damage;
        damage.playlistsUnread = e.what();
        throw domain::CatalogDamaged(std::move(damage));
    }
}

}  // namespace

std::vector<domain::PlaylistInfo> rekordboxPlaylistTree(const std::string &pioneerRoot)
{
    const std::filesystem::path pdbPath = pathFromUtf8(pioneerRoot) / "rekordbox" / "export.pdb";
    std::ifstream ifs(pdbPath, std::ifstream::binary);
    if (!ifs.is_open()) {
        throw std::runtime_error("could not open " + pathToUtf8(pdbPath));
    }
    return playlistsOrDamaged([&] {
        kaitai::kstream ks(&ifs);
        Pdb pdb(false, &ks);
        std::unordered_map<uint32_t, PlaylistTreeInfo> tree;
        for (const auto &table : *pdb.tables()) {
            if (table->type() != Pdb::PAGE_TYPE_PLAYLIST_TREE) {
                continue;
            }
            forEachDataPage(*table, [&](Pdb::page_t *page) {
                for (const auto &group : *page->row_groups()) {
                    for (const auto &row : *group->rows()) {
                        if (!row->present()) {
                            continue;
                        }
                        if (auto *p = dynamic_cast<Pdb::playlist_tree_row_t *>(row->body())) {
                            tree[p->id()] = PlaylistTreeInfo{sqlText(p->name()), p->parent_id(), p->raw_is_folder() != 0, p->sort_order()};
                        }
                    }
                }
            });
        }
        std::vector<domain::PlaylistInfo> out;
        out.reserve(tree.size());
        for (const auto &[id, info] : tree) {
            out.push_back(domain::PlaylistInfo{playlistPath(id, tree), info.isFolder, id, info.parentId, info.name,
                                               info.sortOrder, playlistTitles(id, tree)});
        }
        std::sort(out.begin(), out.end(), [](const auto &a, const auto &b) { return a.id < b.id; });
        return out;
    });
}

std::map<std::string, uint32_t> rekordboxPlaylistIdsByPath(const std::string &pioneerRoot)
{
    std::map<std::string, uint32_t> ids;
    for (const auto &playlist : rekordboxPlaylistTree(pioneerRoot)) {
        if (!playlist.folder) {
            ids.emplace(playlist.path, playlist.id);
        }
    }
    return ids;
}

std::unordered_map<uint32_t, std::vector<domain::PlaylistMembership>> rekordboxPlaylistMemberships(
    const std::string &pioneerRoot)
{
    const std::filesystem::path pdbPath = pathFromUtf8(pioneerRoot) / "rekordbox" / "export.pdb";
    std::ifstream ifs(pdbPath, std::ifstream::binary);
    if (!ifs.is_open()) {
        throw std::runtime_error("could not open " + pathToUtf8(pdbPath));
    }
    return playlistsOrDamaged([&] {
        kaitai::kstream ks(&ifs);
        Pdb pdb(false, &ks);
        return playlistMembershipsOf(pdb);
    });
}

}  // namespace seabass::infrastructure::rekordbox
