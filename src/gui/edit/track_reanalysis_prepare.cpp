// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/edit/track_reanalysis_prepare.hpp"

#include <QStringList>

#include <algorithm>
#include <filesystem>
#include <map>
#include <optional>
#include <set>

#include "domain/playlist_choice.hpp"
#include "application/path_key.hpp"
#include "application/ports/progress_reporter.hpp"
#include "domain/mp3_lead_in.hpp"
#include "gui/edit/changes/analysis_ledger_record.hpp"
#include "gui/edit/changes/change_helpers.hpp"
#include "gui/edit/changes/kept_analysis_save.hpp"
#include "gui/edit/damaged_audio.hpp"
#include "gui/qt_path.hpp"
#include "gui/stick_catalogs.hpp"
#include "gui/unread_cues_text.hpp"
#include "infrastructure/audio/mp3_lead_in_reader.hpp"
#include "infrastructure/audio/playback_timeline.hpp"
#include "infrastructure/engine/libdjinterop_beat_grid_reader.hpp"
#include "infrastructure/engine/libdjinterop_engine_reader.hpp"
#include "infrastructure/local/analysis_ledger_file.hpp"
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "infrastructure/whole_file.hpp"
#include "infrastructure/rekordbox/anlz_salvage.hpp"
#include "infrastructure/rekordbox/anlz_analysis_merge.hpp"
#include "infrastructure/rekordbox/cue_list_check.hpp"
#include "infrastructure/long_paths.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"

