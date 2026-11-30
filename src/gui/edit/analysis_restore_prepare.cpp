// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/edit/analysis_restore_prepare.hpp"

#include <algorithm>
#include <atomic>
#include <filesystem>
#include <map>
#include <mutex>
#include <optional>

#include "application/path_key.hpp"
#include "application/ports/progress_reporter.hpp"
#include "application/use_cases/plan_engine_update.hpp"
#include "domain/cue_tolerance.hpp"
#include "gui/edit/changes/kept_analysis_save.hpp"
#include "gui/qt_path.hpp"
#include "gui/stick_catalogs.hpp"
#include "infrastructure/local/analysis_ledger_file.hpp"
#include "infrastructure/local/kept_engine_analysis_file.hpp"
#include "infrastructure/local/kept_rekordbox_analysis_file.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/anlz_analysis_merge.hpp"
#include "infrastructure/rekordbox/anlz_file.hpp"
#include "infrastructure/rekordbox/pdb_lookup.hpp"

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
};

// A row of rekordbox's libraries naming an analysis file, as the reverse
// index below keeps it: the audio file it names and how it is shown.
struct NamingRow
{
    std::string filePath;
    std::string title;
    std::string artist;
};

// The key of an analysis file's set, the same for its .DAT, .EXT and .2EX
// (rekordbox::analysisFileSetKeys(), export.pdb's lookup's own rule).
std::string analysisSetKey(const std::string &analysisFile)
{
    const std::vector<std::string> keys = infrastructure::rekordbox::analysisFileSetKeys(analysisFile);
    return keys.empty() ? std::string() : keys.front();
}

struct StickPlaylist
{
    std::string refusal;
    fs::path root;
    QString pioneerRoot;
    QString enginePath;
    std::vector<PlaylistFile> files;
    // At full detail: every row of export.pdb and exportLibrary.db that
    // names an analysis file, by analysisSetKey(), whatever audio file it
    // names (none included). Made once per read, so a playlist of hundreds
    // asks it per track without reading the catalogs again.
    std::map<std::string, std::vector<NamingRow>> rowsByAnalysisFile;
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
    // One track: its rows, wherever they are listed.
    const std::string oneFile = request.filePath.empty() ? std::string() : application::normalizedPathKey(request.filePath);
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
                if (application::normalizedPathKey(row.filePath) == oneFile) {
                    listed.emplace(0, &row);
                }
                continue;
            }
            for (const auto &membership : row.playlists) {
                if (membership.name == request.playlist) {
                    listed.emplace(membership.position, &row);
                }
            }
        }
        for (const auto &[position, row] : listed) {
            const std::string key = application::normalizedPathKey(row->filePath);
            if (files.emplace(key, PlaylistFile{row->filePath, row->title, row->artist, {}, std::nullopt, 0.0, {}, {}, {}}).second) {
                order.push_back(key);
            }
        }
    }
    for (const auto &[library, catalog] : byLibrary) {
        if (!*catalog) {
            continue;
        }
        for (const domain::Track &row : **catalog) {
            const auto file = files.find(application::normalizedPathKey(row.filePath));
            if (file == files.end()) {
                continue;
            }
            if (std::string(library) == "engine") {
                file->second.engineIds.push_back(row.sourceId);
            } else {
                (std::string(library) == "rekordbox" ? file->second.deviceLibraryCues : file->second.oneLibraryCues)
                    .push_back(row.cues);
                if (!row.analysisFile.empty()) {
                    file->second.analysisFiles.push_back(row.analysisFile);
                }
            }
            if (!file->second.cues) {
                file->second.cues = row.cues;
                file->second.bpm = row.bpm;
            }
        }
    }
    for (const std::string &key : order) {
        out.files.push_back(files.at(key));
    }
    if (full) {
        for (const auto *catalog : {&read.catalogs.rekordbox, &read.catalogs.oneLibrary}) {
            if (!*catalog) {
                continue;
            }
            for (const domain::Track &row : **catalog) {
                if (!row.analysisFile.empty()) {
                    out.rowsByAnalysisFile[analysisSetKey(row.analysisFile)].push_back(
                        {row.filePath, row.title, row.artist});
                }
            }
        }
    }
    return out;
}

