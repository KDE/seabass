// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/edit/analysis_restore_prepare.hpp"

#include <algorithm>
#include <atomic>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <optional>

#include "domain/playlist_choice.hpp"
#include "application/path_key.hpp"
#include "application/ports/progress_reporter.hpp"
#include "application/use_cases/plan_engine_update.hpp"
#include "domain/cue_tolerance.hpp"
#include "gui/edit/changes/change_helpers.hpp"
#include "gui/edit/changes/kept_analysis_save.hpp"
#include "gui/qt_path.hpp"
#include "gui/stick_catalogs.hpp"
#include "infrastructure/audio/mp3_lead_in_reader.hpp"
#include "infrastructure/audio/playback_timeline.hpp"
#include "infrastructure/database_read_copy.hpp"
#include "infrastructure/engine/libdjinterop_engine_cue_writer.hpp"
#include "infrastructure/local/analysis_backup.hpp"
#include "infrastructure/local/analysis_ledger_file.hpp"
#include "infrastructure/local/kept_engine_analysis_file.hpp"
#include "infrastructure/local/kept_rekordbox_analysis_file.hpp"
#include "infrastructure/local/metadata_analysis_restore.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/anlz_analysis_merge.hpp"
#include "infrastructure/rekordbox/anlz_file.hpp"
#include "infrastructure/whole_file.hpp"