namespace seabass::gui
{

namespace
{

namespace fs = std::filesystem;

// One file of the playlist, as the libraries list it.
struct PlaylistFile
{
    std::string filePath;
    std::string title;
    std::string artist;
    // The file itself, where nothing is there by the rows' name and it has an
    // accent of its name in another form (keptAudioFile(), #622); else empty.
    std::string storedAs;
    // Such a file is there, and the rows record no size to know it by.
    bool otherFormUnsure = false;
    const std::string &audio() const { return storedAs.empty() ? filePath : storedAs; }
    // The analysis files its rows name, by library.
    std::vector<ReanalyseTrackChange::AnalysisFileOf> analysisFiles;
    bool inEngine = false;
    // A row of rekordbox's or OneLibrary's (the Pioneer libraries) names no analysis file (an import whose
    // decode gave nothing put it on the stick so, #153): there is none for Analyse again to replace, and it makes none.
    bool pioneerNamesNoFile = false;
    std::string engineId;
    // Engine's rows of the file, each with the cues it holds now.
    std::vector<ReanalyseTrackChange::CueReview::EngineRowCues> engineRows;
    // A library holds cues that could not be read, or may: they cannot
    // follow to a new grid.
    bool cuesUnread = false;
    // Its cue points could not be read because a list would not parse, and
    // whether that list is Engine's alone (Seabass has no way to bring those
    // back); otherwise its analysis file was missing.
    bool cuesUnreadDamaged = false;
    bool cuesUnreadDamagedEngineOnly = true;
    // Whether a library's analysis file was missing where its cues could
    // have been: with or without a damaged list beside it.
    bool cuesUnreadMissing = false;
    // Whether each library naming an analysis file of the file holds cues:
    // a library whose .DAT is not there keeps its files as they are, cues
    // with them, while another library would get a new grid (#288).
    std::map<QString, bool> libraryHoldsCues;
    // A library holds cues for the file, or cuesUnread.
    bool hasCues = false;
    // The cues the review shows, from the first library that lists the
    // file (rekordbox's, OneLibrary's, Engine's: all on rekordbox's
    // timeline as read), and its tempo.
    std::optional<std::vector<domain::CuePoint>> cues;
    bool cuesFromEngine = false;
    double bpm = 0.0;
    // The cover art and the id each library that lists the file has for
    // it, by library ("rekordbox", "onelibrary", "engine"): what the
    // review's cover and play key work from, picked by the library the
    // page browses (#304). The ids are not one space.
    std::map<std::string, std::string> artworkPaths;
    std::map<std::string, std::string> sourceIds;
    // The file's size as each row that records one has it (export.pdb,
    // Engine; OneLibrary's reader gives none).
    std::vector<std::uint64_t> recordedSizes;
    // The libraries that have a row that may be this file's or another's of
    // almost the same name, and no row that is surely this file's (#479).
    std::set<std::string> notTold;
};

// A track's grid before the new analysis. Unreadable is not the same as
// having none (no beats): cues may sit on a grid that cannot be read.
struct OldGrid
{
    std::vector<double> beats;
    // Engine's own timeline: the file's offset is still to be added.
    bool fromEngine = false;
    bool unreadable = false;
    // A .DAT's was, and the next one, or Engine's, was asked in its place.
    bool datDamaged = false;
};

// Whether a set of analysis files whose .EXT gave no cues may hold some all
// the same: in the .DAT's own lists, or in an .EXT that is there but could
// not be read. Only empty lists, or no file, say no.
bool mayHoldCues(const fs::path &dat)
{
    std::error_code ec;
    const fs::path ext = fs::path(dat).replace_extension("EXT");
    // Anything but an empty file may: the type asked first, since MSVC's
    // file_size() gives a folder a size of 0 where libstdc++ fails.
    const fs::file_type extType = fs::status(ext, ec).type();
    if (extType != fs::file_type::not_found
        && (extType != fs::file_type::regular || fs::file_size(ext, ec) != 0 || ec)) {
        return true;
    }
    if (fs::status(dat, ec).type() == fs::file_type::not_found) {
        return false;
    }
    try {
        const auto sections = infrastructure::rekordbox::readCueSections(pathToUtf8(dat));
        return std::any_of(sections.begin(), sections.end(), [](const auto &section) {
            // A bare header with a count of 0 is an empty list.
            const bool legacy = section.rawBytes.compare(0, 4, "PCOB") == 0;
            return section.rawBytes.size() != (legacy ? 24u : 20u)
                   || section.rawBytes.compare(legacy ? 18 : 16, 2, std::string(2, '\0')) != 0;
        });
    } catch (const std::exception &) {
        return true;
    }
}

// The grid a .DAT holds.
OldGrid oldGridOfDat(const fs::path &dat)
{
    OldGrid grid;
    try {
        const auto anlz = infrastructure::rekordbox::AnlzFile::readRaw(pathToUtf8(dat));
        grid.beats = infrastructure::rekordbox::pqtzBeatTimes(anlz);
        if (grid.beats.empty()) {
            // No beats: none there, or a section that does not add up.
            const auto pqtz = std::find_if(anlz.sections.begin(), anlz.sections.end(), [](const auto &section) {
                return section.rawBytes.compare(0, 4, "PQTZ") == 0;
            });
            // An empty grid has its header of 24 bytes and a count of 0.
            grid.unreadable = pqtz != anlz.sections.end()
                              && (pqtz->rawBytes.size() < 24 || pqtz->rawBytes.compare(4, 4, std::string("\0\0\0\x18", 4)) != 0
                                  || pqtz->rawBytes.compare(20, 4, std::string(4, '\0')) != 0);
        }
    } catch (const std::exception &) {
        grid.unreadable = true;
    }
    return grid;
}

// The old grids of `files`, in their order: the first .DAT that a rekordbox
// library names, that is there and holds a grid, else Engine's, its library
// opened once. A .DAT that is gone, or read and without one (a single beat
// is none: no cue can be carried from it), gives the next one, then Engine,
// its turn: cues may sit on Engine's grid. So does a damaged one, which the
// save makes new (#362): a cue that is on no beat of the grid asked instead
// stays where it is. One that cannot be looked for settles it as unreadable.
std::vector<OldGrid> oldGridsOf(const std::vector<const PlaylistFile *> &files, const fs::path &root,
                                const QString &enginePath, const application::CancellationToken &cancel)
{
    std::vector<OldGrid> grids(files.size());
    std::vector<std::string> engineIds;
    for (std::size_t i = 0; i < files.size(); ++i) {
        cancel.throwIfCancelled();
        bool settled = false;
        for (const auto &analysisFile : files[i]->analysisFiles) {
            const fs::path dat = root / pathFromUtf8(analysisFile.datPath.substr(1));
            std::error_code ec;
            // status() gives an error for a missing file too: its type tells.
            const fs::file_type type = fs::status(infrastructure::longPathSafe(dat), ec).type();
            if (type == fs::file_type::none || type == fs::file_type::unknown) {
                // Not told whether it is there: not the same as not there.
                grids[i].unreadable = true;
                settled = true;
                break;
            }
            if (type != fs::file_type::regular) {
                continue;
            }
            OldGrid read = oldGridOfDat(infrastructure::longPathSafe(dat));
            if (read.beats.size() >= 2) {
                read.datDamaged = grids[i].datDamaged;
                grids[i] = std::move(read);
                settled = true;
                break;
            }
            grids[i].datDamaged = grids[i].datDamaged || read.unreadable;
        }
        if (!settled && !files[i]->engineId.empty() && !enginePath.isEmpty()) {
            grids[i].fromEngine = true;
            engineIds.push_back(files[i]->engineId);
        }
    }
    if (engineIds.empty()) {
        return grids;
    }
    std::string error;
    std::vector<std::string> unreadable;
    const auto engineGrids = infrastructure::engine::readBeatGrids(
        enginePath.toStdString(), engineIds, [&cancel] { return cancel.cancelled(); }, &error, &unreadable);
    cancel.throwIfCancelled();
    // An error that names no track is about the whole library.
    const bool noneRead = !error.empty() && unreadable.empty();
    const std::set<std::string> unreadableIds(unreadable.begin(), unreadable.end());
    for (std::size_t i = 0; i < files.size(); ++i) {
        if (!grids[i].fromEngine) {
            continue;
        }
        if (const auto read = engineGrids.find(files[i]->engineId); read != engineGrids.end()) {
            grids[i].beats.reserve(read->second.size());
            for (const domain::Beat &beat : read->second) {
                grids[i].beats.push_back(beat.timeMs);
            }
        } else {
            grids[i].unreadable = noneRead || unreadableIds.count(files[i]->engineId) > 0;
        }
    }
    return grids;
}

// Finds each file that nothing is there for by its rows' name, and that has
// an accent of its name in another form (#622). Engine's cues of an MP3 were
// read by the rows' name, so without its lead-in, 25 to 51 ms from where they
// are (#50): they are read again as the save will read them.
void findByOtherAccentForm(std::map<std::string, PlaylistFile> &files, const fs::path &root, const QString &enginePath)
{
    std::map<std::string, std::string> stored;  // by the key of `files`
    for (auto &[key, file] : files) {
        const bool sizeKnown = !file.recordedSizes.empty();
        const KeptAudioFile found = keptAudioFile(file.filePath, sizeKnown ? file.recordedSizes.front() : 0, pathToUtf8(root));
        if (!found.file.empty() && found.file != file.filePath) {
            // Nothing but the size tells that it is the song the rows mean.
            if (!sizeKnown) {
                file.otherFormUnsure = true;
                continue;
            }
            file.storedAs = found.file;
            if (!file.engineRows.empty()) {
                stored.emplace(key, found.file);
            }
        }
    }
    if (stored.empty() || enginePath.isEmpty()) {
        return;
    }
    infrastructure::engine::LibdjinteropEngineReader reader(enginePath.toStdString());
    // Of these alone: no other song is opened, and no other row used.
    reader.setLeadInSource([&stored](const std::string &name) -> std::optional<domain::Mp3LeadIn> {
        const auto it = stored.find(application::normalizedPathKey(name));
        return it != stored.end() ? infrastructure::audio::readMp3LeadIn(it->second) : std::nullopt;
    });
    reader.setSampleRateSource([&stored](const std::string &name) -> std::optional<double> {
        const auto it = stored.find(application::normalizedPathKey(name));
        const auto rate = it != stored.end() ? infrastructure::audio::sampleRateOfTrack(it->second) : std::nullopt;
        return rate ? std::optional<double>(*rate) : std::nullopt;
    });
    std::map<std::string, domain::Track> rows;
    for (domain::Track &row : reader.readAll()) {
        if (stored.contains(application::normalizedPathKey(row.filePath))) {
            rows.insert_or_assign(row.sourceId, std::move(row));
        }
    }
    for (const auto &[key, name] : stored) {
        PlaylistFile &file = files.at(key);
        for (auto &row : file.engineRows) {
            const auto now = rows.find(row.id);
            if (now == rows.end()) {
                continue;
            }
            row.cues = now->second.cues;
            row.writeShiftMs = now->second.engineCueWriteShiftMs;
            if (file.cuesFromEngine && row.id == file.engineId) {
                file.cues = row.cues;
            }
        }
    }
}

// Whether the save leaves a library's analysis files as they are because the
// .DAT its row names is not there and cannot be made (isUsualAnalysisPath()).
bool datNotToBeMade(const std::string &datPath, const fs::path &root)
{
    std::error_code ec;
    return !infrastructure::rekordbox::isUsualAnalysisPath(datPath)
        && !fs::is_regular_file(infrastructure::longPathSafe(root / pathFromUtf8(datPath.substr(1))), ec);
}

// Whether such a library holds cues: a new grid written to another library
// would leave those cue points off their beats (#288).
bool missingDatWithCues(const PlaylistFile &file, const fs::path &root)
{
    return std::any_of(file.analysisFiles.begin(), file.analysisFiles.end(), [&](const auto &analysisFile) {
        const auto holds = file.libraryHoldsCues.find(analysisFile.library);
        return holds != file.libraryHoldsCues.end() && holds->second && datNotToBeMade(analysisFile.datPath, root);
    });
}

// What stands in the way of mending a track's damaged analysis files at the
// save (#362).
struct AnalysisFilesNow
{
    // One is there, or may be, and cannot be read whole: not the same as
    // damaged, and nothing to write over unasked.
    bool unread = false;
    // And each such one is a file, which can be set aside.
    bool unreadAreFiles = true;
    // An .EXT is not there beside a sound .DAT: it stays missing (#149).
    bool extMissing = false;
};

AnalysisFilesNow analysisFilesNow(const PlaylistFile &file, const fs::path &root)
{
    AnalysisFilesNow now;
    for (const auto &analysisFile : file.analysisFiles) {
        const fs::path dat = root / pathFromUtf8(analysisFile.datPath.substr(1));
        const auto read = [&now](const fs::path &path) -> std::optional<std::string> {
            std::error_code ec;
            const fs::file_type type = fs::status(infrastructure::longPathSafe(path), ec).type();
            if (type == fs::file_type::not_found) {
                return std::nullopt;
            }
            auto bytes = type == fs::file_type::regular ? infrastructure::readWholeFile(path) : std::nullopt;
            now.unread = now.unread || !bytes;
            now.unreadAreFiles = now.unreadAreFiles && (bytes || type == fs::file_type::regular);
            return bytes;
        };
        const auto datBytes = read(dat);
        const auto extBytes = read(fs::path(dat).replace_extension("EXT"));
        read(fs::path(dat).replace_extension("2EX"));
        now.extMissing = now.extMissing
            || (!extBytes && datBytes && infrastructure::rekordbox::foundAnlz(*datBytes).sound.has_value());
    }
    return now;
}

// Why its cue points could not be read, with what to do next: the hints the
// pages give (unread_cues_text.hpp, #288).
std::string unreadCuesWhy(const PlaylistFile &file)
{
    if (file.cuesUnreadDamaged && !file.cuesUnreadDamagedEngineOnly) {
        // Another library's missing file has its own way back.
        return "its cue points could not be read. " + restoreMetadataBringsCuesBack().toStdString()
               + (file.cuesUnreadMissing ? " " + exportFromRekordboxAgainBringsThemBack().toStdString() : std::string());
    }
    const std::string missing = "its analysis file is missing. " + exportFromRekordboxAgainBringsThemBack().toStdString();
    if (file.cuesUnreadDamaged) {
        // Seabass has no way back for Engine's own damaged list, but a
        // missing rekordbox file beside it still has one.
        if (file.cuesUnreadMissing) {
            return "its cue points could not be read, and its analysis file is missing. "
                   + exportFromRekordboxAgainBringsThemBack().toStdString();
        }
        return "its cue points could not be read.";
    }
    return missing;
}

// prepareReanalysis()'s work, on its bar.
PreparedReanalysis prepareReanalysisOn(const ReanalysisRequest &request, const application::CancellationToken &cancel,
                                       ImportBar &bar);

}  // namespace

PreparedReanalysis prepareReanalysis(const ReanalysisRequest &request, const application::CancellationToken &cancel,
                                     const ImportProgressSink &progress)
{
    // One bar from the request to what is staged (ImportBar); planned
    // once the files to analyse are known.
    ImportBar bar(progress);
    bar.report({ImportProgress::Step::Stick, 0, 0, {}, {}});
    PreparedReanalysis prepared = prepareReanalysisOn(request, cancel, bar);
    bar.end(prepared.refusal.empty() ? ImportProgress::Step::Analysis : ImportProgress::Step::Stick);
    return prepared;
}

namespace
{

PreparedReanalysis prepareReanalysisOn(const ReanalysisRequest &request, const application::CancellationToken &cancel,
                                       ImportBar &bar)
{
    PreparedReanalysis prepared;
    const std::string libraryPath =
        request.rekordboxPath.isEmpty() ? request.enginePath.toStdString() : request.rekordboxPath.toStdString();
    if (libraryPath.empty()) {
        prepared.refusal = "There is no stick to analyse tracks on.";
        return prepared;
    }
    const fs::path root = pathFromUtf8(libraryPath).parent_path();
    application::NullProgressReporter quiet;
    const StickCatalogRead read = readAllStickCatalogs(libraryPath, quiet, cancel);
    if (!read.failed.empty()) {
        std::string names;
        for (const std::string &name : read.failed) {
            names += (names.empty() ? "" : ", ") + name;
        }
        prepared.refusal = "This stick has a library that could not be read (" + names
                           + "). A track's analysis belongs in every library of a stick, so nothing is analysed.";
        return prepared;
    }
    QString pioneerRoot;
    QString enginePath;
    for (const std::string &format : read.catalogs.present()) {
        const QString path = QString::fromStdString(catalogPathForFormat(libraryPath, format));
        (format == "engine" ? enginePath : pioneerRoot) = path;
    }

    // The playlist's files in its order, each once: the first library
    // that lists the playlist gives the order, the others add what it
    // lacks at the end. With no playlist named (All tracks), every row of
    // every library, each file once however many playlists hold it. With
    // one track named, that file's rows, wherever they are listed.
    const std::pair<const char *, const std::optional<std::vector<domain::Track>> *> byLibrary[] = {
        {"rekordbox", &read.catalogs.rekordbox}, {"onelibrary", &read.catalogs.oneLibrary}, {"engine", &read.catalogs.engine}};
    std::vector<std::string> order;
    std::map<std::string, PlaylistFile> files;
    // For telling two spellings of a path apart.
    RowOwners whose;
    infrastructure::paths::FolderNames &folders = whose.ask.folders;
    // Listed too, but of almost the same name as one of `files` (#479).
    std::set<std::string> twins;
    // One track asked for: decided by the request, never by its key, so a
    // path that normalises to nothing is refused and never read as "All tracks".
    const bool oneTrack = !request.filePath.empty();
    const std::string oneFile = oneTrack ? application::normalizedPathKey(request.filePath) : std::string();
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
    if (!oneTrack && !request.playlist.empty() && choice.unsure()) {
        prepared.refusal = "The libraries on this stick have different playlists that read \"" + request.playlist
            + "\", and Seabass cannot tell which one is meant, so nothing is analysed. Rename one of them.";
        return prepared;
    }
    for (const auto &[library, catalog] : byLibrary) {
        if (!*catalog) {
            continue;
        }
        std::multimap<int, const domain::Track *> listed;
        for (const domain::Track &row : **catalog) {
            if (oneTrack) {
                if (!oneFile.empty() && !row.filePath.empty() && application::normalizedPathKey(row.filePath) == oneFile
                    && whose.isRowOf(row.filePath, request.filePath).value_or(false)) {
                    listed.emplace(0, &row);
                }
                continue;
            }
            if (request.playlist.empty()) {
                if (!row.filePath.empty()) {
                    listed.emplace(0, &row);
                }
                continue;
            }
            for (const auto &membership : row.playlists) {
                if (choice.holds(membership) && !row.filePath.empty()) {
                    listed.emplace(membership.position, &row);
                }
            }
        }
        for (const auto &[position, row] : listed) {
            const std::string key = application::normalizedPathKey(row->filePath);
            if (files.emplace(key, PlaylistFile{row->filePath, row->title, row->artist, {}, false, {}, false}).second) {
                order.push_back(key);
            } else if (!whose.isRowOf(row->filePath, files.at(key).filePath).value_or(false)) {
                twins.insert(row->filePath);
            }
        }
    }
    if (oneTrack && order.empty()) {
        prepared.refusal = "This track is in no library on the stick, so there is nothing of it to analyse again.";
        return prepared;
    }
    if (!request.onlyFiles.empty()) {
        std::set<std::string> only;
        for (const std::string &file : request.onlyFiles) {
            const std::string key = application::normalizedPathKey(file);
            if (only.insert(key).second && !files.contains(key)) {
                prepared.leftAlone.push_back({file, "is no longer in any library on the stick"});
            }
        }
        std::erase_if(order, [&](const std::string &key) { return !only.contains(key); });
        std::erase_if(files, [&](const auto &file) { return !only.contains(file.first); });
    }
    // The files are gathered by key here, so one at a time.
    for (const std::string &twin : twins) {
        if (files.contains(application::normalizedPathKey(twin))) {
            prepared.leftAlone.push_back({twin, "has almost the same name as another track here. Analyse this one again "
                                                "on its own"});
        }
    }
    prepared.tracks = static_cast<int>(order.size());
    // OneLibrary's cue table, read once and only for a row whose .EXT is
    // gone: what it lists is then in no file that could be moved.
    std::optional<infrastructure::onelibrary::OneLibraryCueTables> cueTables;
    const auto cueTableHasCues = [&](const std::string &contentId) {
        try {
            if (!cueTables) {
                cueTables.emplace(pioneerRoot.toStdString());
            }
            return !cueTables->of(std::stoll(contentId)).empty();
        } catch (const std::exception &) {
            return true;
        }
    };
    // Every row of those files, in every library: what each has to replace.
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
            // With the .EXT gone the reader looks no further.
            const bool cuesMayBeInMissingFile =
                row.cueFileMissing && !row.analysisFile.empty()
                && (mayHoldCues(infrastructure::longPathSafe(root / pathFromUtf8(row.analysisFile.substr(1))))
                    || (std::string(library) == "onelibrary" && cueTableHasCues(row.sourceId)));
            if (row.cuesDamaged || cuesMayBeInMissingFile) {
                file->second.cuesUnread = true;
                if (cuesMayBeInMissingFile) {
                    file->second.cuesUnreadMissing = true;
                }
                if (row.cuesDamaged) {
                    file->second.cuesUnreadDamaged = true;
                    file->second.cuesUnreadDamagedEngineOnly =
                        file->second.cuesUnreadDamagedEngineOnly && std::string(library) == "engine";
                }
            }
            file->second.hasCues = file->second.hasCues || file->second.cuesUnread || !row.cues.empty();
            if (!row.artworkPath.empty()) {
                file->second.artworkPaths.emplace(library, row.artworkPath);
            }
            // emplace keeps the first row of a library when it lists the file twice.
            file->second.sourceIds.emplace(library, row.sourceId);
            if (!row.cues.empty()) {
                file->second.libraryHoldsCues[QString::fromLatin1(library)] = true;
            }
            if (std::string(library) == "engine") {
                file->second.inEngine = true;
                file->second.engineRows.push_back({row.sourceId, row.cues, row.engineCueWriteShiftMs});
                if (file->second.engineId.empty()) {
                    file->second.engineId = row.sourceId;
                }
            } else if (!row.analysisFile.empty()) {
                file->second.analysisFiles.push_back({QString::fromLatin1(library), row.analysisFile});
            } else {
                file->second.pioneerNamesNoFile = true;
            }
            if (!file->second.cues) {
                file->second.cues = row.cues;
                file->second.cuesFromEngine = std::string(library) == "engine";
                file->second.bpm = row.bpm;
            }
            if (row.catalogFileBytes > 0) {
                file->second.recordedSizes.push_back(row.catalogFileBytes);
            }
        }
    }