std::string keyOf(const std::string &file, const fs::path &root)
{
    const std::string relative = application::stickRelativePathOf(file, pathToUtf8(root));
    return relative.empty() ? std::string() : application::normalizedPathKey(relative);
}

std::string stickPathOf(const std::string &file, const fs::path &root)
{
    std::error_code ec;
    const fs::path relative = fs::relative(pathFromUtf8(file), root, ec);
    const std::string stickPath = "/" + pathToGenericUtf8(relative);
    return ec || relative.empty() || stickPath.rfind("/..", 0) == 0 ? std::string() : stickPath;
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

// Whether a row naming `rowFile` is a row of the audio file `file`, by
// the rule PdbRowWriter::trackIdsForFile() finds a file's rows by (#152):
// the same normalizedPathKey, unless the stick's folders say the two
// spellings are two files. A row naming no audio file is another's: what
// it shows is not known to be this track's.
bool rowOfFile(const std::string &rowFile, const std::string &file, infrastructure::paths::FolderNames &folders)
{
    if (rowFile.empty() || file.empty()
        || application::normalizedPathKey(rowFile) != application::normalizedPathKey(file)) {
        return false;
    }
    if (infrastructure::paths::spelledAlike(rowFile, file)) {
        return true;
    }
    const std::optional<bool> same = infrastructure::paths::sameFileOnStick(rowFile, file, folders);
    return !same || *same;
}

// A track as the page names one: "\"Title, Artist\"", the file's name
// where the row has no title.
std::string trackWords(const NamingRow &row)
{
    if (row.filePath.empty() && row.title.empty()) {
        return "a row that names no audio file";
    }
    const std::string title = row.title.empty() ? pathToUtf8(pathFromUtf8(row.filePath).filename()) : row.title;
    return "\"" + (row.artist.empty() ? title : title + ", " + row.artist) + "\"";
}

// Why the track cannot get its kept analysis files back because a row of
// another audio file names one of them (#162), naming that track; empty
// on an ordinary stick. Its grid and waveform would change with this
// track's, its tempo and key would not, and the save would name this
// track alone: unsure means conflict, so the track is left as it is
// (RestoreAnalysisChange refuses it at the save too).
std::string sharedWithAnotherTrack(const PlaylistFile &file, const infrastructure::local::KeptRekordboxAnalysis &kept,
                                   const StickPlaylist &stick, infrastructure::paths::FolderNames &folders)
{
    for (const auto &set : kept.files) {
        const auto naming = stick.rowsByAnalysisFile.find(analysisSetKey(set.datPath));
        if (naming == stick.rowsByAnalysisFile.end()) {
            continue;
        }
        std::vector<const NamingRow *> others;
        std::set<std::string> seen;
        for (const NamingRow &row : naming->second) {
            if (!rowOfFile(row.filePath, file.filePath, folders)
                && seen.insert(row.filePath.empty() ? std::string() : application::normalizedPathKey(row.filePath)).second) {
                others.push_back(&row);
            }
        }
        if (others.empty()) {
            continue;
        }
        if (others.size() == 1) {
            return "its analysis file " + set.datPath + " is also the analysis file of " + trackWords(*others.front())
                   + ", so restoring it would change that track's beat grid and waveform too; Seabass leaves both as "
                     "they are";
        }
        return "its analysis file " + set.datPath + " is also the analysis file of " + trackWords(*others.front())
               + " and " + std::to_string(others.size() - 1) + (others.size() == 2 ? " more track" : " more tracks")
               + ", so restoring it would change their beat grids and waveforms too; Seabass leaves them all as they "
                 "are";
    }
    return {};
}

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
    for (const PlaylistFile &file : stick.files) {
        cancel.throwIfCancelled();
        const std::string key = keyOf(file.filePath, stick.root);
        const std::string stickPath = stickPathOf(file.filePath, stick.root);
        if (key.empty() || stickPath.empty()) {
            continue;
        }
        using Status = infrastructure::local::KeptRekordboxAnalysisLookup::Status;
        const auto found = stick.pioneerRoot.isEmpty() ? infrastructure::local::KeptRekordboxAnalysisLookup{}
                                                       : rekordboxKept.find(key);
        // Only a track Analyse again kept rekordbox's analysis of: the
        // player's analysis that Beat Grids & Waveforms kept alone has its
        // own way back there (Restore Engine's Analysis), and is not
        // touched here. With rekordbox's, the player's goes back too.
        if (found.status == Status::None) {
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
        // A grid changed outside Seabass since the original was kept is
        // never written over: such a track is left as it is, not staged.
        if (const std::string changed = changedOutsideIn(found.entry, recorded.record, stick.root, seabassGrids);
            !changed.empty()) {
            prepared.leftAlone.push_back({file.filePath, changed});
            continue;
        }
        // Rows that name other analysis files than the ones the original
        // was kept from: the kept original has no way back to them (as
        // RestoreAnalysisChange refuses it at the save).
        if (const std::string other = otherAnalysisFileOf(file, found.entry); !other.empty()) {
            prepared.leftAlone.push_back(
                {file.filePath, "its rows name other analysis files (" + other
                                    + ") than the ones its original was kept from, so the kept original cannot be "
                                      "put back; it can only be removed in Free Up Space"});
            continue;
        }
        // Rows of other audio files naming a file to be put back.
        if (const std::string shared = sharedWithAnotherTrack(file, found.entry, stick, folders); !shared.empty()) {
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
    if (keptAnalysisNamesOf(stickIdOr(request.stickId, stickRoot), stickRoot)->rekordbox.empty()) {
        return 0;
    }
    const StickPlaylist stick = readPlaylist(request, false, cancel);
    if (!stick.refusal.empty()) {
        return -1;
    }
    const std::string id = stickIdOr(request.stickId, stick.root);
    const auto names = keptAnalysisNamesOf(id, stick.root);
    // Analyse again's only: an Engine entry alone is Beat Grids &
    // Waveforms', restored there. Without rekordbox's libraries nothing
    // is Analyse again's.
    const std::vector<std::string> mine =
        stick.pioneerRoot.isEmpty() ? std::vector<std::string>{} : keptNamesOf(stick.files, stick.root);
    noteKeptAnalysisPlaylist(id, stick.root, request.playlist, mine);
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
    if (relistKeptAnalysisNames(stickIdOr(request.stickId, stickRoot), stickRoot)->rekordbox.empty()) {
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
    // Every playlist's files, each file once, as readPlaylist() takes them.
    std::map<std::string, std::vector<PlaylistFile>> byPlaylist;
    std::map<std::string, std::set<std::string>> seen;
    for (const auto *catalog : {&read.catalogs.rekordbox, &read.catalogs.oneLibrary, &read.catalogs.engine}) {
        if (!*catalog) {
            continue;
        }
        for (const domain::Track &row : **catalog) {
            cancel.throwIfCancelled();
            for (const auto &membership : row.playlists) {
                if (!row.filePath.empty()
                    && seen[membership.name].insert(application::normalizedPathKey(row.filePath)).second) {
                    byPlaylist[membership.name].push_back(PlaylistFile{row.filePath, {}, {}, {}, std::nullopt, 0.0, {}, {}, {}});
                }
            }
        }
    }
    for (const auto &[playlist, files] : byPlaylist) {
        noteKeptAnalysisPlaylist(id, root, playlist,
                     pioneerRoot.isEmpty() ? std::vector<std::string>{} : keptNamesOf(files, root));
    }
}

int keptCountCatalogReadsForTesting()
{
    return catalogReads().load();
}

}  // namespace seabass::gui