namespace seabass::gui
{

namespace
{

namespace fs = std::filesystem;

struct PlaylistFile
{
    std::string filePath;
    std::string title;
    std::string artist;
    std::vector<std::string> engineIds;
    std::optional<std::vector<domain::CuePoint>> cues;
    double bpm = 0.0;
    // The cue points of each of its rows in DeviceLibrary and OneLibrary,
    // and the analysis files those rows name (at full detail only).
    std::vector<std::vector<domain::CuePoint>> deviceLibraryCues;
    std::vector<std::vector<domain::CuePoint>> oneLibraryCues;
    std::vector<std::string> analysisFiles;
    // The same files with the name the row has for the audio file.
    struct NamedAnalysis
    {
        bool deviceLibrary = false;
        std::string filePath;
        std::string analysisFile;
    };
    std::vector<NamedAnalysis> namedAnalyses;
    // The libraries that have a row that may be this file's or another's of
    // almost the same name, and no row that is surely this file's (#479).
    std::set<std::string> notTold;
};

struct StickPlaylist
{
    std::string refusal;
    fs::path root;
    QString pioneerRoot;
    QString enginePath;
    std::vector<PlaylistFile> files;
    // Listed too, but of almost the same name as one of `files`, which
    // took its place (#479).
    std::vector<std::string> twins;
    // At full detail: every row of export.pdb and exportLibrary.db that
    // names an analysis file (gui::rowsByAnalysisFile()), made once per
    // read.
    RowsByAnalysisFile rowsByAnalysisFile;
};

std::atomic<int> &catalogReads()
{
    static std::atomic<int> reads{0};
    return reads;
}

// Every catalog of the stick, at full detail for a restore (its cues) or
// at the first stage for a count (the rows and their playlists).
StickCatalogRead readCatalogs(const std::string &libraryPath, bool full, const application::CancellationToken &cancel)
{
    ++catalogReads();
    application::NullProgressReporter quiet;
    return full ? readAllStickCatalogs(libraryPath, quiet, cancel) : readAllStickCatalogTracks(libraryPath, cancel);
}

std::string libraryPathOf(const AnalysisRestoreRequest &request)
{
    return request.rekordboxPath.isEmpty() ? request.enginePath.toStdString() : request.rekordboxPath.toStdString();
}

StickPlaylist readPlaylist(const AnalysisRestoreRequest &request, bool full, const application::CancellationToken &cancel)
{
    StickPlaylist out;
    const std::string libraryPath = libraryPathOf(request);
    if (libraryPath.empty()) {
        out.refusal = "There is no stick to restore tracks on.";
        return out;
    }
    const StickCatalogRead read = readCatalogs(libraryPath, full, cancel);
    if (!read.failed.empty()) {
        std::string names;
        for (const std::string &name : read.failed) {
            names += (names.empty() ? "" : ", ") + name;
        }
        out.refusal = "This stick has a library that could not be read (" + names
                      + "). A track's analysis belongs in every library of a stick, so nothing is restored.";
        return out;
    }
    for (const std::string &format : read.catalogs.present()) {
        const QString path = QString::fromStdString(catalogPathForFormat(libraryPath, format));
        (format == "engine" ? out.enginePath : out.pioneerRoot) = path;
    }
    out.root = pathFromUtf8(infrastructure::paths::normalStickRootForCatalogPath(
        (out.pioneerRoot.isEmpty() ? out.enginePath : out.pioneerRoot).toStdString()));
    const std::pair<const char *, const std::optional<std::vector<domain::Track>> *> byLibrary[] = {
        {"rekordbox", &read.catalogs.rekordbox}, {"onelibrary", &read.catalogs.oneLibrary}, {"engine", &read.catalogs.engine}};
    std::vector<std::string> order;
    std::map<std::string, PlaylistFile> files;
    // For telling two spellings of a path apart.
    RowOwners whose;
    // One track: its rows, wherever they are listed.
    const std::string oneFile = request.filePath.empty() ? std::string() : application::normalizedPathKey(request.filePath);
    // Two playlists of the stick can have this path (#324).
    domain::PlaylistChoice choice(request.playlist, request.playlistTitles);
    for (const auto &[library, catalog] : byLibrary) {
        if (*catalog) {
            whose.read(**catalog);
            for (const domain::Track &row : **catalog) {
                std::for_each(row.playlists.begin(), row.playlists.end(), [&](const auto &m) { choice.see(m); });
            }
        }
    }
    if (oneFile.empty() && choice.unsure()) {
        out.refusal = "The libraries on this stick have different playlists that read \"" + request.playlist
            + "\", and Seabass cannot tell which one is meant, so nothing is restored. Rename one of them.";
        return out;
    }
    for (const auto &[library, catalog] : byLibrary) {
        if (!*catalog) {
            continue;
        }
        std::multimap<int, const domain::Track *> listed;
        for (const domain::Track &row : **catalog) {
            if (row.filePath.empty()) {
                continue;
            }
            if (!oneFile.empty()) {
                if (application::normalizedPathKey(row.filePath) == oneFile
                    && whose.isRowOf(row.filePath, request.filePath).value_or(false)) {
                    listed.emplace(0, &row);
                }
                continue;
            }
            for (const auto &membership : row.playlists) {
                if (choice.holds(membership)) {
                    listed.emplace(membership.position, &row);
                }
            }
        }
        for (const auto &[position, row] : listed) {
            const std::string key = application::normalizedPathKey(row->filePath);
            if (files.emplace(key, PlaylistFile{row->filePath, row->title, row->artist, {}, std::nullopt, 0.0, {}, {}, {}, {}, {}}).second) {
                order.push_back(key);
            } else if (!whose.isRowOf(row->filePath, files.at(key).filePath).value_or(false)
                       && std::find(out.twins.begin(), out.twins.end(), row->filePath) == out.twins.end()) {
                out.twins.push_back(row->filePath);
            }
        }
    }
    std::map<std::string, std::set<std::string>> surely;
    for (const auto &[library, catalog] : byLibrary) {
        if (!*catalog) {
            continue;
        }
        for (const domain::Track &row : **catalog) {
            const auto file = files.find(application::normalizedPathKey(row.filePath));
            if (file == files.end()) {
                continue;
            }
            // Not another file's of almost the same name (#479).
            const auto itsRow = whose.isRowOf(row.filePath, file->second.filePath);
            if (!itsRow.value_or(false)) {
                if (!itsRow) {
                    file->second.notTold.insert(library);
                }
                continue;
            }
            surely[file->first].insert(library);
            if (std::string(library) == "engine") {
                file->second.engineIds.push_back(row.sourceId);
            } else {
                (std::string(library) == "rekordbox" ? file->second.deviceLibraryCues : file->second.oneLibraryCues)
                    .push_back(row.cues);
                if (!row.analysisFile.empty()) {
                    file->second.analysisFiles.push_back(row.analysisFile);
                    file->second.namedAnalyses.push_back({std::string(library) == "rekordbox", row.filePath, row.analysisFile});
                }
            }
            if (!file->second.cues) {
                file->second.cues = row.cues;
                file->second.bpm = row.bpm;
            }
        }
    }
    for (auto &[key, file] : files) {
        std::erase_if(file.notTold, [&](const std::string &library) { return surely[key].contains(library); });
    }
    for (const std::string &key : order) {
        out.files.push_back(files.at(key));
    }
    if (full) {
        out.rowsByAnalysisFile = gui::rowsByAnalysisFile(read.catalogs.rekordbox, read.catalogs.oneLibrary);
    }
    return out;
}

std::string keyOf(const std::string &file, const fs::path &root)
{
    const std::string relative = application::stickRelativePathOf(file, pathToUtf8(root));
    return relative.empty() ? std::string() : application::normalizedPathKey(relative);
}

// The file's own spelling below the stick, as Analyse again makes it (in
// track_reanalysis_prepare.cpp); empty when it is not below the root.
std::string stickPathOf(const std::string &file, const fs::path &root)
{
    return infrastructure::paths::spellingBelowStickRoot(pathToUtf8(root), file).value_or(std::string());
}

// Whether the player's analysis of one of the file's Engine rows is kept
// by Analyse again: the record names it (`recorded`, its fingerprint).
bool engineKeptFor(const PlaylistFile &file, const fs::path &root, const std::string &key, const std::string &recorded,
                   std::string *damaged)
{
    if (file.engineIds.empty()) {
        return false;
    }
    infrastructure::local::StickKeptEngineAnalysisStore store(root);
    const auto found = store.find(key);
    if (found.status == application::KeptEngineAnalysisLookup::Status::Damaged) {
        *damaged = found.error;
        return false;
    }
    if (found.status != application::KeptEngineAnalysisLookup::Status::Found || recorded.empty()
        || keptEngineOriginalFingerprint(found.entry) != recorded) {
        return false;
    }
    for (const std::string &id : file.engineIds) {
        if (id == std::to_string(found.entry.trackId)) {
            return true;
        }
    }
    return false;
}

// Why the track's analysis cannot go back because it was changed outside
// Seabass since its original was kept: a kept .DAT whose grid on the
// stick is neither that file's kept original's nor one Seabass wrote (as
// RestoreAnalysisChange decides it at the save). Empty when every file is
// one Restore may write over, or cannot be read here (the save then says
// why).
std::string changedOutsideIn(const infrastructure::local::KeptRekordboxAnalysis &kept,
                             const infrastructure::local::KeptRekordboxRecord &record, const fs::path &root,
                             SeabassGridsOnStick &seabass)
{
    for (const auto &set : kept.files) {
        if (!set.dat || set.datPath.size() < 2) {
            continue;
        }
        std::string now;
        std::string original;
        try {
            const fs::path dat = root / pathFromUtf8(set.datPath.substr(1));
            std::error_code ec;
            if (!fs::is_regular_file(dat, ec)) {
                continue;
            }
            now = infrastructure::rekordbox::pqtzGridFingerprint(infrastructure::rekordbox::AnlzFile::readRaw(pathToUtf8(dat)));
            original = infrastructure::rekordbox::pqtzGridFingerprint(
                infrastructure::rekordbox::AnlzFile::fromBytes(*set.dat, "the kept " + set.datPath));
        } catch (const std::exception &) {
            continue;
        }
        if (now == original || seabass.isSeabass(root, now, record)) {
            continue;
        }
        return "its beat grid in " + set.datPath
               + " was changed outside Seabass since its original analysis was kept (it is neither that original "
                 "nor one Seabass wrote), and Seabass does not write over it";
    }
    return {};
}

// The first analysis file a row of the file names that is none the
// original was kept from, or empty.
std::string otherAnalysisFileOf(const PlaylistFile &file, const infrastructure::local::KeptRekordboxAnalysis &kept)
{
    std::set<std::string> keptDats;
    for (const auto &set : kept.files) {
        keptDats.insert(application::normalizedPathKey(set.datPath));
    }
    for (const std::string &dat : file.analysisFiles) {
        const std::string extension = pathToUtf8(pathFromUtf8(dat).extension());
        if ((extension == ".DAT" || extension == ".dat") && keptDats.count(application::normalizedPathKey(dat)) == 0) {
            return dat;
        }
    }
    return {};
}

// Whether DeviceLibrary has the kept original's files under another name of
// the audio file than OneLibrary, which names others: Library Health put an
// accent right there, and export.pdb can't take the name (#617).
bool keptUnderTheOldName(const PlaylistFile &file, const infrastructure::local::KeptRekordboxAnalysis &kept)
{
    const auto isKept = [&](const std::string &dat) {
        return std::any_of(kept.files.begin(), kept.files.end(), [&](const auto &set) {
            return application::normalizedPathKey(set.datPath) == application::normalizedPathKey(dat);
        });
    };
    for (const auto &old : file.namedAnalyses) {
        if (!old.deviceLibrary || !isKept(old.analysisFile)) {
            continue;
        }
        for (const auto &other : file.namedAnalyses) {
            if (!other.deviceLibrary && other.filePath != old.filePath && !isKept(other.analysisFile)) {
                return true;
            }
        }
    }
    return false;
}

// The original grids going back under the cue points as the stick has them
// (#453), as RestoreAnalysisChange measures them at the save for a track
// whose cue switch the dialog does not show: rekordbox's sets from their
// files, Engine's rows through the writer's own preview on a read copy of
// its library, opened once and only where a track needs it. Reads only.
class GridOverCuesMeter
{
public:
    explicit GridOverCuesMeter(const StickPlaylist &stick)
        : m_stick(stick)
    {
    }