    for (auto &[key, file] : files) {
        std::erase_if(file.notTold, [&](const std::string &library) { return surely[key].contains(library); });
    }

    findByOtherAccentForm(files, root, enginePath);

    // Every row of rekordbox's libraries by the analysis file it names, once
    // for the request from the rows read (#176).
    const RowsByAnalysisFile rowsByFile = rowsByAnalysisFile(read.catalogs.rekordbox, read.catalogs.oneLibrary);

    // The stick's analysis ledger: what Seabass said of each track's audio
    // when it last wrote an analysis of it. A track it records as
    // unreadable from some point had its analysis made from the readable
    // part, so analysing it again loses nothing when the audio now decodes
    // unreadable from that point or later (#191). One that cannot be read
    // says nothing: those tracks stay as they are.
    std::string ledgerError;
    const infrastructure::local::AnalysisLedger ledger = infrastructure::local::readAnalysisLedger(root, &ledgerError);

    // The ones whose audio is there, as the libraries describe it.
    std::vector<std::string> toAnalyse;
    std::vector<const PlaylistFile *> analysing;
    for (const std::string &key : order) {
        cancel.throwIfCancelled();
        const PlaylistFile &file = files.at(key);
        if (!file.notTold.empty()) {
            prepared.leftAlone.push_back({file.filePath, rowNotToldReason(file.notTold, QStringLiteral("analyse it again"))});
            continue;
        }
        std::error_code ec;
        const fs::path audio = infrastructure::longPathSafe(pathFromUtf8(file.audio()));
        if (!fs::is_regular_file(audio, ec)) {
            prepared.leftAlone.push_back(
                {file.filePath, file.otherFormUnsure
                                    ? "is not on the stick under this name. A file is there whose name has an accent written "
                                      "another way, but no library records the size to tell whether it is this track. Library "
                                      "Health shows both names"
                                    : "is not on the stick"});
            continue;
        }
        // A file of another size than its rows record is not the file
        // they describe: its length, its MP3 frame count (PVBR) and its
        // size would all be the old file's beside a new analysis. Importing
        // it again is the way to give it rows of its own.
        const std::uintmax_t size = fs::file_size(audio, ec);
        bool otherFile = static_cast<bool>(ec);
        for (const std::uint64_t recorded : file.recordedSizes) {
            otherFile = otherFile || recorded != static_cast<std::uint64_t>(size);
        }
        if (otherFile) {
            prepared.leftAlone.push_back({file.filePath, "is not the file its rows describe (another size)"});
            continue;
        }
        // A .DAT that is not there is made (#362), unless its row names a
        // place analysis files are not in: that library is left as it is
        // (the change asks again at the save).
        bool anyDat = false;
        for (const auto &analysisFile : file.analysisFiles) {
            anyDat = anyDat || !datNotToBeMade(analysisFile.datPath, root);
        }
        if (!anyDat && !file.inEngine) {
            prepared.leftAlone.push_back(
                {file.filePath, file.pioneerNamesNoFile
                                    ? "has no analysis files in the Pioneer libraries (rekordbox and Device Library Plus), "
                                      "and Analyse again cannot make them. Import the track again to give it files"
                                    : "has no analysis in any library on the stick to replace"});
            continue;
        }
        // A row of another audio file naming one of its analysis files: that
        // track's grid and waveform would change with this one's, and the
        // save leaves such a track alone (ReanalyseTrackChange, #162). Said
        // here, before its audio is analysed, so nobody waits for an
        // analysis the save refuses; the save asks again, for a row made
        // since.
        {
            // Only the sets the save will write, by its own rule
            // (ReanalyseTrackChange::apply()): a library one of whose .DAT
            // files cannot be made keeps all its files as they are, so a set
            // of it is never written and no other track's row on it counts.
            std::map<QString, bool> libraryTakesIt;
            for (const auto &analysisFile : file.analysisFiles) {
                auto taken = libraryTakesIt.emplace(analysisFile.library, true).first;
                taken->second = taken->second && !datNotToBeMade(analysisFile.datPath, root);
            }
            std::vector<std::string> datPaths;
            for (const auto &analysisFile : file.analysisFiles) {
                if (libraryTakesIt[analysisFile.library]) {
                    datPaths.push_back(analysisFile.datPath);
                }
            }
            if (const std::string shared =
                    sharedWithAnotherTrack(datPaths, file.filePath, rowsByFile, folders, "analysing it again");
                !shared.empty()) {
                prepared.leftAlone.push_back({file.filePath, shared});
                continue;
            }
        }
        toAnalyse.push_back(file.audio());
        analysing.push_back(&file);
    }

