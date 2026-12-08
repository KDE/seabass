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

#include "application/path_key.hpp"
#include "application/ports/progress_reporter.hpp"
#include "domain/mp3_lead_in.hpp"
#include "gui/edit/changes/analysis_ledger_record.hpp"
#include "gui/edit/changes/change_helpers.hpp"
#include "gui/edit/damaged_audio.hpp"
#include "gui/qt_path.hpp"
#include "gui/stick_catalogs.hpp"
#include "infrastructure/audio/playback_timeline.hpp"
#include "infrastructure/engine/libdjinterop_beat_grid_reader.hpp"
#include "infrastructure/local/analysis_ledger_file.hpp"
#include "infrastructure/rekordbox/anlz_analysis_merge.hpp"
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
    // The analysis files its rows name, by library.
    std::vector<ReanalyseTrackChange::AnalysisFileOf> analysisFiles;
    bool inEngine = false;
    std::string engineId;
    // Engine's rows of the file, each with the cues it holds now.
    std::vector<ReanalyseTrackChange::CueReview::EngineRowCues> engineRows;
    // A library holds cues that could not be read: what only Engine has
    // cannot be told.
    bool cuesDamaged = false;
    // A library holds cues for the file, or some that could not be read.
    bool hasCues = false;
    // The cues the review shows, from the first library that lists the
    // file (rekordbox's, OneLibrary's, Engine's: all on rekordbox's
    // timeline as read), and its tempo.
    std::optional<std::vector<domain::CuePoint>> cues;
    double bpm = 0.0;
    // The file's size as each row that records one has it (export.pdb,
    // Engine; OneLibrary's reader gives none).
    std::vector<std::uint64_t> recordedSizes;
};

// A track's grid before the new analysis. Unreadable is not the same as
// having none (no beats): cues may sit on a grid that cannot be read.
struct OldGrid
{
    std::vector<double> beats;
    // Engine's own timeline: the file's offset is still to be added.
    bool fromEngine = false;
    bool unreadable = false;
    // Unreadable because Engine's library was locked, which a second
    // try may get past; not because the grid is damaged.
    bool busy = false;
};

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
            grid.unreadable = pqtz != anlz.sections.end()
                              && (pqtz->rawBytes.size() < 24 || pqtz->rawBytes.compare(20, 4, std::string(4, '\0')) != 0);
        }
    } catch (const std::exception &) {
        grid.unreadable = true;
    }
    return grid;
}