    application::RestoredGridFinding measure(const PlaylistFile &file, const std::string &key,
                                             const infrastructure::local::KeptRekordboxAnalysis &kept, bool engineKept)
    {
        application::RestoredGridFinding worst;
        const fs::path pioneer = pathFromQString(m_stick.pioneerRoot);
        for (const auto &set : kept.files) {
            application::RestoredGridFinding finding{application::GridOverCues::CannotTell, 0};
            try {
                bool opened = false;
                const auto now =
                    infrastructure::readWholeFile(infrastructure::local::anlzSetFile(pioneer, set.datPath, "DAT"), nullptr,
                                                  &opened);
                if (set.dat && (now || !opened)) {
                    finding = infrastructure::local::anlzSetGridOverCues(pioneer, set.datPath, now, *set.dat,
                                                                        std::nullopt, {});
                }
            } catch (const std::exception &) {
                // A path that names no .DAT: cannot be told.
            }
            application::addFinding(worst, finding);
        }
        if (engineKept && !file.engineIds.empty()) {
            try {
                auto &writer = engineWriter();
                // Its lead-in and rate, also where the file has an accent of
                // its name in another form than the rows (#617).
                const KeptAudioFile found = keptAudioFile(file.filePath, kept.audioFileSize, pathToUtf8(m_stick.root));
                const std::string stored = found.sameSize ? found.file : file.filePath;
                writer.setLeadInSource([stored](const std::string &) { return infrastructure::audio::readMp3LeadIn(stored); });
                writer.setSampleRateSource([stored](const std::string &) {
                    const auto rate = infrastructure::audio::sampleRateOfTrack(stored);
                    return rate ? std::optional<double>(*rate) : std::nullopt;
                });
                application::EngineAnalysisRestoreOptions preview;
                preview.previewOnly = true;
                using Outcome = application::EngineAnalysisRestoreResult::Outcome;
                for (const std::string &id : file.engineIds) {
                    const auto result =
                        writer.restoreEngineAnalysis(id, key, preview, application::CuesToMeasure::rowsNow());
                    if (result.outcome == Outcome::CuesOffBeat) {
                        application::addFinding(worst, {application::GridOverCues::OffTheBeat, std::max(result.cuesOffBeat, 1)});
                    } else if (result.outcome == Outcome::CuesNotCompared) {
                        application::addFinding(worst, {application::GridOverCues::CannotTell, 0});
                    }
                }
            } catch (const application::OperationCancelled &) {
                throw;
            } catch (const std::exception &) {
                application::addFinding(worst, {application::GridOverCues::CannotTell, 0});
            }
        }
        return worst;
    }

private:
    infrastructure::engine::LibdjinteropEngineCueWriter &engineWriter()
    {
        if (!m_writer) {
            const std::string engine = m_stick.enginePath.toStdString();
            m_read.emplace(infrastructure::StickDatabaseRead::engine(engine));
            m_writer = std::make_unique<infrastructure::engine::LibdjinteropEngineCueWriter>(m_read->rootUtf8());
            m_writer->setAudioRoot(engine);
            m_writer->setOverviewFileRoot(engine);
            m_kept = std::make_unique<infrastructure::local::StickKeptEngineAnalysisStore>(m_stick.root);
            m_writer->setKeptAnalysisStore(m_kept.get());
        }
        return *m_writer;
    }