    // The grids the cues sit on now, before the analysis: a save that
    // meets this read is noticed, one that meets the analysis is not.
    // A track whose grid cannot be read would get a new one with its cues
    // left behind, and so would one whose cues cannot be read; one without
    // cues loses nothing. Not so where rekordbox's analysis files are
    // damaged or missing: the save makes them new and puts the cues back
    // that are left, where they are in the music (#362), so those tracks
    // are analysed. Left out are still: damage in Engine's own row, a file
    // whose bytes do not come, and an .EXT that is gone with cues to move.
    std::vector<OldGrid> oldGrids = oldGridsOf(analysing, root, enginePath, cancel);
    {
        std::size_t kept = 0;
        for (std::size_t i = 0; i < analysing.size(); ++i) {
            const bool datGone = missingDatWithCues(*analysing[i], root);
            const bool gridUnread = oldGrids[i].unreadable && analysing[i]->hasCues;
            bool leave = datGone;
            bool onlyUnread = false;
            if (!leave) {
                // Asked of every track: the save would leave one alone for
                // a file that cannot be read whether it has cues or not.
                cancel.throwIfCancelled();
                const AnalysisFilesNow now = analysisFilesNow(*analysing[i], root);
                leave = (gridUnread && oldGrids[i].fromEngine)
                    || (analysing[i]->cuesUnreadDamaged && analysing[i]->cuesUnreadDamagedEngineOnly)
                    || (analysing[i]->cuesUnreadMissing && now.extMissing);
                onlyUnread = !leave && now.unread && now.unreadAreFiles;
                leave = leave || (now.unread && !(now.unreadAreFiles && request.replaceUnreadable));
            }
            if (leave) {
                std::string why;
                if (onlyUnread) {
                    why = "its analysis file cannot be read.";
                    prepared.unreadable.push_back(analysing[i]->filePath);
                } else if (gridUnread || (oldGrids[i].datDamaged && !analysing[i]->cuesUnread)) {
                    why = "the beat grid its cue points were set on could not be read.";
                } else if (analysing[i]->cuesUnread) {
                    why = unreadCuesWhy(*analysing[i]);
                } else {
                    why = "its analysis file is missing, so its cue points cannot follow a new grid. "
                          + exportFromRekordboxAgainBringsThemBack().toStdString();
                }
                // The other reasons say it themselves.
                const bool exportAgain = onlyUnread || (oldGrids[i].datDamaged && !analysing[i]->cuesUnread);
                prepared.leftAlone.push_back({analysing[i]->filePath, std::move(why)});
                prepared.leftAlone.back().exportAgain = exportAgain;
                continue;
            }
            if (kept != i) {
                toAnalyse[kept] = std::move(toAnalyse[i]);
                analysing[kept] = analysing[i];
                oldGrids[kept] = std::move(oldGrids[i]);
            }
            ++kept;
        }
        toAnalyse.resize(kept);
        analysing.resize(kept);
        oldGrids.resize(kept);
    }