// The old grids of `files`, in their order: the first .DAT that a rekordbox
// library names, that is there and holds beats, else Engine's, its library
// opened once. A .DAT that is read and empty gives the next one, then
// Engine, its turn: cues may sit on Engine's grid. One that cannot be read,
// or looked for, settles it as unreadable.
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
            const bool there = fs::is_regular_file(infrastructure::longPathSafe(dat), ec);
            if (ec) {
                // Not told whether it is there: not the same as not there.
                grids[i].unreadable = true;
                settled = true;
                break;
            }
            if (!there) {
                continue;
            }
            OldGrid read = oldGridOfDat(infrastructure::longPathSafe(dat));
            if (read.unreadable || !read.beats.empty()) {
                grids[i] = std::move(read);
                settled = true;
                break;
            }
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
            // A lock names the tracks it stopped and says why; damage
            // names a track and says nothing of the library.
            grids[i].busy = grids[i].unreadable && !error.empty() && !unreadable.empty();
        }
    }
    return grids;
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
    // every library, each file once however many playlists hold it.
    const std::pair<const char *, const std::optional<std::vector<domain::Track>> *> byLibrary[] = {
        {"rekordbox", &read.catalogs.rekordbox}, {"onelibrary", &read.catalogs.oneLibrary}, {"engine", &read.catalogs.engine}};
    std::vector<std::string> order;
    std::map<std::string, PlaylistFile> files;
    for (const auto &[library, catalog] : byLibrary) {
        if (!*catalog) {
            continue;
        }
        std::multimap<int, const domain::Track *> listed;
        for (const domain::Track &row : **catalog) {
            if (request.playlist.empty()) {
                if (!row.filePath.empty()) {
                    listed.emplace(0, &row);
                }
                continue;
            }
            for (const auto &membership : row.playlists) {
                if (membership.name == request.playlist && !row.filePath.empty()) {
                    listed.emplace(membership.position, &row);
                }
            }
        }
        for (const auto &[position, row] : listed) {
            const std::string key = application::normalizedPathKey(row->filePath);
            if (files.emplace(key, PlaylistFile{row->filePath, row->title, row->artist, {}, false}).second) {
                order.push_back(key);
            }
        }
    }
    prepared.tracks = static_cast<int>(order.size());
    // Every row of those files, in every library: what each has to replace.
    for (const auto &[library, catalog] : byLibrary) {
        if (!*catalog) {
            continue;
        }
        for (const domain::Track &row : **catalog) {
            const auto file = files.find(application::normalizedPathKey(row.filePath));
            if (file == files.end()) {
                continue;
            }
            file->second.cuesDamaged = file->second.cuesDamaged || row.cuesDamaged;
            // Cues that could not be read (a damaged list, or the .EXT gone)
            // may be there: the track is treated as having some.
            file->second.hasCues = file->second.hasCues || row.cuesDamaged || row.cueFileMissing || !row.cues.empty();
            if (std::string(library) == "engine") {
                file->second.inEngine = true;
                file->second.engineRows.push_back({row.sourceId, row.cues, row.engineCueWriteShiftMs});
                if (file->second.engineId.empty()) {
                    file->second.engineId = row.sourceId;
                }
            } else if (!row.analysisFile.empty()) {
                file->second.analysisFiles.push_back({QString::fromLatin1(library), row.analysisFile});
            }
            if (!file->second.cues) {
                file->second.cues = row.cues;
                file->second.bpm = row.bpm;
            }
            if (row.catalogFileBytes > 0) {
                file->second.recordedSizes.push_back(row.catalogFileBytes);
            }
        }
    }

    // Every row of rekordbox's libraries by the analysis file it names, once
    // for the request from the rows read (#176), and the stick's folders as
    // listed, for telling two spellings of a path apart.
    const RowsByAnalysisFile rowsByFile = rowsByAnalysisFile(read.catalogs.rekordbox, read.catalogs.oneLibrary);
    infrastructure::paths::FolderNames folders;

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
        std::error_code ec;
        const fs::path audio = infrastructure::longPathSafe(pathFromUtf8(file.filePath));
        if (!fs::is_regular_file(audio, ec)) {
            prepared.leftAlone.push_back({file.filePath, "is not on the stick"});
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
        // A row whose .DAT is not there has no analysis to replace: that
        // library is left as it is (the change asks again at the save).
        bool anyDat = false;
        for (const auto &analysisFile : file.analysisFiles) {
            anyDat = anyDat
                     || fs::is_regular_file(infrastructure::longPathSafe(root / pathFromUtf8(analysisFile.datPath.substr(1))),
                                            ec);
        }
        if (!anyDat && !file.inEngine) {
            prepared.leftAlone.push_back({file.filePath, "has no analysis in any library on the stick to replace"});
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
            // files is not there keeps all its files as they are, so a set
            // of it is never written and no other track's row on it counts.
            std::map<QString, bool> libraryTakesIt;
            for (const auto &analysisFile : file.analysisFiles) {
                auto taken = libraryTakesIt.emplace(analysisFile.library, true).first;
                taken->second = taken->second
                                && fs::is_regular_file(infrastructure::longPathSafe(
                                                           root / pathFromUtf8(analysisFile.datPath.substr(1))),
                                                       ec);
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
        toAnalyse.push_back(file.filePath);
        analysing.push_back(&file);
    }

    // The grids the cues sit on now, before the analysis: a save that
    // meets this read is noticed, one that meets the analysis is not.
    // A track whose grid cannot be read would get a new one with its cues
    // left behind; one without cues loses nothing.
    std::vector<OldGrid> oldGrids = oldGridsOf(analysing, root, enginePath, cancel);
    {
        std::size_t kept = 0;
        for (std::size_t i = 0; i < analysing.size(); ++i) {
            if (oldGrids[i].unreadable && analysing[i]->hasCues) {
                prepared.leftAlone.push_back(
                    {analysing[i]->filePath,
                     oldGrids[i].busy ? "Engine's library was busy, so the beat grid its cue points were set on could not "
                                        "be read. Try again in a moment"
                                      : "the beat grid its cue points were set on could not be read"});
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
                    fs::file_size(infrastructure::longPathSafe(pathFromUtf8(file.filePath)), ec);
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
        const std::optional<double> offset = infrastructure::audio::cueTimelineOffsetMs(file.filePath);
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
        // What the cues on the old grid would do on the new one, for the
        // review: both grids as the save will see them.
        ReanalyseTrackChange::CueReview review;
        review.oldBeats = std::move(oldGrids[i].beats);
        if (oldGrids[i].fromEngine) {
            for (double &beat : review.oldBeats) {
                beat += *offset;
            }
        }
        for (const domain::Beat &beat : rekordboxAnalysisFilesFor(*made[i], file.filePath, stickPath, 0.0).beats) {
            review.newBeats.push_back(beat.timeMs);
        }
        review.cues = file.cues.value_or(std::vector<domain::CuePoint>{});
        review.plan = application::planCueGridMoves(review.cues, review.oldBeats, review.newBeats);
        review.waveformOffsetMs = *offset;
        review.oldBpm = file.bpm;
        if (!file.cuesDamaged) {
            review.setEngineRows(file.engineRows);
        }
        const bool onTheirOwn = application::cuesFollowOnTheirOwn(review.following(), request.cueFollowThresholdMs);
        change->setCueReview(std::move(review));
        change->setMoveCuesByThreshold(onTheirOwn, request.cueFollowThresholdMs);
        prepared.changes.push_back(std::move(change));
    }
    return prepared;
}

}  // namespace

}  // namespace seabass::gui