    const StickPlaylist &m_stick;
    std::optional<infrastructure::StickDatabaseRead> m_read;
    std::unique_ptr<infrastructure::local::StickKeptEngineAnalysisStore> m_kept;
    std::unique_ptr<infrastructure::engine::LibdjinteropEngineCueWriter> m_writer;
};

}  // namespace

bool SeabassGridsOnStick::knows(const fs::path &root, const std::string &grid)
{
    if (!grids) {
        grids.emplace();
        std::string error;
        for (const auto &[key, entry] : infrastructure::local::readAnalysisLedger(root, &error)) {
            if (!entry.rekordboxGrid.empty()) {
                grids->insert(entry.rekordboxGrid);
            }
        }
        for (const std::string &one : infrastructure::local::keptRekordboxSeabassGrids(root, &error)) {
            grids->insert(one);
        }
    }
    return grids->count(grid) > 0;
}

bool SeabassGridsOnStick::isSeabass(const fs::path &root, const std::string &grid,
                                    const infrastructure::local::KeptRekordboxRecord &record)
{
    return !grid.empty()
           && (std::find(record.seabassGrids.begin(), record.seabassGrids.end(), grid) != record.seabassGrids.end()
               || knows(root, grid));
}

PreparedAnalysisRestore prepareAnalysisRestore(const AnalysisRestoreRequest &request,
                                               const application::CancellationToken &cancel)
{
    PreparedAnalysisRestore prepared;
    const StickPlaylist stick = readPlaylist(request, true, cancel);
    if (!stick.refusal.empty()) {
        prepared.refusal = stick.refusal;
        return prepared;
    }
    prepared.tracks = static_cast<int>(stick.files.size());
    infrastructure::local::StickKeptRekordboxAnalysisStore rekordboxKept(stick.root);
    SeabassGridsOnStick seabassGrids;
    // The stick's folders as listed, for telling two spellings of a path
    // apart (#152), read once for the whole request.
    infrastructure::paths::FolderNames folders;
    std::vector<std::shared_ptr<RestoreAnalysisChange>> changes;
    GridOverCuesMeter meter(stick);
    for (const PlaylistFile &file : stick.files) {
        cancel.throwIfCancelled();
        const std::string key = keyOf(file.filePath, stick.root);
        const std::string stickPath = stickPathOf(file.filePath, stick.root);
        if (key.empty() || stickPath.empty()) {
            continue;
        }
        using Status = infrastructure::local::KeptRekordboxAnalysisLookup::Status;
        auto found = stick.pioneerRoot.isEmpty() ? infrastructure::local::KeptRekordboxAnalysisLookup{}
                                                       : rekordboxKept.find(key);
        // Only a track Analyse again kept rekordbox's analysis of: the
        // player's analysis that Beat Grids & Waveforms kept alone has its
        // own way back there (Restore Engine's Analysis), and is not
        // touched here. With rekordbox's, the player's goes back too.
        if (found.status == Status::None) {
            continue;
        }
        if (!file.notTold.empty()) {
            prepared.leftAlone.push_back({file.filePath, rowNotToldReason(file.notTold, QStringLiteral("restore it again"))});
            continue;
        }
        if (found.status == Status::Damaged) {
            prepared.leftAlone.push_back({file.filePath, "what Seabass kept of rekordbox's analysis of it cannot be "
                                                         "read (" + found.error + ")"});
            continue;
        }
        const auto recorded = rekordboxKept.findRecord(key);
        if (recorded.status != infrastructure::local::KeptRekordboxRecordLookup::Status::Found) {
            prepared.leftAlone.push_back(
                {file.filePath, recorded.status == infrastructure::local::KeptRekordboxRecordLookup::Status::None
                                    ? "Seabass cannot tell whether its beat grid is Seabass's own: the record of the "
                                      "grids Seabass wrote, kept beside the original, is missing"
                                    : "Seabass cannot tell whether its beat grid is Seabass's own: the record of the "
                                      "grids Seabass wrote, kept beside the original, cannot be read ("
                                          + recorded.error + ")"});
            continue;
        }
        keptFollowsItsTrack(found.entry, file.analysisFiles, stickPath, pathToUtf8(stick.root));
        // A grid changed outside Seabass since the original was kept is
        // never written over: such a track is left as it is, not staged.
        if (const std::string changed = changedOutsideIn(found.entry, recorded.record, stick.root, seabassGrids);
            !changed.empty()) {
            prepared.leftAlone.push_back({file.filePath, changed});
            continue;
        }
        // Rows that name other analysis files than the ones the original
        // was kept from: the kept original has no way back to them as they
        // are (RestoreAnalysisChange refuses it at the save). It may be the
        // only one there is, so removing it is no advice.
        if (const std::string other = otherAnalysisFileOf(file, found.entry); !other.empty()) {
            prepared.leftAlone.push_back(
                {file.filePath, "its rows name other analysis files (" + other
                                    + ") than the ones its original was kept from, so the original cannot be put back as "
                                      "things are now. It stays kept"
                                    + (keptUnderTheOldName(file, found.entry)
                                           ? ". DeviceLibrary, which can't take the other name, still has the old one "
                                             "and the old files. If the last save put the name right, Undo Last Save "
                                             "brings the way back"
                                           : "")});
            // The two share one kept original, so it is the other's.
            for (const std::string &twin : stick.twins) {
                if (keyOf(twin, stick.root) == key) {
                    prepared.leftAlone.push_back({twin, "it has almost the same name as another track here. Restore this "
                                                        "one on its own"});
                }
            }
            continue;
        }
        // Rows of other audio files naming a file to be put back.
        std::vector<std::string> keptDatPaths;
        for (const auto &set : found.entry.files) {
            keptDatPaths.push_back(set.datPath);
        }
        if (const std::string shared =
                sharedWithAnotherTrack(keptDatPaths, file.filePath, stick.rowsByAnalysisFile, folders, "restoring it");
            !shared.empty()) {
            prepared.leftAlone.push_back({file.filePath, shared});
            continue;
        }
        std::string engineDamaged;
        const bool engineKept = engineKeptFor(file, stick.root, key, recorded.record.engineKept, &engineDamaged);
        std::vector<std::string> datPaths;
        for (const auto &set : found.entry.files) {
            datPaths.push_back(set.datPath);
        }
        auto change = std::make_shared<RestoreAnalysisChange>(
            file.filePath, stickPath, pathToQString(stick.root), stick.pioneerRoot, stick.enginePath, datPaths,
            engineKept, QString::fromStdString(file.title), QString::fromStdString(file.artist),
            static_cast<int>(stick.files.size()));
        {
            // The review: the cue points Analyse again moved, as the kept
            // entry records them, that are still where it put them; each
            // goes back to where it was. None recorded, none offered.
            RestoreAnalysisChange::CueReview review;
            review.cues = file.cues.value_or(std::vector<domain::CuePoint>{});
            review.oldBpm = file.bpm;
            review.originUnknown = !recorded.record.originKnown;
            review.plan = cueMovesBack(found.entry.cueMoves, "rekordbox", review.cues, &review.blocked);
            // rekordbox's libraries holding different cue points: the
            // moves cannot be made, the switch stays off and says why.
            // An analysis file that cannot be read is known at the save.
            if (!review.plan.moves.empty()) {
                review.cuesCannotMove = rekordboxCuesCannotGoBack(file.deviceLibraryCues, file.oneLibraryCues, false);
            }
            if (review.plan.moves.empty()) {
                // Only Engine's cues moved (rekordbox's libraries held none).
                bool engineMoved = false;
                for (const auto &move : found.entry.cueMoves) {
                    engineMoved = engineMoved || move.library == "engine";
                }
                // Only where Engine's grid goes back: one that keeps the grid
                // it has keeps its cues on it.
                if (engineMoved && engineKept) {
                    review.plan = cueMovesBack(found.entry.cueMoves, "engine", {});
                }
            }
            const bool onTheirOwn = review.cuesCannotMove.empty()
                                    && application::cuesFollowOnTheirOwn(review.plan, request.cueFollowThresholdMs);
            // No cue switch to show: measured now, so the dialog can list
            // the track with its own "Restore the beat grid anyway".
            if (review.plan.moves.empty() || !review.cuesCannotMove.empty()) {
                review.overCues = meter.measure(file, key, found.entry, engineKept);
            }
            change->setCueReview(std::move(review));
            change->setMoveCuesByThreshold(onTheirOwn, request.cueFollowThresholdMs);
        }
        changes.push_back(std::move(change));
    }
    prepared.changes = std::move(changes);
    if (prepared.changes.empty() && prepared.leftAlone.empty()) {
        prepared.refusal = request.filePath.empty()
                               ? "No track of \"" + request.playlist + "\" has an original analysis that Analyse again kept."
                               : "This track has no original analysis that Analyse again kept.";
    }
    return prepared;
}

namespace
{

std::string stickIdOr(const std::string &stickId, const fs::path &root)
{
    return stickId.empty() ? "root:" + application::normalizedPathKey(pathToUtf8(root)) : stickId;
}

// The kept-entry file names of the tracks of `files` on the stick.
std::vector<std::string> keptNamesOf(const std::vector<PlaylistFile> &files, const fs::path &root)
{
    std::vector<std::string> names;
    for (const PlaylistFile &file : files) {
        if (const std::string key = keyOf(file.filePath, root); !key.empty()) {
            names.push_back(pathToUtf8(infrastructure::local::keptRekordboxAnalysisFile(root, key).filename()));
        }
    }
    return names;
}

}  // namespace

int countKeptOriginals(const AnalysisRestoreRequest &request, const application::CancellationToken &cancel)
{
    const std::string libraryPath = libraryPathOf(request);
    if (libraryPath.empty()) {
        return -1;
    }
    // Nothing kept on the stick: nothing else is read.
    const fs::path stickRoot = pathFromUtf8(infrastructure::paths::normalStickRootForCatalogPath(libraryPath));
    if (keptAnalysisNamesOf(stickIdOr(request.stickId, stickRoot), stickRoot, &cancel)->rekordbox.empty()) {
        return 0;
    }
    const StickPlaylist stick = readPlaylist(request, false, cancel);
    if (!stick.refusal.empty()) {
        return -1;
    }
    const std::string id = stickIdOr(request.stickId, stick.root);
    const auto names = keptAnalysisNamesOf(id, stick.root, &cancel);
    const std::uint64_t namesVersion = keptAnalysisVersion(id);
    // Analyse again's only: an Engine entry alone is Beat Grids &
    // Waveforms', restored there. Without rekordbox's libraries nothing
    // is Analyse again's.
    const std::vector<std::string> mine =
        stick.pioneerRoot.isEmpty() ? std::vector<std::string>{} : keptNamesOf(stick.files, stick.root);
    noteKeptAnalysisPlaylist(id, stick.root, keptPlaylistKey(request.playlist, request.playlistTitles), mine, namesVersion);
    int count = 0;
    for (const std::string &name : mine) {
        cancel.throwIfCancelled();
        count += names->rekordbox.count(name) > 0 ? 1 : 0;
    }
    return count;
}

void warmKeptCounts(const AnalysisRestoreRequest &request, const application::CancellationToken &cancel)
{
    const std::string libraryPath = libraryPathOf(request);
    if (libraryPath.empty()) {
        return;
    }
    // The kept folders first: with nothing of rekordbox's kept, every
    // playlist's count is 0 (keptCountFromCache()), and no library is read.
    const fs::path stickRoot = pathFromUtf8(infrastructure::paths::normalStickRootForCatalogPath(libraryPath));
    if (relistKeptAnalysisNames(stickIdOr(request.stickId, stickRoot), stickRoot, &cancel)->rekordbox.empty()) {
        return;
    }
    // The rows and their playlists only, as Browse has them loaded (the
    // catalog cache serves its entry at once).
    const StickCatalogRead read = readCatalogs(libraryPath, false, cancel);
    if (!read.failed.empty()) {
        return;
    }
    QString pioneerRoot;
    QString enginePath;
    for (const std::string &format : read.catalogs.present()) {
        const QString path = QString::fromStdString(catalogPathForFormat(libraryPath, format));
        (format == "engine" ? enginePath : pioneerRoot) = path;
    }
    const fs::path root = pathFromUtf8(infrastructure::paths::normalStickRootForCatalogPath(
        (pioneerRoot.isEmpty() ? enginePath : pioneerRoot).toStdString()));
    const std::string id = stickIdOr(request.stickId, root);
    // The stick's names for this root, listed when the listing above was
    // for another spelling of it: a fresh stick's root reset lands here,
    // before the version is captured, so it cannot invalidate the capture.
    keptAnalysisNamesOf(id, root, &cancel);
    // Captured after the listing, held through the row loop: a forget
    // meanwhile (a stick swap) makes the notes below stale, and
    // noteKeptAnalysisPlaylist() drops them.
    const std::uint64_t namesVersion = keptAnalysisVersion(id);
    // Every playlist's files, each file once, as readPlaylist() takes them.
    std::map<std::string, std::vector<PlaylistFile>> byPlaylist;
    std::map<std::string, std::set<std::string>> seen;
    std::map<std::string, std::set<std::string>> keysOfPath;
    for (const auto *catalog : {&read.catalogs.rekordbox, &read.catalogs.oneLibrary, &read.catalogs.engine}) {
        if (!*catalog) {
            continue;
        }
        for (const domain::Track &row : **catalog) {
            cancel.throwIfCancelled();
            for (const auto &membership : row.playlists) {
                // By its titles: two can have one path (#324).
                const std::string which = keptPlaylistKey(membership.name, membership.titles);
                keysOfPath[membership.name].insert(which);
                if (!row.filePath.empty()
                    && seen[which].insert(application::normalizedPathKey(row.filePath)).second) {
                    byPlaylist[which].push_back(PlaylistFile{row.filePath, {}, {}, {}, std::nullopt, 0.0, {}, {}, {}});
                }
            }
        }
    }
    const auto note = [&](const std::string &key, const std::vector<PlaylistFile> &files) {
        noteKeptAnalysisPlaylist(id, root, key,
                                 pioneerRoot.isEmpty() ? std::vector<std::string>{} : keptNamesOf(files, root),
                                 namesVersion);
    };
    for (const auto &[key, files] : byPlaylist) {
        note(key, files);
    }
    // And by its path, for a question without titles, where one has it.
    for (const auto &[path, keys] : keysOfPath) {
        if (keys.size() == 1 && !keys.contains(path)) {
            note(path, byPlaylist[*keys.begin()]);
        }
    }
}

int keptCountCatalogReadsForTesting()
{
    return catalogReads().load();
}

}  // namespace seabass::gui