    std::uint64_t bytes = 0;
    for (const std::string &file : toAnalyse) {
        std::error_code ec;
        const std::uintmax_t size = fs::file_size(infrastructure::longPathSafe(pathFromUtf8(file)), ec);
        bytes += ec ? 0 : static_cast<std::uint64_t>(size);
    }
    bar.plan({{ImportProgress::Step::Stick, ImportBar::StickUnits},
              {ImportProgress::Step::Analysis, ImportBar::analysisUnits(bytes, toAnalyse.size())}});
    const std::vector<std::shared_ptr<const ImportAnalysis>> made =
        analyseFiles(toAnalyse, request.analyser, request.analysisJobs, cancel, bar.sink());
    for (std::size_t i = 0; i < made.size(); ++i) {
        const PlaylistFile &file = *analysing[i];
        if (!made[i]) {
            prepared.leftAlone.push_back({file.filePath, "could not be decoded"});
            continue;
        }
        // Audio that cannot be read to its end now: an analysis of the part
        // that can would put a shorter grid and waveform in the place of
        // the one the track has, which may cover the whole track.
        // Left as it is, before anything is staged. Damage the audio goes
        // on after is analysed, and said, as on import. Not left as it is
        // when the ledger already records the track as unreadable from a
        // point at or before this one: its analysis was itself made from
        // the readable part, so a new one loses nothing (#191).
        if (made[i]->damagedAudio && made[i]->damagedAudio->unreadableFromSeconds) {
            bool alreadyPartial = false;
            if (const std::string key = analysisLedgerKeyOf(file.filePath, pathToUtf8(root)); !key.empty()) {
                const auto entry = ledger.find(key);
                std::error_code ec;
                const std::uintmax_t sizeNow =
                    fs::file_size(infrastructure::longPathSafe(pathFromUtf8(file.audio())), ec);
                if (entry != ledger.end() && !ec && entry->second.fileSize == static_cast<std::uint64_t>(sizeNow)) {
                    if (const std::optional<DamagedAudio> said = damagedAudioFromLedgerField(entry->second.damagedAudio)) {
                        alreadyPartial = said->unreadableFromSeconds.has_value()
                                         && *said->unreadableFromSeconds <= *made[i]->damagedAudio->unreadableFromSeconds;
                    }
                }
            }
            if (!alreadyPartial) {
                prepared.leftAlone.push_back({file.filePath, damagedAudioLeftAsItWas(*made[i]->damagedAudio)});
                continue;
            }
        }
        if (made[i]->beats.empty()) {
            prepared.leftAlone.push_back({file.filePath, "the analysis found no beat grid"});
            continue;
        }
        // An MP3 whose lead-in cannot be read: the grid has no known place
        // on rekordbox's timeline, and a grid half a frame off is worse
        // than the one the track has.
        const std::optional<double> offset = infrastructure::audio::cueTimelineOffsetMs(file.audio());
        if (!offset) {
            prepared.leftAlone.push_back({file.filePath, "its MP3 lead-in could not be read"});
            continue;
        }
        // The file's own spelling below the stick, which PPTH in the
        // analysis files written for it takes: from the strings, as the
        // row spells it, not the disk's letters (#180).
        const std::optional<std::string> below = infrastructure::paths::spellingBelowStickRoot(pathToUtf8(root),
                                                                                                 file.filePath);
        if (!below) {
            prepared.leftAlone.push_back({file.filePath, "is not under the stick's root"});
            continue;
        }
        const std::string &stickPath = *below;
        const QString title = QString::fromStdString(file.title);
        auto change = std::make_shared<ReanalyseTrackChange>(
            file.filePath, stickPath, pathToQString(root), pioneerRoot, enginePath, file.analysisFiles, made[i],
            made[i]->key, title, QString::fromStdString(file.artist),
            static_cast<int>(made.size()));
        change->setReplacesUnreadable(request.replaceUnreadable);
        change->setLibraryRows(file.artworkPaths, file.sourceIds);
        // What the cues on the old grid would do on the new one, for the
        // review: both grids as the save will see them.
        ReanalyseTrackChange::CueReview review;
        review.oldBeats = std::move(oldGrids[i].beats);
        if (oldGrids[i].fromEngine) {
            for (double &beat : review.oldBeats) {
                beat += *offset;
            }
        }
        for (const domain::Beat &beat : rekordboxAnalysisFilesFor(*made[i], file.audio(), stickPath, 0.0).beats) {
            review.newBeats.push_back(beat.timeMs);
        }
        // Cues that were read only in part are not offered to move: the save
        // leaves them, every library's, where they are.
        review.cues = file.cuesUnread ? std::vector<domain::CuePoint>{}
                                      : file.cues.value_or(std::vector<domain::CuePoint>{});
        review.plan = application::planCueGridMoves(review.cues, review.oldBeats, review.newBeats);
        review.waveformOffsetMs = *offset;
        review.oldBpm = file.bpm;
        review.setEngineRows(file.engineRows);
        const bool onTheirOwn = application::cuesFollowOnTheirOwn(review.following(), request.cueFollowThresholdMs);
        change->setCueReview(std::move(review));
        change->setMoveCuesByThreshold(onTheirOwn, request.cueFollowThresholdMs);
        prepared.changes.push_back(std::move(change));
    }
    // The tracks analysed again whose rekordbox rows name no analysis file: Engine's row takes the new
    // analysis and theirs stay as they are, which the result says (#153).
    for (const auto &change : prepared.changes) {
        const auto found = files.find(application::normalizedPathKey(change->audioFile()));
        if (found != files.end() && found->second.pioneerNamesNoFile) {
            prepared.pioneerWithoutFiles.push_back(change->audioFile());
        }
    }
    return prepared;
}

}  // namespace

}  // namespace seabass::gui
