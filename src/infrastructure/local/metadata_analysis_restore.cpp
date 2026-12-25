// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "application/path_key.hpp"
#include "infrastructure/rekordbox/rekordbox_cue_writer.hpp"
#include "infrastructure/local/metadata_analysis_restore.hpp"

#include <algorithm>
#include <cctype>
#include <exception>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <system_error>
#include <utility>

#include "infrastructure/database_read_copy.hpp"
#include "infrastructure/engine/engine_library_layout.hpp"
#include "infrastructure/engine/libdjinterop_engine_cue_writer.hpp"
#include "infrastructure/engine/engine_track_rows.hpp"
#include "infrastructure/hashing/sha256.hpp"
#include "infrastructure/local/analysis_backup.hpp"
#include "infrastructure/local/metadata_store.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/anlz_byte_source.hpp"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"
#include "infrastructure/rekordbox/rekordbox_waveform_reader.hpp"
#include "infrastructure/whole_file.hpp"

namespace seabass::infrastructure::local
{

namespace fs = std::filesystem;
using Offer = domain::RestoreAnalysisOffer;
using Kind = Offer::Kind;

namespace
{

// How one library's analysis on the stick stands to the backup's.
struct Standing
{
    Kind kind = Kind::Nothing;
    std::string refusal;
};

Standing refused(std::string why)
{
    return {Kind::Refused, std::move(why)};
}

const MetadataStore::NewestAnalysis::Part *partNamed(const MetadataStore::NewestAnalysis &facts, const std::string &name)
{
    const auto at = std::find_if(facts.parts.begin(), facts.parts.end(), [&](const auto &part) { return part.name == name; });
    return at == facts.parts.end() ? nullptr : &*at;
}

std::string analysisOfDat(const std::string &bytes)
{
    BackedUpAnalysis dat;
    dat.anlzFiles["DAT"] = bytes;
    return MetadataStore::analysisShaOf(dat);
}

// One of 0 bytes, as a pulled stick leaves it, is no file.
bool onStick(const fs::path &stickRoot, const std::string &analyzePath, const char *extension)
{
    const fs::path path = anlzSetFile(stickRoot / "PIONEER", analyzePath, extension);
    std::error_code ec;
    return !analyzePath.empty() && fs::is_regular_file(path, ec) && fs::file_size(path, ec) > 0;
}

constexpr const char *BackupDamaged = "the backup of it is damaged";

// Read for the offer, and not whole: said with the reason and what to do.
Standing notReadWhole(const char *extension, const std::string &why)
{
    return refused(std::string("its .") + extension + " analysis file on the stick cannot be read (" + why
                   + "). Unplug the stick, plug it in again and try once more. If it stays, check the stick for errors");
}

Standing anlzStanding(const MetadataStore &store, const MetadataStore::NewestAnalysis &facts, const fs::path &pioneer,
                      const std::string &analyzePath)
{
    const auto *kept = partNamed(facts, "DAT");
    if (!kept) {
        return refused(BackupDamaged);
    }
    const auto there = [&](const char *extension) {
        const fs::path path = anlzSetFile(pioneer, analyzePath, extension);
        std::error_code ec;
        return fs::exists(path, ec) && (!fs::is_regular_file(path, ec) || fs::file_size(path, ec) > 0);
    };
    Standing standing;
    std::optional<std::string> datNow;
    if (!there("DAT")) {
        standing.kind = Kind::FillsAGap;
    } else {
        // Part of it would pass for another grid, to be replaced (#296).
        std::string why;
        datNow = readWholeFile(anlzSetFile(pioneer, analyzePath, "DAT"), &why);
        if (!datNow) {
            return notReadWhole("DAT", why);
        }
        if (hashing::toHex(hashing::Sha256::of(*datNow)) != kept->sha) {
            std::string error;
            const auto before = store.analysisPart(kept->sha, &error);
            if (!before) {
                return refused(BackupDamaged);
            }
            if (analysisOfDat(*datNow) != analysisOfDat(*before)) {
                standing.kind = Kind::Replaces;
            }
        }
    }
    for (const char *extension : {"EXT", "2EX"}) {
        if (partNamed(facts, extension) && !there(extension) && standing.kind == Kind::Nothing) {
            standing.kind = Kind::FillsAGap;
        }
    }
    if (standing.kind == Kind::Nothing) {
        return standing;
    }
    // Never two analyses mixed (RefuseWhereBackupLacksAPart).
    for (const char *extension : {"EXT", "2EX"}) {
        const bool leftOut = std::find(facts.partsNotKept.begin(), facts.partsNotKept.end(), extension)
                             != facts.partsNotKept.end();
        if (RefuseWhereBackupLacksAPart && !partNamed(facts, extension) && !leftOut && there(extension)) {
            return refused("the stick has a waveform file for it that the backup has not");
        }
    }
    if (RefuseTwoGridsInOneSet && !partNamed(facts, "EXT") && there("EXT")) {
        std::string error;
        const auto dat = store.analysisPart(kept->sha, &error);
        if (!dat) {
            return refused(BackupDamaged);
        }
        std::string why;
        const auto ext = readWholeFile(anlzSetFile(pioneer, analyzePath, "EXT"), &why);
        if (!ext) {
            return notReadWhole("EXT", why);
        }
        if (leavesTwoGrids(*dat, *ext, datNow)) {
            return refused(TwoGridsRefusal);
        }
    }
    return standing;
}

Standing engineStanding(MetadataStore &store, const MetadataStore::AnalysisRecord &record,
                        engine::EngineAnalysisRowAccess &rows, const fs::path &engineDir,
                        const std::vector<std::int64_t> &ids)
{
    Standing standing;
    std::optional<BackedUpAnalysis> kept;
    for (const std::int64_t id : ids) {
        std::string error;
        const std::string stamp = engineAnalysisStamp(rows, engineDir, id, &error);
        if (!error.empty()) {
            return refused("its Engine row cannot be read");
        }
        if (!stamp.empty() && stamp == record.facts.sourceStamp && !record.completed) {
            continue;
        }
        if (!kept) {
            const auto lookup = store.analysisRecord(record.id, record.contentSha);
            if (lookup.status != MetadataStore::AnalysisLookup::Status::Found || !lookup.analysis.engineColumns) {
                return refused(BackupDamaged);
            }
            kept = lookup.analysis;
        }
        if (stamp.empty()) {
            if (standing.kind == Kind::Nothing) {
                standing.kind = Kind::FillsAGap;
            }
            continue;
        }
        const auto now = readEngineAnalysisForBackup(rows, engineDir, id, 0, &error);
        if (!now || !now->engineColumns) {
            return refused("its Engine row cannot be read");
        }
        // The mark is not compared: the beats go back as kept, and the
        // restore takes the mark off the row.
        auto there = *now;
        auto backup = *kept;
        there.engineOnRekordboxTimeline = backup.engineOnRekordboxTimeline = false;
        if (MetadataStore::analysisShaOf(there) == MetadataStore::analysisShaOf(backup)) {
            if (kept->engineColumns->overviewFile && !now->engineColumns->overviewFile
                && standing.kind == Kind::Nothing) {
                standing.kind = Kind::FillsAGap;
            }
            continue;
        }
        if (RefuseWhereBackupLacksAPart && now->engineColumns->overviewFile && !kept->engineColumns->overviewFile) {
            return refused("the stick has a waveform file for it that the backup has not");
        }
        standing.kind = Kind::Replaces;
    }
    return standing;
}

// ".DAT" and ".dat" alike.
bool sameExtension(const std::string &a, const std::string &b)
{
    return a.size() == b.size() && std::equal(a.begin(), a.end(), b.begin(), [](char x, char y) {
               return std::toupper(static_cast<unsigned char>(x)) == std::toupper(static_cast<unsigned char>(y));
           });
}

// One .DAT's bytes, as a source: what a grid is read from.
class DatBytes : public rekordbox::AnlzByteSource
{
public:
    explicit DatBytes(const std::string &bytes) : m_bytes(bytes) {}
    std::optional<std::string> read(const std::string &relativePath, bool *damaged) override
    {
        if (damaged != nullptr) {
            *damaged = false;
        }
        const bool dat = relativePath.size() >= 4
                         && sameExtension(relativePath.substr(relativePath.size() - 4), ".DAT");
        return dat ? std::optional<std::string>(m_bytes) : std::nullopt;
    }

private:
    const std::string &m_bytes;
};

// The beats of a .DAT's grid, in ms; nullopt where it has a grid that does
// not read as one (an empty list: no grid).
std::optional<std::vector<double>> datBeatsMs(const std::string &bytes, const std::string &analyzePath)
{
    if (bytes.empty()) {
        return std::vector<double>{};
    }
    DatBytes source(bytes);
    std::vector<double> ms;
    for (const domain::Beat &beat : rekordbox::readTrackAnalysis(source, analyzePath).beats) {
        ms.push_back(beat.timeMs);
    }
    if (ms.size() < 2 && anlzGridTempo(bytes)) {
        return std::nullopt;
    }
    return ms;
}

}  // namespace

application::RestoredGridFinding anlzSetGridOverCues(const fs::path &pioneerRoot, const std::string &analyzePath,
                                                     const std::optional<std::string> &now, const std::string &putBack,
                                                     const std::optional<std::vector<domain::CuePoint>> &cuesAfter,
                                                     const std::vector<domain::CuePoint> &gridsOwn)
{
    using application::GridOverCues;
    try {
        const auto today = datBeatsMs(now.value_or(std::string()), analyzePath);
        const auto restored = datBeatsMs(putBack, analyzePath);
        if (!today || !restored) {
            return {GridOverCues::CannotTell, 0};
        }
        if (today->size() < 2) {
            return {};  // no grid today: no cue point was set against one
        }
        std::vector<domain::CuePoint> cues;
        if (cuesAfter) {
            cues = *cuesAfter;
        } else {
            rekordbox::FilesystemAnlzSource source(pathToUtf8(pioneerRoot));
            bool damaged = false;
            const auto read = rekordbox::readAnalysisFileCues(source, analyzePath, nullptr, &damaged);
            if (damaged) {
                return {GridOverCues::CannotTell, 0};
            }
            cues = read ? *read : rekordbox::readDatCues(source, analyzePath);
        }
        return application::restoredGridFinding(cues, gridsOwn, *today, *restored);
    } catch (const std::exception &) {
        return {GridOverCues::CannotTell, 0};
    }
}


std::set<std::string> rowsWithoutCueFile(const domain::Track &track, const fs::path &stickRoot)
{
    std::set<std::string> rows;
    // The files are opened only where the cues could not be read: a stat
    // tells the rest.
    const auto usable = [&stickRoot](const domain::CatalogRowRef &row) {
        return !row.cuesDamaged || rekordbox::canWriteCueFiles(pathToUtf8(stickRoot / "PIONEER"), row.analysisFile);
    };
    for (const domain::CatalogRowRef &row : track.catalogRows) {
        if ((row.format == AnalysisLibraryRekordbox || row.format == AnalysisLibraryOneLibrary)
            && !(onStick(stickRoot, row.analysisFile, "EXT") && usable(row))) {
            rows.insert(domain::MetadataRestoreProposal::rowKey(row));
        }
    }
    return rows;
}

AnalysisRestorePlanner::AnalysisRestorePlanner(MetadataStore &store, const std::vector<domain::Track> &stickTracks,
                                               fs::path stickRoot, MetadataStore::AnalysisFrom from,
                                               application::CancellationToken stop)
    : m_store(store), m_stickRoot(std::move(stickRoot)), m_from(std::move(from))
{
    for (const domain::Track &track : stickTracks) {
        if (!track.filePath.empty()) {
            m_present[MetadataStore::stickFileOf(track.filePath, m_stickRoot)].push_back(track.filePath);
        }
    }
    std::error_code ec;
    const fs::path database = engine::engineMainDatabasePath(m_stickRoot);
    if (fs::exists(database, ec)) {
        // One read copy of Engine's library (#467), for the rows compared
        // with the backup and for the grids measured under their cue
        // points (#453): both from the same state of it.
        try {
            m_engineRead = std::make_unique<StickDatabaseRead>(
                StickDatabaseRead::engine(pathToUtf8(engine::engineLibraryPath(m_stickRoot)),
                                          StickDatabaseRead::IfNoCopy::Make, ReadFor::Reading, stop));
            m_engineRows = std::make_unique<engine::EngineAnalysisRowAccess>(*m_engineRead);
        } catch (const application::OperationCancelled &) {
            throw;
        } catch (const std::exception &) {
            // Engine's library cannot be read: the catalog read says so on
            // the page, and the other libraries are compared all the same.
            m_engineRows.reset();
            m_engineRead.reset();
        }
    }
}

AnalysisRestorePlanner::~AnalysisRestorePlanner() = default;

bool AnalysisRestorePlanner::sharesItsHistory(const std::string &file, const std::string &stickFile,
                                              std::uint64_t audioBytes) const
{
    const auto files = m_present.find(stickFile);
    return files != m_present.end() && std::any_of(files->second.begin(), files->second.end(), [&](const std::string &other) {
               std::error_code ec;
               return other != file && fs::file_size(pathFromUtf8(other), ec) == audioBytes && !ec;
           });
}

engine::LibdjinteropEngineCueWriter *AnalysisRestorePlanner::engineMeter()
{
    if (!m_engineMeterTried && m_engineRead) {
        m_engineMeterTried = true;
        try {
            const std::string engineDir = pathToUtf8(engine::engineLibraryPath(m_stickRoot));
            m_engineMeter = std::make_unique<engine::LibdjinteropEngineCueWriter>(m_engineRead->rootUtf8());
            m_engineMeter->setAudioRoot(engineDir);
            m_engineMeter->setOverviewFileRoot(engineDir);
        } catch (const application::OperationCancelled &) {
            throw;
        } catch (const std::exception &) {
            // Cannot be told: such a track's grid is not offered unasked.
            m_engineMeter.reset();
        }
    }
    return m_engineMeter.get();
}

Offer AnalysisRestorePlanner::offerFor(const domain::Track &track, std::int64_t storedRowId,
                                       const CuesAfterRestore *cuesAfter)
{
    Offer offer;
    if (track.filePath.empty() || storedRowId == 0) {
        return offer;
    }
    const std::string relative =
        pathToGenericUtf8(pathFromUtf8(track.filePath).lexically_normal().lexically_relative(m_stickRoot.lexically_normal()));
    if (relative.empty() || relative == "." || relative.rfind("..", 0) == 0) {
        return offer;
    }
    offer.stickPath = "/" + relative;
    const std::string stickFile = MetadataStore::stickFileOf(track.filePath, m_stickRoot);
    std::error_code ec;
    const auto size = fs::file_size(pathFromUtf8(track.filePath), ec);
    const std::uint64_t audioBytes = ec ? 0 : static_cast<std::uint64_t>(size);
    const auto present = [this](const std::string &key) { return m_present.count(key) != 0; };
    // What each library of the track has to offer.
    struct Found
    {
        std::string library;
        std::string analyzePath;
        std::vector<std::int64_t> engineIds;
        MetadataStore::AnalysisRecord record;
        Standing standing;
    };
    std::vector<Found> found;
    for (const char *library : {AnalysisLibraryRekordbox, AnalysisLibraryOneLibrary, AnalysisLibraryEngine}) {
        const bool isEngine = library == std::string(AnalysisLibraryEngine);
        bool listed = false;
        Found one;
        one.library = library;
        for (const domain::CatalogRowRef &row : track.catalogRows) {
            if (row.format != library) {
                continue;
            }
            listed = true;
            if (isEngine) {
                try {
                    one.engineIds.push_back(std::stoll(row.sourceId));
                } catch (const std::exception &) {
                }
            } else if (one.analyzePath.empty()) {
                one.analyzePath = row.analysisFile;
            }
        }
        if (!listed || (isEngine && (!m_engineRows || one.engineIds.empty()))) {
            continue;
        }
        one.record = m_store.analysisRecordFor(storedRowId, library, stickFile, audioBytes, present, m_from);
        using Status = MetadataStore::AnalysisLookup::Status;
        if (one.record.status == Status::None || one.record.status == Status::Unavailable) {
            continue;
        }
        const fs::path engineDir = engine::engineLibraryPath(m_stickRoot);
        try {
            if (one.record.status == Status::Ambiguous) {
                // Nothing to compare with: it counts only where the track
                // has no analysis of its own.
                bool lost = false;
                if (isEngine) {
                    for (const std::int64_t id : one.engineIds) {
                        std::string error;
                        lost = lost || engineAnalysisStamp(*m_engineRows, engineDir, id, &error).empty();
                    }
                } else {
                    lost = !onStick(m_stickRoot, one.analyzePath, "DAT") || !onStick(m_stickRoot, one.analyzePath, "EXT");
                }
                if (lost) {
                    one.standing = refused("the backup has another copy of it, and cannot tell whose beat grid this is");
                }
            } else if (isEngine) {
                one.standing = engineStanding(m_store, one.record, *m_engineRows, engineDir, one.engineIds);
            } else if (one.analyzePath.empty()) {
                one.standing = refused("rekordbox's library names no analysis files for it");
            } else {
                one.standing = anlzStanding(m_store, one.record.facts, m_stickRoot / "PIONEER", one.analyzePath);
            }
        } catch (const std::exception &) {
            one.standing = refused("its analysis on the stick cannot be read");
        }
        const bool offers = one.standing.kind == Kind::FillsAGap || one.standing.kind == Kind::Replaces;
        if (offers && audioBytes == 0) {
            one.standing = refused("its audio file is not on the stick");
        } else if (offers && !RestoreOntoAnotherAudioSize && one.record.facts.audioBytes != audioBytes) {
            one.standing = refused(one.record.facts.audioBytes == 0
                                       ? "the backup does not know the size of the audio file it was made for"
                                       : "its audio file has another size than when it was backed up");
        } else if (offers && sharesItsHistory(track.filePath, stickFile, audioBytes)) {
            one.standing = refused("the stick has two files of this name and size, and the backup cannot tell whose "
                                   "beat grid this is");
        } else if (offers && !m_store.partsOnDisk(one.record.facts)) {
            one.standing = refused(BackupDamaged);
        }
        found.push_back(std::move(one));
    }

    // rekordbox's two libraries name one set of files: one backup of it, or
    // none.
    if (found.size() > 1 && found[0].library == AnalysisLibraryRekordbox && found[1].library == AnalysisLibraryOneLibrary
        && application::normalizedPathKey(found[0].analyzePath) == application::normalizedPathKey(found[1].analyzePath)) {
        Standing &a = found[0].standing;
        Standing &b = found[1].standing;
        const auto partsOf = [](const Found &one) {
            std::map<std::string, std::string> parts;
            for (const auto &part : one.record.facts.parts) {
                parts[part.name] = part.sha;
            }
            return parts;
        };
        if (a.kind == Kind::Refused || b.kind == Kind::Refused) {
            (a.kind == Kind::Refused ? b : a) = a.kind == Kind::Refused ? a : b;
        } else if ((a.kind != Kind::Nothing || b.kind != Kind::Nothing) && partsOf(found[0]) != partsOf(found[1])) {
            // As one of them has it, and neither misses a file: a healthy
            // track, whatever an older backup of the other says.
            const bool healthy = (a.kind == Kind::Nothing || b.kind == Kind::Nothing)
                                 && a.kind != Kind::FillsAGap && b.kind != Kind::FillsAGap
                                 && onStick(m_stickRoot, found[0].analyzePath, "DAT")
                                 && onStick(m_stickRoot, found[0].analyzePath, "EXT");
            a = b = healthy ? Standing{} : refused("the backups of it from rekordbox's two libraries differ");
        }
    }

    for (const Found &one : found) {
        if (one.standing.kind == Kind::Nothing) {
            continue;
        }
        if (one.standing.kind == Kind::Refused) {
            offer.leftOut.emplace_back(one.library, one.standing.refusal);
            continue;
        }
        const bool isEngine = one.library == AnalysisLibraryEngine;
        if (offer.kind != Kind::Replaces) {
            offer.kind = one.standing.kind;
        }
        offer.seabassGrid = offer.seabassGrid || one.record.facts.seabassGrid == true;
        if (one.record.stick != m_from.stick) {
            offer.otherStick = one.record.stickLabel.empty() ? "another stick" : one.record.stickLabel;
        }
        const bool cueFile = !isEngine && partNamed(one.record.facts, "EXT");
        offer.withoutDetailedWaveforms = offer.withoutDetailedWaveforms
                                         || (!isEngine && !cueFile && !onStick(m_stickRoot, one.analyzePath, "EXT"));
        offer.parts.push_back({one.library, one.record.id, one.record.contentSha, one.analyzePath, cueFile});
        if (isEngine) {
            offer.engineRows = one.engineIds;
        }
    }
    // Each set and Engine row whose grid goes back, under the cue points
    // set on the grid the stick has (#453): said before anything is
    // ticked, against the cue points as they are and against those the
    // same save leaves where the cues are restored too. The save asks again.
    using application::GridOverCues;
    using OverCues = domain::RestoreAnalysisOffer::OverCues;
    application::RestoredGridFinding today;
    application::RestoredGridFinding withCues;
    const auto add = &application::addFinding;
    std::set<std::string> setsAsked;
    for (const Found &one : found) {
        if (one.standing.kind != Kind::Replaces) {
            continue;
        }
        if (one.library == AnalysisLibraryEngine) {
            application::RestoredGridFinding cannotTell{GridOverCues::CannotTell, 0};
            const auto lookup = m_store.analysisRecord(one.record.id, one.record.contentSha);
            auto *meter = engineMeter();
            if (lookup.status != MetadataStore::AnalysisLookup::Status::Found || !lookup.analysis.engineColumns || !meter) {
                add(today, cannotTell);
                add(withCues, cannotTell);
                continue;
            }
            for (const std::int64_t id : one.engineIds) {
                const std::string row = std::to_string(id);
                add(today, meter->keptGridOverCues(row, *lookup.analysis.engineColumns,
                                                   application::CuesToMeasure::rowsNow(), {}));
                const std::vector<domain::CuePoint> *rowAfter = nullptr;
                if (cuesAfter) {
                    if (const auto it = cuesAfter->engine.find(id); it != cuesAfter->engine.end()) {
                        rowAfter = &it->second;
                    }
                }
                add(withCues, meter->keptGridOverCues(row, *lookup.analysis.engineColumns,
                                                      rowAfter ? application::CuesToMeasure::these(*rowAfter)
                                                               : application::CuesToMeasure::rowsNow(),
                                                      cuesAfter ? cuesAfter->gridsOwn : std::vector<domain::CuePoint>{}));
            }
            continue;
        }
        if (!setsAsked.insert(application::normalizedPathKey(one.analyzePath)).second) {
            continue;
        }
        application::RestoredGridFinding now{GridOverCues::CannotTell, 0};
        application::RestoredGridFinding after{GridOverCues::CannotTell, 0};
        if (const auto *dat = partNamed(one.record.facts, "DAT")) {
            std::string error;
            const auto putBack = m_store.analysisPart(dat->sha, &error);
            bool opened = false;
            const auto there = readWholeFile(anlzSetFile(m_stickRoot / "PIONEER", one.analyzePath, "DAT"), nullptr, &opened);
            // A .DAT that is not there has no grid; one there that does not
            // read whole cannot be told.
            if (putBack && (there || !opened)) {
                now = anlzSetGridOverCues(m_stickRoot / "PIONEER", one.analyzePath, there, *putBack, std::nullopt, {});
                after = cuesAfter && cuesAfter->rekordbox
                            ? anlzSetGridOverCues(m_stickRoot / "PIONEER", one.analyzePath, there, *putBack,
                                                  cuesAfter->rekordbox, cuesAfter->gridsOwn)
                            : now;
            }
        }
        add(today, now);
        add(withCues, after);
    }
    const auto overOf = [](const application::RestoredGridFinding &f) {
        return f.over == GridOverCues::OffTheBeat ? OverCues::OffTheBeat
               : f.over == GridOverCues::CannotTell ? OverCues::CannotTell
                                                    : OverCues::GoesIn;
    };
    offer.gridOverCues = overOf(today);
    offer.cuesOffBeat = today.over == GridOverCues::OffTheBeat ? today.cuesOffBeat : 0;
    offer.gridOverCuesWithCues = overOf(withCues);
    offer.cuesOffBeatWithCues = withCues.over == GridOverCues::OffTheBeat ? withCues.cuesOffBeat : 0;
    if (offer.parts.empty() && !offer.leftOut.empty()) {
        offer.kind = Kind::Refused;
        offer.refusal = offer.leftOut.front().second;
        offer.leftOut.clear();
    }
    return offer;
}

}  // namespace seabass::infrastructure::local
