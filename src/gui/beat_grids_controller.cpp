// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "domain/playlist_names.hpp"
#include "gui/beat_grids_controller.hpp"
#include "gui/product_names.hpp"
#include "gui/unsupported_schema.hpp"
#include "gui/track_analysis_cache.hpp"
#include "infrastructure/database_read_copy.hpp"

#include <QElapsedTimer>
#include <QLoggingCategory>
#include <QCryptographicHash>
#include <QTimer>

#include <algorithm>
#include <limits>
#include <cctype>
#include <cmath>
#include <filesystem>
#include <iterator>
#include <utility>

#include "application/path_key.hpp"
#include "application/phased_progress.hpp"
#include "application/ports/cancellation_token.hpp"
#include "application/use_cases/plan_engine_update.hpp"
#include "application/use_cases/sync_libraries.hpp"
#include "gui/beat_grid_display.hpp"
#include "gui/edit/changes/copy_analysis_change.hpp"
#include "gui/edit/edit_session_registry.hpp"
#include "gui/edit/library_edit_session.hpp"
#include "gui/library_catalog_cache.hpp"
#include "gui/local_file_url.hpp"
#include "gui/main_thread_shared.hpp"
#include "gui/metadata_row_text.hpp"
#include "gui/playlist_thumbnail_provider.hpp"
#include "gui/qt_progress_reporter.hpp"
#include "gui/stick_path.hpp"
#include "infrastructure/engine/libdjinterop_engine_cue_writer.hpp"
#include "infrastructure/engine/libdjinterop_waveform_reader.hpp"
#include "infrastructure/audio/mp3_lead_in_reader.hpp"
#ifdef SEABASS_HAVE_QT_AUDIO
#include "infrastructure/audio/qt_multimedia_detail_waveform.hpp"
#endif
#include "infrastructure/audio/playback_timeline.hpp"
#include "domain/matching_policy.hpp"
#include "domain/mp3_lead_in.hpp"
#include "infrastructure/engine/rekordbox_key_parser.hpp"
#include "infrastructure/local/beat_grid_ledger_file.hpp"
#include "infrastructure/local/analysis_file_facts.hpp"
#include "infrastructure/local/cached_sample_rates.hpp"
#include "infrastructure/local/kept_engine_analysis_file.hpp"
#include "infrastructure/local/rekordbox_analysis_source.hpp"
#include "infrastructure/media/filesystem_health.hpp"
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/anlz_path_index.hpp"
#include "infrastructure/rekordbox/rekordbox_waveform_reader.hpp"
#ifdef SEABASS_HAVE_TAGLIB
#include "infrastructure/audio/taglib_metadata_probe.hpp"
#endif

namespace seabass::gui
{

namespace fs = std::filesystem;

// --- the list of tracks ------------------------------------------------

int BeatGridTrackListModel::rowCount(const QModelIndex &parent) const
{
    return parent.isValid() ? 0 : static_cast<int>(m_rows.size());
}

QVariant BeatGridTrackListModel::data(const QModelIndex &index, int role) const
{
    if (!index.isValid() || index.row() < 0 || static_cast<size_t>(index.row()) >= m_rows.size()) {
        return {};
    }
    const Row &row = m_rows[static_cast<size_t>(index.row())];
    switch (role) {
    case RekordboxIdRole:
        return row.rekordboxId;
    case TitleRole:
        return row.title;
    case ArtistRole:
        return row.artist;
    case BpmRole:
        return row.bpm;
    case KeyNameRole:
        return row.keyName;
    case ArtworkUrlRole:
        return row.artworkUrl;
    case FallbackArtworkUrlRole:
        return row.fallbackArtworkUrl;
    case MatchedRole:
        return row.matched;
    case TickedRole:
        return row.ticked;
    case PendingRole:
        return row.pending;
    case GridStateRole:
        return row.gridState;
    case GridToneRole:
        return row.gridTone;
    case GridTipRole:
        return row.gridTip;
    case WaveformStateRole:
        return row.waveformState;
    case WaveformToneRole:
        return row.waveformTone;
    case WaveformTipRole:
        return row.waveformTip;
    case NoteRole:
        return row.note;
    case NoteToneRole:
        return row.noteTone;
    case StateRole:
        return stateOf(row).text;
    case StateToneRole:
        return stateOf(row).tone;
    case StateTipRole:
        return stateOf(row).tip;
    case ConflictRole:
        return row.conflict;
    case RestoreAnywayRole:
        return row.restoreAnyway;
    default:
        return {};
    }
}

QHash<int, QByteArray> BeatGridTrackListModel::roleNames() const
{
    return {
        {RekordboxIdRole, "rekordboxId"},
        {TitleRole, "title"},
        {ArtistRole, "artist"},
        {BpmRole, "bpm"},
        {KeyNameRole, "keyName"},
        {ArtworkUrlRole, "artworkUrl"},
        {FallbackArtworkUrlRole, "fallbackArtworkUrl"},
        {MatchedRole, "matched"},
        {TickedRole, "ticked"},
        {PendingRole, "pending"},
        {GridStateRole, "gridState"},
        {GridToneRole, "gridTone"},
        {GridTipRole, "gridTip"},
        {WaveformStateRole, "waveformState"},
        {WaveformToneRole, "waveformTone"},
        {WaveformTipRole, "waveformTip"},
        {NoteRole, "note"},
        {NoteToneRole, "noteTone"},
        {StateRole, "state"},
        {StateToneRole, "stateTone"},
        {StateTipRole, "stateTip"},
        {ConflictRole, "conflict"},
        {RestoreAnywayRole, "restoreAnyway"},
    };
}

void BeatGridTrackListModel::setRows(std::vector<Row> rows)
{
    const bool countMoved = rows.size() != m_rows.size();
    beginResetModel();
    m_rows = std::move(rows);
    endResetModel();
    if (countMoved) {
        emit countChanged();
    }
}

BeatGridTrackListModel::State BeatGridTrackListModel::stateOf(const Row &row)
{
    if (row.conflict) {
        return {QStringLiteral("Lists differ"), QStringLiteral("warn"), row.note};
    }
    if (!row.matched) {
        return {QStringLiteral("Not in %1").arg(productName(domain::product_names::kEngineDj)), QStringLiteral("muted"), row.note};
    }
    if (row.pending) {
        return {};
    }
    const auto rank = [](const QString &tone) {
        return tone == QLatin1String("danger") ? 3 : tone == QLatin1String("warn") ? 2 : tone == QLatin1String("good") ? 1 : 0;
    };
    const auto lowerFirst = [](QString text) {
        if (!text.isEmpty() && !text.startsWith(QLatin1String("Engine"))) {
            text[0] = text[0].toLower();
        }
        return text;
    };
    State state;
    const QString &grid = row.gridState;
    const QString &waveform = row.waveformState;
    const QString notChosen = QStringLiteral("Not chosen");
    const QString leftForPlayer = QStringLiteral("Left for the player");
    const QString leftAsItIs = QStringLiteral("Left as it is");
    if (grid == leftForPlayer || grid == leftAsItIs) {
        state = {grid, row.gridTone, {}};
    } else if (waveform == leftForPlayer || waveform == leftAsItIs) {
        state = {waveform, row.waveformTone, {}};
    } else if (grid == waveform || waveform.isEmpty() || waveform == QLatin1String("Stays with the grid")
        || waveform == notChosen) {
        state = {grid, row.gridTone, {}};
    } else if (grid.isEmpty() || grid == notChosen) {
        state = {waveform, row.waveformTone, {}};
    } else {
        // "Beat grid left out" already names what it is about.
        const QString named = grid.startsWith(QLatin1String("Beat grid ")) ? grid
                                                                           : QStringLiteral("Beat grid ") + lowerFirst(grid);
        state = {named + QStringLiteral(", waveform ") + lowerFirst(waveform),
                 rank(row.gridTone) >= rank(row.waveformTone) ? row.gridTone : row.waveformTone, {}};
    }
    QStringList tips;
    for (const QString &tip : {row.gridTip, row.waveformTip, row.note}) {
        if (!tip.isEmpty() && !tips.contains(tip)) {
            tips << tip;
        }
    }
    state.tip = tips.join(QLatin1Char('\n'));
    return state;
}

void BeatGridTrackListModel::refresh(const std::function<void(Row &)> &update, const QSet<QString> &rekordboxIds)
{
    for (size_t i = 0; i < m_rows.size(); ++i) {
        if (rekordboxIds.contains(m_rows[i].rekordboxId)) {
            update(m_rows[i]);
            emit dataChanged(index(static_cast<int>(i)), index(static_cast<int>(i)));
        }
    }
}

void BeatGridTrackListModel::refresh(const std::function<void(Row &)> &update)
{
    // One announcement for the run of rows between the first and the last
    // that changed: a tick moves one row, a batch of states a few dozen.
    int first = -1;
    int last = -1;
    for (size_t i = 0; i < m_rows.size(); ++i) {
        Row before = m_rows[i];
        update(m_rows[i]);
        const Row &after = m_rows[i];
        if (before.ticked != after.ticked || before.pending != after.pending || before.gridState != after.gridState
            || before.gridTip != after.gridTip || before.waveformState != after.waveformState
            || before.waveformTip != after.waveformTip || before.note != after.note
            || before.gridTone != after.gridTone || before.waveformTone != after.waveformTone
            || before.noteTone != after.noteTone) {
            if (first < 0) {
                first = static_cast<int>(i);
            }
            last = static_cast<int>(i);
        }
    }
    if (first >= 0) {
        emit dataChanged(index(first), index(last));
    }
}

QVariantMap BeatGridTrackListModel::get(int row) const
{
    if (row < 0 || static_cast<size_t>(row) >= m_rows.size()) {
        return {};
    }
    QVariantMap out;
    const QHash<int, QByteArray> names = roleNames();
    for (auto it = names.begin(); it != names.end(); ++it) {
        out.insert(QString::fromLatin1(it.value()), data(index(row), it.key()));
    }
    return out;
}

int BeatGridTrackListModel::indexOf(const QString &rekordboxId) const
{
    for (size_t i = 0; i < m_rows.size(); ++i) {
        if (m_rows[i].rekordboxId == rekordboxId) {
            return static_cast<int>(i);
        }
    }
    return -1;
}

bool BeatGridTrackState::canRestore() const
{
    using Outcome = application::EngineAnalysisRestoreResult::Outcome;
    return !failed && facts.kept == application::EngineAnalysisFacts::Kept::Kept && restore
        && (restore->outcome == Outcome::Restored || restore->outcome == Outcome::AlreadyEngines);
}

bool BeatGridTrackState::canRestoreAnyway() const
{
    using Outcome = application::EngineAnalysisRestoreResult::Outcome;
    return !failed && facts.kept == application::EngineAnalysisFacts::Kept::Kept && restore
        && (restore->outcome == Outcome::CuesOffBeat || restore->outcome == Outcome::CuesNotCompared);
}

bool BeatGridTrackState::canLetPlayerAnalyse() const
{
    // Marked, or a kept entry that cannot be read cleared.
    using Outcome = application::LetPlayerAnalyseResult::Outcome;
    return !failed
        && (letPlayer.outcome == Outcome::Marked
            || (letPlayer.outcome == Outcome::NotAnalysed && letPlayer.clearedDamagedEntry));
}

bool BeatGridTrackState::wouldWrite() const
{
    return !failed
        && (result.grid.outcome == application::BeatGridWriteResult::Outcome::Written
            || result.waveform == application::AnalysisImportResult::Waveform::Written);
}

// --- the work, on workers ------------------------------------------------

namespace
{

using Outcome = application::BeatGridWriteResult::Outcome;
using Waveform = application::AnalysisImportResult::Waveform;

// Runs on a worker thread and touches nothing of the controller. Reads
// both catalogs (through the shared cache, as Sync Cue Points does) and
// plans the copy the way the command line does.
std::shared_ptr<BeatGridLibrary> runLoad(const QString &rekordboxPath, const QString &enginePath,
                                         std::shared_ptr<QtProgressReporter> reporter,
                                         application::CancellationToken cancel)
{
    auto out = std::make_shared<BeatGridLibrary>();
    out->rekordboxPath = rekordboxPath;
    out->enginePath = enginePath;
    try {
        namespace paths = infrastructure::paths;
        const std::string rekordbox = rekordboxPath.toStdString();
        const std::string engine = enginePath.toStdString();
        if (rekordbox.empty() || engine.empty()) {
            out->error = QStringLiteral("Copying beat grids and waveforms needs a rekordbox export and an Engine "
                                        "library on the same stick.");
            return out;
        }
        // The ledger lives on one stick, and a track is keyed by its path
        // from that stick's root.
        const std::string stickRoot = paths::normalStickRootForCatalogPath(rekordbox);
        if (stickRoot != paths::normalStickRootForCatalogPath(engine)) {
            out->error = QStringLiteral("The rekordbox export and the ") + productName(domain::product_names::kEngineDjLibrary)
                + QStringLiteral(" are on different sticks, so nothing is copied between them here.");
            return out;
        }
        out->stickRoot = stickRoot;
        out->stickReadOnly = infrastructure::media::isMountedReadOnly(stickRoot);
        // Engine 1.x keeps m.db at the library's root and its analysis in
        // a shape the writer does not write.
        std::error_code ec;
        const fs::path library = pathFromUtf8(engine);
        if (!fs::is_regular_file(library / "Database2" / "m.db", ec) && fs::is_regular_file(library / "m.db", ec)) {
            out->engineTooOld = true;
            return out;
        }

        auto &cache = LibraryCatalogCache::instance();
        // One bar (#58): the reads the cache still has to make.
        std::optional<size_t> planned = 0;
        const auto addUnits = [&planned](std::optional<size_t> units) {
            if (planned && units) {
                *planned += *units;
            } else {
                planned = std::nullopt;
            }
        };
        addUnits(cache.plannedUnits("rekordbox", rekordbox, LibraryCatalogCache::Detail::Full, cancel));
        addUnits(cache.plannedUnits("engine", engine, LibraryCatalogCache::Detail::Full, cancel));
        // The players read their playlists from OneLibrary where the stick
        // has one, so the page shows them from there too (#338).
        const bool oneLibrary = infrastructure::onelibrary::OneLibraryCueWriter::existsFor(rekordbox);
        if (oneLibrary) {
            addUnits(cache.plannedUnits("onelibrary", rekordbox, LibraryCatalogCache::Detail::Tracks, cancel));
        }
        application::PhasedProgress progress(*reporter, "Reading the libraries", planned.value_or(0));

        // Full, as Sync Cue Points reads them: matching refuses to pair
        // two tracks of one name while either length is unknown.
        const auto rekordboxTracks = cache.tracksFor("rekordbox", rekordbox, LibraryCatalogCache::Detail::Full,
                                                     progress, cancel);
        auto engineTracks = cache.tracksFor("engine", engine, LibraryCatalogCache::Detail::Full, progress, cancel);
        // Streaming tracks (TIDAL) have no file on the stick.
        engineTracks.erase(std::remove_if(engineTracks.begin(), engineTracks.end(),
                                          [](const domain::Track &t) { return !t.streamingSource.empty(); }),
                           engineTracks.end());
        const std::vector<domain::Track> oneLibraryTracks =
            oneLibrary ? cache.tracksFor("onelibrary", rekordbox, LibraryCatalogCache::Detail::Tracks, progress, cancel)
                       : std::vector<domain::Track>();
        out->plan = application::planBeatGridCopy(rekordboxTracks, engineTracks, stickRoot,
                                                  &application::SyncLibraries::stickFiles());
        if (cancel.cancelled()) {
            throw application::OperationCancelled();
        }

        std::string ledgerError;
        infrastructure::local::readBeatGridLedger(pathFromUtf8(stickRoot), &ledgerError);
        out->ledgerError = QString::fromStdString(ledgerError);

        // Which analysis file is a track's, from one pass over export.pdb
        // rather than one per track asked about.
        try {
            out->anlzIndex = std::make_shared<const infrastructure::rekordbox::AnlzPathIndex>(rekordbox);
        } catch (const std::exception &) {
            // Each track then finds its file the slow way.
        }

        std::map<std::string, int> itemOf;
        for (size_t i = 0; i < out->plan.items.size(); ++i) {
            itemOf[out->plan.items[i].rekordboxTrackId] = static_cast<int>(i);
        }
        std::map<std::string, std::string> engineArt;
        std::map<std::string, const domain::Track *> engineById;
        for (const domain::Track &t : engineTracks) {
            if (!t.artworkPath.empty()) {
                engineArt[t.sourceId] = t.artworkPath;
            }
            engineById[t.sourceId] = &t;
        }
        // Every playlist goes by the name the picker has for it, two that
        // read the same by two (#324).
        domain::PlaylistNames playlistNames;
        playlistNames.count(rekordboxTracks);
        playlistNames.count(oneLibraryTracks);
        // A file's playlists in each catalog, by its path on the stick.
        // Where only one catalog lists a file in a playlist, that row is in
        // conflict there.
        const auto keyOf = [&stickRoot](const std::string &file) {
            const std::string relative = file.empty() ? std::string() : application::stickRelativePathOf(file, stickRoot);
            return relative.empty() ? std::string() : application::normalizedPathKey(relative);
        };
        std::map<std::string, std::set<std::string>> conflictsOf;
        if (oneLibrary) {
            std::map<std::string, std::set<std::string>> pdbListsOf;
            std::map<std::string, std::set<std::string>> oneLibraryListsOf;
            for (const domain::Track &t : rekordboxTracks) {
                const std::string key = keyOf(t.filePath);
                if (key.empty()) {
                    continue; // no path on the stick to compare by
                }
                auto &names = pdbListsOf[key];
                for (const auto &membership : t.playlists) {
                    names.insert(playlistNames.of(membership));
                }
            }
            for (const domain::Track &t : oneLibraryTracks) {
                const std::string key = keyOf(t.filePath);
                if (key.empty()) {
                    continue;
                }
                auto &names = oneLibraryListsOf[key];
                for (const auto &membership : t.playlists) {
                    names.insert(playlistNames.of(membership));
                }
            }
            const std::set<std::string> none;
            for (const domain::Track &t : rekordboxTracks) {
                const std::string key = keyOf(t.filePath);
                if (key.empty()) {
                    continue;
                }
                const auto listed = oneLibraryListsOf.find(key);
                const std::set<std::string> &inOneLibrary = listed == oneLibraryListsOf.end() ? none : listed->second;
                std::set<std::string> apart;
                std::set_symmetric_difference(pdbListsOf[key].begin(), pdbListsOf[key].end(), inOneLibrary.begin(),
                                              inOneLibrary.end(), std::inserter(apart, apart.end()));
                if (!apart.empty()) {
                    conflictsOf[t.sourceId] = std::move(apart);
                }
            }
        }
        std::map<std::string, std::vector<std::pair<int, std::string>>> members;
        out->tracks.reserve(rekordboxTracks.size());
        for (const domain::Track &t : rekordboxTracks) {
            BeatGridLibrary::Track track;
            track.rekordboxId = t.sourceId;
            track.title = t.title.empty() ? t.filename : t.title;
            track.artist = t.artist;
            track.bpm = t.bpm;
            track.key = t.key;
            track.artworkUrl = toLocalFileUrl(t.artworkPath);
            track.filePath = t.filePath;
            track.durationMs = t.durationSeconds > 0.0 ? t.durationSeconds * 1000.0 : 0.0;
            track.cues = t.cues;
            if (const auto apart = conflictsOf.find(t.sourceId); apart != conflictsOf.end()) {
                track.conflictIn = std::move(apart->second);
            }
            if (const auto item = itemOf.find(t.sourceId); item != itemOf.end()) {
                track.item = item->second;
                const std::string &engineTrackId = out->plan.items[static_cast<size_t>(item->second)].engineTrackId;
                if (const auto engineTrack = engineById.find(engineTrackId); engineTrack != engineById.end()) {
                    track.engineFilePath = engineTrack->second->filePath;
                    track.engineCues = engineTrack->second->cues;
                    track.engineBpm = engineTrack->second->bpm;
                    track.engineKey = engineTrack->second->key;
                }
                const auto art = engineArt.find(engineTrackId);
                if (art != engineArt.end()) {
                    track.fallbackArtworkUrl = toLocalFileUrl(art->second);
                }
            }
            out->trackIndex[t.sourceId] = out->tracks.size();
            for (const auto &membership : t.playlists) {
                members[playlistNames.of(membership)].emplace_back(membership.position, t.sourceId);
            }
            out->tracks.push_back(std::move(track));
        }
        if (oneLibrary) {
            // OneLibrary's playlists in its order, each entry as export.pdb's
            // row of the same file, or as OneLibrary's own row where
            // export.pdb has none (deleted or never written).
            // A file can have several export.pdb rows: an entry maps to the
            // one that is in the same playlist, so the file is listed once.
            std::map<std::string, std::vector<const domain::Track *>> pdbRowsOf;
            for (const domain::Track &t : rekordboxTracks) {
                if (const std::string key = keyOf(t.filePath); !key.empty()) {
                    pdbRowsOf[key].push_back(&t);
                }
            }
            const auto pdbRowIn = [&playlistNames](const std::vector<const domain::Track *> &rows, const std::string &playlist) {
                for (const domain::Track *row : rows) {
                    for (const auto &membership : row->playlists) {
                        if (playlistNames.of(membership) == playlist) {
                            return row->sourceId;
                        }
                    }
                }
                return rows.front()->sourceId;
            };
            std::map<std::string, std::vector<std::pair<int, std::string>>> listed;
            for (const domain::Track &t : oneLibraryTracks) {
                if (t.playlists.empty()) {
                    continue;
                }
                const std::string key = keyOf(t.filePath);
                const auto pdb = pdbRowsOf.find(key);
                const bool inPdb = !key.empty() && pdb != pdbRowsOf.end();
                const std::string ownId = "onelibrary:" + t.sourceId;
                if (!inPdb) {
                    const std::string &id = ownId;
                    if (!out->trackIndex.contains(id)) {
                        BeatGridLibrary::Track track;
                        track.rekordboxId = id;
                        track.title = t.title.empty() ? t.filename : t.title;
                        track.artist = t.artist;
                        track.bpm = t.bpm;
                        track.key = t.key;
                        track.artworkUrl = toLocalFileUrl(t.artworkPath);
                        track.filePath = t.filePath;
                        track.durationMs = t.durationSeconds > 0.0 ? t.durationSeconds * 1000.0 : 0.0;
                        track.conflict = true;
                        out->trackIndex[id] = out->tracks.size();
                        out->tracks.push_back(std::move(track));
                    }
                }
                for (const auto &membership : t.playlists) {
                    listed[playlistNames.of(membership)].emplace_back(membership.position,
                                                         inPdb ? pdbRowIn(pdb->second, playlistNames.of(membership)) : ownId);
                }
            }
            // Then, after them, what only export.pdb lists in each.
            for (auto &[name, entries] : members) {
                std::stable_sort(entries.begin(), entries.end(),
                                 [](const auto &a, const auto &b) { return a.first < b.first; });
                auto &into = listed[name];
                std::set<std::string> there;
                int last = 0;
                for (const auto &[position, id] : into) {
                    there.insert(id);
                    last = std::max(last, position);
                }
                // A file export.pdb lists twice in the one playlist is
                // appended as often as it is listed (the second listing is
                // export.pdb's own duplicate, rare, and kept as it is).
                for (const auto &[position, id] : entries) {
                    if (!there.contains(id)) {
                        into.emplace_back(++last, id);
                    }
                }
            }
            members = std::move(listed);
        }
        // A playlist's tracks in its own order, and its small cover from
        // the first four distinct covers in that order, as Browse makes it.
        const auto thumbnailFor = [](const QStringList &covers) {
            const QString id = PlaylistThumbnailProvider::idForCovers(covers);
            return id.isEmpty() ? QString() : QStringLiteral("image://playlist-thumb/") + id;
        };
        QStringList libraryCovers;
        for (const auto &track : out->tracks) {
            const QString cover = track.artworkUrl.isEmpty() ? track.fallbackArtworkUrl : track.artworkUrl;
            if (!cover.isEmpty() && !libraryCovers.contains(cover)) {
                libraryCovers << cover;
                if (libraryCovers.size() == 4) {
                    break;
                }
            }
        }
        out->playlistThumbnails.insert(QString(), thumbnailFor(libraryCovers));
        for (auto &[name, entries] : members) {
            std::stable_sort(entries.begin(), entries.end(),
                             [](const auto &a, const auto &b) { return a.first < b.first; });
            std::vector<std::string> ids;
            ids.reserve(entries.size());
            QStringList covers;
            for (const auto &[position, id] : entries) {
                ids.push_back(id);
                const auto &track = out->tracks[out->trackIndex[id]];
                const QString cover = track.artworkUrl.isEmpty() ? track.fallbackArtworkUrl : track.artworkUrl;
                if (covers.size() < 4 && !cover.isEmpty() && !covers.contains(cover)) {
                    covers << cover;
                }
            }
            out->playlistThumbnails.insert(QString::fromStdString(name), thumbnailFor(covers));
            out->playlists[name] = std::move(ids);
        }
        progress.done();
    } catch (const application::OperationCancelled &) {
        out->cancelled = true;
    } catch (const std::exception &e) {
        out->error = userFacingReadError(QString::fromStdString(e.what()));
    }
    return out;
}

// The rows a preview batch finished, handed to the GUI thread a few at a
// time, so a batch that is cancelled keeps what it had done.
using PreviewRows = std::vector<std::pair<std::string, BeatGridTrackState>>;

struct PreviewInput
{
    std::shared_ptr<const BeatGridLibrary> library;
    std::vector<application::BeatGridCopyItem> items;
    application::AnalysisCopyOptions options;
};

// Where a preview's time goes, per batch: off unless asked for
// (QT_LOGGING_RULES="seabass.beatgrids.info=true").
Q_LOGGING_CATEGORY(lcBeatGrids, "seabass.beatgrids", QtWarningMsg)

// rekordbox's analysis of an item, as the command line reads it: the grid,
// the waveform sections, the key in Engine's numbering and the tempo.
application::RekordboxAnalysis readAnalysis(const BeatGridLibrary &library, const application::BeatGridCopyItem &item)
{
    return infrastructure::local::rekordboxAnalysisOf(library.rekordboxPath.toStdString(), item,
                                                      library.anlzIndex.get());
}

// Each item through the writer with nothing written (previewOnly), as the
// command line's check takes it. The stick's metadata cache is read, never
// written: a preview leaves the stick as it was.
QString runPreviewBatch(const PreviewInput &in, const std::function<void(PreviewRows)> &deliver,
                        std::shared_ptr<QtProgressReporter> reporter, application::CancellationToken cancel)
{
    const BeatGridLibrary &library = *in.library;
    std::string ledgerError;
    const auto ledger = infrastructure::local::readBeatGridLedger(pathFromUtf8(library.stickRoot), &ledgerError);
    // The preview reads m.db from a copy when a read of the stick's own
    // would write beside it (#110); the audio and overview files it looks
    // at are the stick's own.
    const infrastructure::StickDatabaseRead read = infrastructure::StickDatabaseRead::engine(library.enginePath.toStdString());
    infrastructure::engine::LibdjinteropEngineCueWriter writer(read.rootUtf8());
    writer.setAudioRoot(library.enginePath.toStdString());
    writer.setOverviewFileRoot(library.enginePath.toStdString());
    // Read only: a preview finds what is kept and never writes it.
    infrastructure::local::StickKeptEngineAnalysisStore kept(pathFromUtf8(library.stickRoot));
    writer.setKeptAnalysisStore(&kept);
#ifdef SEABASS_HAVE_TAGLIB
    infrastructure::audio::TagLibMetadataProbe probe;
#else
    application::NullTrackMetadataProbe probe;
#endif
    infrastructure::local::CachedSampleRates rates(library.stickRoot, probe);
    const application::AnalysisFileFactsSource facts = [&rates](const application::BeatGridCopyItem &item) {
        return infrastructure::local::analysisFileFactsOf(item, rates);
    };
    application::AnalysisCopyOptions options = in.options;
    options.previewOnly = true;
    options.keepGridsUnderCues = true;

    reporter->start("Checking tracks", in.items.size());
    QElapsedTimer batchTimer;
    batchTimer.start();
    QElapsedTimer step;
    qint64 readNs = 0, importNs = 0, digestNs = 0, factsNs = 0, restoreNs = 0;
    PreviewRows chunk;
    // Small enough that rows appear while the bar moves, large enough that
    // a thousand rows are not a thousand hops to the GUI thread.
    constexpr size_t ChunkSize = 12;
    for (size_t i = 0; i < in.items.size(); ++i) {
        // Between rows, never inside one.
        if (cancel.cancelled()) {
            break;
        }
        const application::BeatGridCopyItem &item = in.items[i];
        BeatGridTrackState state;
        try {
            step.start();
            application::RekordboxAnalysis analysis = readAnalysis(library, item);
            readNs += step.nsecsElapsed();
            step.start();
            const application::AnalysisItemOutcome outcome =
                application::importAnalysisItem(item, analysis, writer, ledger, options, facts);
            importNs += step.nsecsElapsed();
            state.result = outcome.result;
            state.options = outcome.options;
            step.start();
            if (state.wouldWrite()) {
                state.analysisDigest = infrastructure::local::rekordboxAnalysisDigest(analysis);
            }
            digestNs += step.nsecsElapsed();
            step.start();
            state.facts = writer.engineAnalysisFacts(item.engineTrackId, item.ledgerKey);
            factsNs += step.nsecsElapsed();
            step.start();
            if (state.facts.kept == application::EngineAnalysisFacts::Kept::Kept) {
                state.restore = writer.restoreEngineAnalysis(item.engineTrackId, item.ledgerKey, {false, true},
                                                             application::CuesToMeasure::rowsNow());
            }
            restoreNs += step.nsecsElapsed();
            state.letPlayerOptions.ownGridFingerprint = state.options.ownGridFingerprint;
            if (state.result.grid.outcome == Outcome::AlreadySame && !state.result.grid.gridFingerprint.empty()) {
                state.letPlayerOptions.rekordboxGridFingerprint = state.result.grid.gridFingerprint;
            }
            state.letPlayerOptions.rekordboxFile = item.filePath;
            application::LetPlayerAnalyseOptions ask = state.letPlayerOptions;
            ask.includeEditedGrids = true;
            ask.previewOnly = true;
            state.letPlayer = writer.letPlayerAnalyseAgain(item.engineTrackId, item.ledgerKey, ask);
        } catch (const std::exception &e) {
            state.failed = true;
            state.failure = userFacingReadError(QString::fromStdString(e.what()));
        }
        chunk.emplace_back(item.rekordboxTrackId, std::move(state));
        if (chunk.size() >= ChunkSize) {
            deliver(std::move(chunk));
            chunk = {};
        }
        reporter->tick(i + 1);
    }
    if (!chunk.empty()) {
        deliver(std::move(chunk));
    }
    reporter->finish();
    const auto ms = [](qint64 ns) { return ns / 1000000; };
    qCInfo(lcBeatGrids).nospace() << "preview: " << in.items.size() << " tracks in " << batchTimer.elapsed()
                                  << " ms: rekordbox read " << ms(readNs) << ", Engine check " << ms(importNs)
                                  << ", digest " << ms(digestNs) << ", kept facts " << ms(factsNs)
                                  << ", restore preview " << ms(restoreNs);
    if (cancel.cancelled()) {
        throw application::OperationCancelled();
    }
    return QString::fromStdString(ledgerError);
}

// Hands a worker's rows to the controller on its own thread, and to
// nothing once the controller has gone. The controller holds it for its
// whole life, and every batch's worker holds it too: were a worker's the
// last hold, the sink would go (deleteLater, posted from that thread)
// with the batch's last rows still queued for it, and they were seen to
// be dropped so: a page whose batch had ended with rows never filled.
class PreviewSink : public QObject
{
public:
    using Take = std::function<void(std::uint64_t, PreviewRows)>;
    explicit PreviewSink(Take take) : m_take(std::move(take)) {}
    void post(std::uint64_t generation, PreviewRows rows)
    {
        auto shared = std::make_shared<PreviewRows>(std::move(rows));
        QMetaObject::invokeMethod(
            this, [this, generation, shared]() { m_take(generation, std::move(*shared)); }, Qt::QueuedConnection);
    }

private:
    Take m_take;
};

QString plural(int n, const QString &one, const QString &many)
{
    return n == 1 ? one : QString::number(n) + QLatin1Char(' ') + many;
}

// What a part of a row's preview says, as the row shows it: the words,
// a tone ("good" for what would be copied, "muted" for nothing to do,
// "warn" for what keeps it from being copied), and a sentence for its tip.
struct Words
{
    QString text;
    QString tone;
    QString tip;
};

QString cannotKeepTip(const BeatGridTrackState &s)
{
    // What was kept before cannot be read: the write refuses the row (the
    // preview says so, as the save would), and the way out is the button.
    if (s.facts.kept == application::EngineAnalysisFacts::Kept::Damaged) {
        return QStringLiteral("What Seabass kept of Engine's own analysis of this track before cannot be read, so it "
                              "is not replaced. \"Let the Player Analyse Again\" clears it.");
    }
    if (s.facts.kept == application::EngineAnalysisFacts::Kept::Unread) {
        return QStringLiteral("What Seabass kept of Engine's own analysis of this track before could not be read, so "
                              "it is left alone and the analysis is not replaced. Check the stick, then try again.");
    }
    if (s.facts.kept == application::EngineAnalysisFacts::Kept::Foreign) {
        return QStringLiteral("What Seabass kept of Engine's own analysis of this track before is in a form this "
                              "Seabass does not read, so it is left alone and the analysis is not replaced. A newer "
                              "Seabass may be able to read it.");
    }
    if (s.facts.kept == application::EngineAnalysisFacts::Kept::Kept) {
        return QStringLiteral("The beat grid moved on the player does not fit the analysis kept of this track before, so "
                              "it could not be put back later, and nothing of the track is replaced. To copy all the "
                              "same, start the analysis on the player itself, then copy again: the beat grid moved "
                              "there is lost then.");
    }
    return QStringLiteral("Its file is not under the stick's root, so Engine's own analysis of it cannot be kept on "
                          "the stick first, and it is not replaced.");
}

QString unreadableTip()
{
    return QStringLiteral("Whether the player has analysed this track cannot be read from the ")
        + productName(domain::product_names::kEngineDjLibrary) + QStringLiteral(", so it is left alone.");
}

// A row Engine marked analysed but stored no beat grid or waveform for.
QString nothingStoredTip(const QString &then)
{
    return QStringLiteral("Engine marked this track analysed but stored no beat grid or waveform for it, so ") + then;
}

// A row that cannot be completed: the player's to analyse, or, marked
// analysed with nothing stored, left as it is.
Words leftWords(const BeatGridTrackState &s)
{
    return s.result.analysedNothingStored
        ? Words{QStringLiteral("Left as it is"), QStringLiteral("warn"),
                QStringLiteral("Engine marked this track analysed but stored no beat grid or waveform, and it "
                               "cannot be completed from rekordbox, so it is left as it is.")}
        : Words{QStringLiteral("Left for the player"), QStringLiteral("warn"),
                QStringLiteral("The player has not analysed this track yet and it cannot be completed from "
                               "rekordbox, so the player analyses it when it is first loaded.")};
}

Words gridWords(const BeatGridTrackState &s)
{
    switch (s.result.grid.outcome) {
    case Outcome::Written:
        return s.result.completedRow
            ? Words{QStringLiteral("New"), QStringLiteral("good"),
                    s.result.analysedNothingStored
                        ? nothingStoredTip(QStringLiteral("rekordbox's beat grid and waveform become its own."))
                        : QStringLiteral("The player has not analysed this track: it gets rekordbox's beat grid as its "
                                         "own.")}
            : Words{QStringLiteral("Replaces Engine's"), QStringLiteral("good"),
                    QStringLiteral("rekordbox's beat grid becomes the one the player plays by. Engine's own stays "
                                   "beside it, so the player can go back to it.")};
    case Outcome::AlreadySame:
        return {QStringLiteral("Already the same"), QStringLiteral("muted"),
                QStringLiteral("The Engine library already has rekordbox's beat grid for this track.")};
    case Outcome::NoSourceGrid:
        return {QStringLiteral("No beat grid in rekordbox"), QStringLiteral("warn"),
                QStringLiteral("rekordbox has no beat grid for this track, so there is none to copy.")};
    case Outcome::RowNotAnalysed:
    case Outcome::NoSampleRate:
        return leftWords(s);
    case Outcome::RowLocked:
        return {QStringLiteral("Locked on the player"), QStringLiteral("warn"),
                QStringLiteral("The beat grid is locked on the player, so it and its waveform stay. "
                               "\"Overwrite Locked (Hand-Edited) Beat Grids\" replaces them all the same.")};
    case Outcome::RowEditedOnEngine:
        return {QStringLiteral("Changed on the player"), QStringLiteral("warn"),
                QStringLiteral("The beat grid was moved on the player, so it and its waveform stay. "
                               "\"Overwrite Locked (Hand-Edited) Beat Grids\" replaces them all the same.")};
    case Outcome::UnsupportedSchema:
        return {QStringLiteral("Engine library too old"), QStringLiteral("warn"), QString()};
    case Outcome::NotRequested:
        return {QStringLiteral("Not chosen"), QStringLiteral("muted"),
                QStringLiteral("Beat grids are not chosen above.")};
    case Outcome::CannotKeepEngines:
        return {QStringLiteral("Cannot be kept"), QStringLiteral("warn"), cannotKeepTip(s)};
    case Outcome::RowUnreadable:
        return {QStringLiteral("Cannot be read"), QStringLiteral("warn"), unreadableTip()};
    case Outcome::DiffersFromEngine:
        return {QStringLiteral("Differs on Engine"), QStringLiteral("warn"),
                QStringLiteral("Engine has its own beat grid for this track, and it differs from rekordbox's.")};
    case Outcome::CuesOffBeat: {
        QString tip = QStringLiteral("Engine's cue points would be off its beats. Engine keeps its beat grid, and its "
                                     "cue points stay as they are.");
        if (s.result.grid.cueSyncHelps) {
            tip += QStringLiteral(" If rekordbox's cue points are the right ones, sync the cue points first, then copy "
                                  "the beat grid again.");
        }
        return {QStringLiteral("Beat grid left out"), QStringLiteral("warn"), tip};
    }
    case Outcome::CuesNotCompared:
        return {QStringLiteral("Beat grid left out"), QStringLiteral("warn"),
                QStringLiteral("It could not be compared with Engine's at its cue points. Engine keeps its beat grid, "
                               "and its cue points stay as they are on it.")};
    }
    return {};
}

Words waveformWords(const BeatGridTrackState &s)
{
    switch (s.result.waveform) {
    case Waveform::Written:
        return s.result.completedRow
            ? Words{QStringLiteral("New"), QStringLiteral("good"),
                    s.result.analysedNothingStored
                        ? nothingStoredTip(QStringLiteral("rekordbox's beat grid and waveform become its own."))
                        : QStringLiteral("The player has not analysed this track: it gets rekordbox's waveform as its "
                                         "own.")}
            : Words{QStringLiteral("Replaces Engine's"), QStringLiteral("good"),
                    QStringLiteral("rekordbox's waveform replaces the one the player drew.")};
    case Waveform::AlreadySame:
        return {QStringLiteral("Already the same"), QStringLiteral("muted"),
                QStringLiteral("The Engine library already has rekordbox's waveform for this track.")};
    case Waveform::NoSourceWaveform:
        return {QStringLiteral("No waveform in rekordbox"), QStringLiteral("warn"),
                QStringLiteral("rekordbox has no colour or three-band waveform for this track.")};
    case Waveform::RowNotAnalysed:
    case Waveform::NoSampleCount:
        return leftWords(s);
    case Waveform::UnsupportedSchema:
        return {QStringLiteral("Engine library too old"), QStringLiteral("warn"), QString()};
    case Waveform::NotRequested:
        return {QStringLiteral("Not chosen"), QStringLiteral("muted"),
                QStringLiteral("Waveforms are not chosen above.")};
    case Waveform::CannotKeepEngines:
        return {QStringLiteral("Cannot be kept"), QStringLiteral("warn"), cannotKeepTip(s)};
    case Waveform::RowUnreadable:
        return {QStringLiteral("Cannot be read"), QStringLiteral("warn"), unreadableTip()};
    case Waveform::PlayersWaveform:
        if (s.result.waveformStaysWithGrid) {
            // Why the grid stays, also where beat grids are not chosen
            // and the grid part says nothing itself.
            const QString why = s.result.rowLocked ? QStringLiteral("is locked on the player")
                : s.result.rowEditedOnEngine      ? QStringLiteral("was changed on the player")
                                                  : QStringLiteral("has no counterpart in rekordbox");
            return {QStringLiteral("Stays with the grid"), QStringLiteral("warn"),
                    QStringLiteral("The player's beat grid of this track %1 and stays, so the waveform the player "
                                   "drew stays with it.").arg(why)};
        }
        return {QStringLiteral("Drawn by the player"), QStringLiteral("warn"),
                QStringLiteral("The player drew its own waveform of this track, and it stays.")};
    case Waveform::DiffersFromEngine:
        return {QStringLiteral("Differs on Engine"), QStringLiteral("warn"),
                QStringLiteral("Engine has its own waveform for this track, and it differs from rekordbox's.")};
    }
    return {};
}

// The player has not analysed the row (whatever else is true of it).
bool notAnalysed(const BeatGridTrackState &s)
{
    return s.result.grid.outcome == Outcome::RowNotAnalysed || s.result.grid.outcome == Outcome::NoSampleRate
        || s.result.waveform == Waveform::RowNotAnalysed || s.result.waveform == Waveform::NoSampleCount;
}

// Why a row the player has not analysed cannot be completed. A row Engine
// marked analysed with nothing stored says so first, then the same reason.
QString whyLeftForThePlayer(const BeatGridTrackState &s)
{
    const QString head = s.result.analysedNothingStored
        ? QStringLiteral("Marked analysed by Engine with no beat grid or waveform stored, left as it is")
        : QStringLiteral("Not analysed by the player yet");
    if (!s.options.grids || !s.options.waveforms) {
        return head + QStringLiteral(": only completed with both beat grids and waveforms");
    }
    if (s.result.grid.outcome == Outcome::NoSourceGrid) {
        return head + QStringLiteral(": rekordbox has no beat grid to complete it with");
    }
    if (s.result.waveform == Waveform::NoSourceWaveform) {
        return head + QStringLiteral(": rekordbox has no waveform to complete it with");
    }
    if (s.result.waveform == Waveform::PlayersWaveform) {
        return head + QStringLiteral(", and it holds a waveform the player drew");
    }
    if (s.result.grid.outcome == Outcome::RowLocked) {
        return head + QStringLiteral(", and its beat grid is locked");
    }
    if (s.result.waveform == Waveform::NoSampleCount || s.result.grid.outcome == Outcome::NoSampleRate) {
        return head + QStringLiteral(": its length could not be read from the file");
    }
    return head;
}

// Why a ticked track would be left alone, in the summary's words; empty
// when something would be written.
QString leftAloneReason(const BeatGridTrackState &s)
{
    if (s.failed) {
        return QStringLiteral("could not be read");
    }
    if (s.wouldWrite()) {
        return {};
    }
    if (s.result.grid.outcome == Outcome::UnsupportedSchema || s.result.waveform == Waveform::UnsupportedSchema) {
        return QStringLiteral("Engine library too old");
    }
    if (s.result.grid.outcome == Outcome::CannotKeepEngines || s.result.waveform == Waveform::CannotKeepEngines) {
        return QStringLiteral("Engine's analysis cannot be kept");
    }
    if (s.result.grid.outcome == Outcome::RowUnreadable || s.result.waveform == Waveform::RowUnreadable) {
        return QStringLiteral("analysed or not cannot be read");
    }
    if (s.result.grid.outcome == Outcome::CuesOffBeat) {
        return QStringLiteral("cue points would be off the beat");
    }
    if (s.result.grid.outcome == Outcome::CuesNotCompared) {
        return QStringLiteral("cue points could not be checked against the beat grid");
    }
    if (s.result.grid.outcome == Outcome::RowLocked && s.result.waveform != Waveform::Written) {
        return QStringLiteral("locked on the player");
    }
    if (s.result.grid.outcome == Outcome::RowEditedOnEngine && s.result.waveform != Waveform::Written) {
        return QStringLiteral("changed on the player");
    }
    if (s.result.grid.outcome == Outcome::NoSourceGrid && s.result.waveform == Waveform::PlayersWaveform) {
        return QStringLiteral("no beat grid in rekordbox");
    }
    if (s.result.waveformStaysWithGrid) {
        return s.result.rowLocked ? QStringLiteral("locked on the player")
            : s.result.rowEditedOnEngine ? QStringLiteral("changed on the player") : QStringLiteral("no beat grid in rekordbox");
    }
    if (s.result.waveform == Waveform::PlayersWaveform) {
        return QStringLiteral("waveform drawn by the player");
    }
    if (notAnalysed(s)) {
        return s.result.analysedNothingStored ? QStringLiteral("left as it is") : QStringLiteral("left for the player");
    }
    if (s.result.grid.outcome == Outcome::RowLocked) {
        return QStringLiteral("locked on the player");
    }
    if (s.result.grid.outcome == Outcome::RowEditedOnEngine) {
        return QStringLiteral("changed on the player");
    }
    if (s.result.grid.outcome == Outcome::AlreadySame || s.result.waveform == Waveform::AlreadySame) {
        return QStringLiteral("already the same");
    }
    return QStringLiteral("nothing in rekordbox to copy");
}

}  // namespace

// --- the controller ----------------------------------------------------

BeatGridsController::BeatGridsController(QObject *parent) : QObject(parent)
{
    m_options.grids = true;
    m_options.waveforms = true;
    m_options.overwriteEngineEdits = false;
    m_options.overwritePlayerWaveforms = true;
    m_options.waveformFollowsKeptGrid = true;
    recount();
    // The rows' reads wait while this stick's library is being written.
    connect(EditSessionRegistry::instance(), &EditSessionRegistry::stateChanged, this,
            &BeatGridsController::onWriteStateChanged);
    connect(this, &BeatGridsController::writingChanged, this, &BeatGridsController::onWriteStateChanged);
    m_rowReadsHeld = rowReadsHeld();
}

BeatGridsController::~BeatGridsController() = default;

QString BeatGridsController::ledgerWarning() const
{
    if (m_ledgerError.isEmpty()) {
        return {};
    }
    return QStringLiteral("Seabass's record of the beat grids it copied before cannot be read (%1). Until it can, "
                          "every grid Seabass copied counts as changed on the player and is left alone. The next "
                          "copy writes a new record, of the tracks it copies and of the ticked ones already the "
                          "same.")
        .arg(m_ledgerError);
}

QVariantMap BeatGridsController::playlistThumbnails() const
{
    return m_library ? m_library->playlistThumbnails : QVariantMap();
}

bool BeatGridsController::writing() const
{
    return m_session && m_session->writing();
}

// --- the rows' waveforms -------------------------------------------------

bool BeatGridsController::rowReadsHeld() const
{
    // This page's own save, or any write on the stick its two libraries
    // are on. A restore onto another stick is no reason to wait (#342);
    // a write that names no stick still is (writePlaces).
    const auto *registry = EditSessionRegistry::instance();
    return writing() || registry->writingAt(m_rekordboxPath) || registry->writingAt(m_enginePath);
}

void BeatGridsController::onWriteStateChanged()
{
    const bool held = rowReadsHeld();
    if (held == m_rowReadsHeld) {
        return;
    }
    m_rowReadsHeld = held;
    emit readsHeldChanged();
    if (held) {
        // A read under way may meet a file half rewritten: put back, and
        // read again once the write is over.
        if (m_rowRead.busy()) {
            const QString id = m_rowRead.key();
            m_rowRead.cancel();
            m_rowWanted.removeAll(id);
            m_rowWanted.prepend(id);
        }
        if (m_engineRead.busy()) {
            const QString id = m_engineRead.key();
            m_engineRead.cancel();
            m_engineWanted.removeAll(id);
            m_engineWanted.prepend(id);
        }
        if (m_zoomRead.busy()) {
            m_zoomRead.cancel();
            m_zoomWantsRekordbox = m_zoomWantsRekordbox || m_zoomReadsRekordbox;
            m_zoomWantsEngine = m_zoomWantsEngine || m_zoomReadsEngine;
        }
        // The preview reads the stick too: stopped, and worked out again
        // for what is shown then once the write is over.
        if (m_preview.busy()) {
            m_preview.cancel();
            setPreviewProgress(0, 0);
        }
        return;
    }
    // This stick's libraries may now say something else about any track.
    // What was read stays drawn until each row has its track's again.
    ++m_rowGeneration;
    emit rowAnalysesStale();
    pumpRowReads();
    pumpEngineReads();
    pumpZoomDetail();
    schedulePreview();
}

const BeatGridLibrary::Track *BeatGridsController::libraryTrack(const QString &rekordboxId) const
{
    if (!m_library) {
        return nullptr;
    }
    const auto at = m_library->trackIndex.find(rekordboxId.toStdString());
    return at == m_library->trackIndex.end() ? nullptr : &m_library->tracks[at->second];
}

void BeatGridsController::requestRowAnalysis(const QString &rekordboxId)
{
    if (libraryTrack(rekordboxId) == nullptr) {
        return;
    }
    if (const RowAnalysis *kept = m_rowAnalyses.object(rekordboxId); kept && kept->generation == m_rowGeneration) {
        return;
    }
    if ((m_rowRead.busy() && m_rowRead.key() == rekordboxId) || m_rowWanted.contains(rekordboxId)) {
        return;
    }
    m_rowWanted.append(rekordboxId);
    pumpRowReads();
}

void BeatGridsController::releaseRowAnalysis(const QString &rekordboxId)
{
    // Not yet read: never read. Being read: kept when it lands, for a
    // row scrolled back to.
    m_rowWanted.removeAll(rekordboxId);
}

void BeatGridsController::pumpRowReads()
{
    if (m_rowRead.busy() || m_rowReadsHeld || m_rowWanted.isEmpty() || !m_library) {
        return;
    }
    const QString id = m_rowWanted.takeFirst();
    const BeatGridLibrary::Track *track = libraryTrack(id);
    if (track == nullptr) {
        pumpRowReads();
        return;
    }
    ++m_rowAnalysisReads;
    emit rowAnalysisReadsChanged();
    const std::uint64_t generation = m_rowGeneration;
    using Request = AsyncRequest<std::shared_ptr<RowAnalysis>>;
    // The library as read, with the analysis paths of its export.pdb: the
    // worker looks nothing up in the database itself.
    Request::Work work = [library = m_library, sourceId = id.toStdString(),
                          filePath = track->filePath](application::CancellationToken cancel) {
        auto out = std::make_shared<RowAnalysis>();
        if (cancel.cancelled()) {
            return out;
        }
        domain::TrackAnalysis analysis = TrackAnalysisCache::shared().rekordboxAnalysis(
            library->rekordboxPath.toStdString(), sourceId, library->anlzIndex.get());
        out->look = QString::fromLatin1(domain::waveformLookName(analysis.waveformLook));
        out->columns.reserve(static_cast<qsizetype>(analysis.waveform.size() * 3));
        const auto byte = [](double v) {
            return static_cast<char>(static_cast<unsigned char>(std::lround(std::clamp(v, 0.0, 1.0) * 255.0)));
        };
        for (const auto &column : analysis.waveform) {
            out->columns.append(byte(column.low));
            out->columns.append(byte(column.mid));
            out->columns.append(byte(column.high));
        }
        out->beats = std::move(analysis.beats);
        out->beatRateRecorded = analysis.beatRateRecorded;
        // Looked at here rather than on the GUI thread: the popup is
        // offered only where there is a file to play.
        std::error_code ec;
        out->fileThere = !filePath.empty() && fs::is_regular_file(pathFromUtf8(filePath), ec);
        return out;
    };
    Request::Ending ending{
        [this, id, generation](std::shared_ptr<RowAnalysis> &&read) {
            read->generation = generation;
            const int cost = std::max(1, static_cast<int>((read->columns.size()
                                                            + read->beats.size() * sizeof(domain::Beat)) / 1024));
            m_rowAnalyses.insert(id, new RowAnalysis(std::move(*read)), cost);
            emit rowAnalysisReady(id);
            pumpRowReads();
        },
        // A stick gone or a worker refused: the row stays without one.
        [this](const QString &) { pumpRowReads(); },
        [] {},
    };
    ++m_rowReadsStarted;
    m_rowRead.start(id, stickRootOf(m_library->rekordboxPath), std::move(work), std::move(ending));
}

void BeatGridsController::forgetRowAnalyses()
{
    m_rowRead.cancel();
    m_rowWanted.clear();
    m_rowAnalyses.clear();
    m_engineRead.cancel();
    m_engineWanted.clear();
    m_engineAnalyses.clear();
    m_zoomRead.cancel();
    m_zoomId.clear();
    m_zoomDetail.reset();
    m_zoomWantsRekordbox = false;
    m_zoomWantsEngine = false;
    ++m_rowGeneration;
}

// --- an opened row's Engine side -----------------------------------------

namespace
{

// A grid as the comparison states it: its tempo (the median beat spacing,
// so one odd marker does not move it) and its first downbeat. Empty where
// there are fewer than two beats.
QVariantMap gridFacts(const std::vector<domain::Beat> &beats)
{
    if (beats.size() < 2) {
        return {{QStringLiteral("hasGrid"), false}};
    }
    std::vector<double> gaps;
    gaps.reserve(beats.size() - 1);
    for (std::size_t i = 1; i < beats.size(); ++i) {
        gaps.push_back(beats[i].timeMs - beats[i - 1].timeMs);
    }
    std::nth_element(gaps.begin(), gaps.begin() + static_cast<std::ptrdiff_t>(gaps.size() / 2), gaps.end());
    const double beatMs = gaps[gaps.size() / 2];
    // The first beat said to be a downbeat; a grid that says nothing about
    // bars starts its bars at its first beat.
    double downbeat = beats.front().timeMs;
    for (const auto &beat : beats) {
        if (beat.beatInBar == 1) {
            downbeat = beat.timeMs;
            break;
        }
    }
    return {
        {QStringLiteral("hasGrid"), beatMs > 0.0},
        {QStringLiteral("bpm"), beatMs > 0.0 ? 60000.0 / beatMs : 0.0},
        {QStringLiteral("firstDownbeatMs"), downbeat},
    };
}

}  // namespace

void BeatGridsController::requestEngineAnalysis(const QString &rekordboxId)
{
    if (libraryTrack(rekordboxId) == nullptr) {
        return;
    }
    if (const EngineAnalysis *kept = m_engineAnalyses.object(rekordboxId);
        kept && kept->generation == m_rowGeneration) {
        return;
    }
    if ((m_engineRead.busy() && m_engineRead.key() == rekordboxId) || m_engineWanted.contains(rekordboxId)) {
        return;
    }
    m_engineWanted.append(rekordboxId);
    pumpEngineReads();
}

void BeatGridsController::releaseEngineAnalysis(const QString &rekordboxId)
{
    m_engineWanted.removeAll(rekordboxId);
}

void BeatGridsController::pumpEngineReads()
{
    if (m_engineRead.busy() || m_rowReadsHeld || m_engineWanted.isEmpty() || !m_library) {
        return;
    }
    const QString id = m_engineWanted.takeFirst();
    const BeatGridLibrary::Track *track = libraryTrack(id);
    if (track == nullptr) {
        pumpEngineReads();
        return;
    }
    const std::string engineTrackId = track->item >= 0
        ? m_library->plan.items[static_cast<std::size_t>(track->item)].engineTrackId
        : std::string();
    const std::uint64_t generation = m_rowGeneration;
    // The preference is read here, on the GUI thread; the file there.
    const bool correctMp3 = domain::MatchingPolicy::correctMp3CueTiming();
    using Request = AsyncRequest<std::shared_ptr<EngineAnalysis>>;
    // Only the overview Engine draws across the whole track (no detail):
    // all a 2.x or 3.x library keeps, and what the player shows.
    Request::Work work = [enginePath = m_library->enginePath.toStdString(), engineTrackId,
                          filePath = track->filePath, engineFilePath = track->engineFilePath,
                          correctMp3](application::CancellationToken cancel) {
        auto out = std::make_shared<EngineAnalysis>();
        out->hasEngineTrack = !engineTrackId.empty() && !enginePath.empty();
        if (!out->hasEngineTrack || cancel.cancelled()) {
            return out;
        }
        std::error_code ec;
        out->fileThere = !engineFilePath.empty() && std::filesystem::is_regular_file(pathFromUtf8(engineFilePath), ec);
        if (correctMp3 && domain::hasMp3Extension(filePath)) {
            const infrastructure::audio::Mp3LeadInLook look = infrastructure::audio::lookForMp3LeadIn(filePath);
            out->shiftUnknown = !look.looked;
            out->rekordboxShiftMs = infrastructure::audio::playbackShiftFor(
                look.leadIn, true, infrastructure::audio::GridTimeline::Rekordbox).beatsMs;
        }
        domain::TrackAnalysis analysis = infrastructure::engine::readTrackAnalysis(enginePath, engineTrackId);
        out->columns.reserve(static_cast<qsizetype>(analysis.waveform.size() * 3));
        const auto byte = [](double v) {
            return static_cast<char>(static_cast<unsigned char>(std::lround(std::clamp(v, 0.0, 1.0) * 255.0)));
        };
        for (const auto &column : analysis.waveform) {
            out->columns.append(byte(column.low));
            out->columns.append(byte(column.mid));
            out->columns.append(byte(column.high));
        }
        out->beats = std::move(analysis.beats);
        out->beatRateRecorded = analysis.beatRateRecorded;
        return out;
    };
    Request::Ending ending{
        [this, id, generation](std::shared_ptr<EngineAnalysis> &&read) {
            read->generation = generation;
            const int cost = std::max(1, static_cast<int>((read->columns.size()
                                                            + read->beats.size() * sizeof(domain::Beat)) / 1024));
            m_engineAnalyses.insert(id, new EngineAnalysis(std::move(*read)), cost);
            emit engineAnalysisReady(id);
            pumpEngineReads();
        },
        // A stick gone or a worker refused: the row says it could not
        // be read, rather than reading for ever.
        [this, id, generation](const QString &) {
            auto *failed = new EngineAnalysis;
            failed->readFailed = true;
            failed->generation = generation;
            m_engineAnalyses.insert(id, failed, 1);
            emit engineAnalysisReady(id);
            pumpEngineReads();
        },
        [] {},
    };
    ++m_rowReadsStarted;
    m_engineRead.start(id, stickRootOf(m_library->rekordboxPath), std::move(work), std::move(ending));
}

QVariantMap BeatGridsController::engineAnalysis(const QString &rekordboxId) const
{
    const EngineAnalysis *kept = m_engineAnalyses.object(rekordboxId);
    const BeatGridLibrary::Track *track = libraryTrack(rekordboxId);
    if (kept == nullptr || track == nullptr) {
        return {{QStringLiteral("ready"), false}};
    }
    QVariantMap out = gridFacts(kept->beats);
    out.insert(QStringLiteral("ready"), true);
    out.insert(QStringLiteral("hasEngineTrack"), kept->hasEngineTrack);
    out.insert(QStringLiteral("columns"), kept->columns);
    out.insert(QStringLiteral("look"), QString::fromLatin1(domain::waveformLookName(domain::WaveformLook::Engine)));
    out.insert(QStringLiteral("durationMs"), track->durationMs);
    out.insert(QStringLiteral("rateRecorded"), kept->beatRateRecorded);
    out.insert(QStringLiteral("rekordboxShiftMs"), kept->rekordboxShiftMs);
    out.insert(QStringLiteral("shiftUnknown"), kept->shiftUnknown);
    out.insert(QStringLiteral("readFailed"), kept->readFailed);
    out.insert(QStringLiteral("playable"), kept->fileThere);
    return out;
}

namespace
{

std::vector<domain::Beat> shiftedBeats(const std::vector<domain::Beat> &beats, double byMs)
{
    std::vector<domain::Beat> out = beats;
    for (domain::Beat &beat : out) {
        beat.timeMs += byMs;
    }
    return out;
}

}  // namespace

QVariantList BeatGridsController::comparisonBeatTicks(const QString &rekordboxId, double widthPx) const
{
    const RowAnalysis *kept = m_rowAnalyses.object(rekordboxId);
    const EngineAnalysis *engine = m_engineAnalyses.object(rekordboxId);
    const BeatGridLibrary::Track *track = libraryTrack(rekordboxId);
    if (kept == nullptr || engine == nullptr || track == nullptr) {
        return {};
    }
    return beatTicksForDisplay(shiftedBeats(kept->beats, engine->rekordboxShiftMs), kept->beatRateRecorded,
                               track->durationMs, widthPx);
}

QVariantList BeatGridsController::engineBeatTicks(const QString &rekordboxId, double widthPx) const
{
    const EngineAnalysis *kept = m_engineAnalyses.object(rekordboxId);
    const BeatGridLibrary::Track *track = libraryTrack(rekordboxId);
    if (kept == nullptr || track == nullptr) {
        return {};
    }
    return beatTicksForDisplay(kept->beats, kept->beatRateRecorded, track->durationMs, widthPx);
}

QVariantMap BeatGridsController::rowGridFacts(const QString &rekordboxId) const
{
    const RowAnalysis *kept = m_rowAnalyses.object(rekordboxId);
    const EngineAnalysis *engine = m_engineAnalyses.object(rekordboxId);
    if (kept == nullptr || engine == nullptr) {
        return {{QStringLiteral("ready"), false}};
    }
    QVariantMap out = gridFacts(shiftedBeats(kept->beats, engine->rekordboxShiftMs));
    out.insert(QStringLiteral("ready"), true);
    out.insert(QStringLiteral("shiftMs"), engine->rekordboxShiftMs);
    return out;
}

QVariantMap BeatGridsController::rowAnalysis(const QString &rekordboxId) const
{
    const RowAnalysis *kept = m_rowAnalyses.object(rekordboxId);
    const BeatGridLibrary::Track *track = libraryTrack(rekordboxId);
    if (kept == nullptr || track == nullptr) {
        return {{QStringLiteral("ready"), false}};
    }
    return {
        {QStringLiteral("ready"), true},
        {QStringLiteral("columns"), kept->columns},
        {QStringLiteral("look"), kept->look},
        {QStringLiteral("durationMs"), track->durationMs},
        {QStringLiteral("playable"), kept->fileThere},
    };
}

QVariantList BeatGridsController::rowBeatTicks(const QString &rekordboxId, double widthPx) const
{
    const RowAnalysis *kept = m_rowAnalyses.object(rekordboxId);
    const BeatGridLibrary::Track *track = libraryTrack(rekordboxId);
    if (kept == nullptr || track == nullptr) {
        return {};
    }
    return beatTicksForDisplay(kept->beats, kept->beatRateRecorded, track->durationMs, widthPx);
}

QVariantMap BeatGridsController::zoomTrack(const QString &rekordboxId) const
{
    const BeatGridLibrary::Track *track = libraryTrack(rekordboxId);
    if (track == nullptr) {
        return {};
    }
    return {
        {QStringLiteral("format"), QStringLiteral("rekordbox")},
        {QStringLiteral("libraryPath"), m_library->rekordboxPath},
        {QStringLiteral("sourceId"), rekordboxId},
        {QStringLiteral("filePath"), QString::fromStdString(track->filePath)},
        {QStringLiteral("title"), QString::fromStdString(track->title)},
        {QStringLiteral("artist"), QString::fromStdString(track->artist)},
        {QStringLiteral("artworkPath"), track->artworkUrl},
        {QStringLiteral("cues"), metadataCueList(track->cues)},
        {QStringLiteral("fallbackArtworkPath"), track->fallbackArtworkUrl},
        {QStringLiteral("bpm"), track->bpm},
        {QStringLiteral("key"), QString::fromStdString(track->key)},
    };
}

QVariantMap BeatGridsController::engineZoomTrack(const QString &rekordboxId) const
{
    const BeatGridLibrary::Track *track = libraryTrack(rekordboxId);
    if (track == nullptr || track->item < 0) {
        return {};
    }
    const std::string &engineTrackId = m_library->plan.items[static_cast<std::size_t>(track->item)].engineTrackId;
    if (engineTrackId.empty() || m_library->enginePath.isEmpty()) {
        return {};
    }
    return {
        {QStringLiteral("format"), QStringLiteral("engine")},
        {QStringLiteral("libraryPath"), m_library->enginePath},
        {QStringLiteral("sourceId"), QString::fromStdString(engineTrackId)},
        {QStringLiteral("filePath"), QString::fromStdString(track->engineFilePath)},
        {QStringLiteral("title"), QString::fromStdString(track->title)},
        {QStringLiteral("artist"), QString::fromStdString(track->artist)},
        {QStringLiteral("artworkPath"), track->fallbackArtworkUrl},
        {QStringLiteral("cues"), metadataCueList(track->engineCues)},
        {QStringLiteral("fallbackArtworkPath"), track->artworkUrl},
        {QStringLiteral("bpm"), track->engineBpm},
        {QStringLiteral("key"), QString::fromStdString(track->engineKey)},
    };
}

QString BeatGridsController::rekordboxIdFor(const QString &format, const QString &sourceId) const
{
    if (!m_library || sourceId.isEmpty() || m_library->enginePath.isEmpty() || m_library->rekordboxPath.isEmpty()) {
        return {};
    }
    const auto hasEngineRow = [this](const BeatGridLibrary::Track &track) {
        return track.item >= 0
            && !m_library->plan.items[static_cast<std::size_t>(track.item)].engineTrackId.empty();
    };
    if (format == QLatin1String("rekordbox")) {
        const BeatGridLibrary::Track *track = libraryTrack(sourceId);
        return track != nullptr && hasEngineRow(*track) ? sourceId : QString();
    }
    if (format != QLatin1String("engine")) {
        return {};
    }
    const std::string wanted = sourceId.toStdString();
    for (const BeatGridLibrary::Track &track : m_library->tracks) {
        if (hasEngineRow(track) && m_library->plan.items[static_cast<std::size_t>(track.item)].engineTrackId == wanted) {
            return QString::fromStdString(track.rekordboxId);
        }
    }
    return {};
}

void BeatGridsController::requestZoomDetail(const QString &rekordboxId, bool rekordbox, bool engine)
{
    if (libraryTrack(rekordboxId) == nullptr) {
        return;
    }
    if (m_zoomId != rekordboxId) {
        m_zoomRead.cancel();
        m_zoomId = rekordboxId;
        m_zoomDetail.reset();
        m_zoomWantsRekordbox = false;
        m_zoomWantsEngine = false;
    }
    // Read already, since the last write: not again.
    const bool fresh = m_zoomDetail && m_zoomDetail->generation == m_rowGeneration;
    m_zoomWantsRekordbox = m_zoomWantsRekordbox || (rekordbox && !(fresh && m_zoomDetail->rekordboxRead));
    m_zoomWantsEngine = m_zoomWantsEngine || (engine && !(fresh && m_zoomDetail->engineRead));
    pumpZoomDetail();
}

void BeatGridsController::releaseZoomDetail(const QString &rekordboxId)
{
    if (rekordboxId != m_zoomId) {
        return;
    }
    m_zoomRead.cancel();
    m_zoomWantsRekordbox = false;
    m_zoomWantsEngine = false;
}

QVariantMap BeatGridsController::zoomDetail(const QString &rekordboxId) const
{
    if (rekordboxId != m_zoomId || !m_zoomDetail) {
        return {{QStringLiteral("ready"), false}};
    }
    return {
        {QStringLiteral("ready"), true},
        {QStringLiteral("rekordboxRead"), m_zoomDetail->rekordboxRead},
        {QStringLiteral("rekordboxColumns"), m_zoomDetail->rekordboxColumns},
        {QStringLiteral("rekordboxMsPerColumn"), m_zoomDetail->rekordboxMsPerColumn},
        {QStringLiteral("rekordboxLook"), m_zoomDetail->rekordboxLook},
        {QStringLiteral("engineRead"), m_zoomDetail->engineRead},
        {QStringLiteral("engineColumns"), m_zoomDetail->engineColumns},
        {QStringLiteral("engineMsPerColumn"), m_zoomDetail->engineMsPerColumn},
    };
}

void BeatGridsController::pumpZoomDetail()
{
    if ((!m_zoomWantsRekordbox && !m_zoomWantsEngine) || m_zoomRead.busy() || m_rowReadsHeld || !m_library) {
        return;
    }
    const BeatGridLibrary::Track *track = libraryTrack(m_zoomId);
    if (track == nullptr) {
        m_zoomWantsRekordbox = false;
        m_zoomWantsEngine = false;
        return;
    }
    const bool readRekordbox = m_zoomWantsRekordbox;
    const bool readEngine = m_zoomWantsEngine;
    const QString id = m_zoomId;
    const std::uint64_t generation = m_rowGeneration;
    using Request = AsyncRequest<std::shared_ptr<ZoomDetail>>;
    // The two files only: rekordbox's analysis file, by the paths of the
    // export.pdb read with the library, and Engine's copy of the audio.
    // Engine's database is not opened.
    Request::Work work = [library = m_library, sourceId = id.toStdString(), engineFilePath = track->engineFilePath,
                          readRekordbox, readEngine](application::CancellationToken cancel) {
        auto out = std::make_shared<ZoomDetail>();
        const auto bytes = [](const domain::DetailWaveform &detail) {
            QByteArray columns;
            columns.reserve(static_cast<qsizetype>(detail.columns.size() * 3));
            const auto byte = [](double v) {
                return static_cast<char>(static_cast<unsigned char>(std::lround(std::clamp(v, 0.0, 1.0) * 255.0)));
            };
            for (const domain::WaveformColumn &column : detail.columns) {
                columns.append(byte(column.low));
                columns.append(byte(column.mid));
                columns.append(byte(column.high));
            }
            return columns;
        };
        if (readRekordbox && !cancel.cancelled()) {
            const domain::DetailWaveform rekordbox = infrastructure::rekordbox::readDetailWaveform(
                library->rekordboxPath.toStdString(), sourceId, nullptr, library->anlzIndex.get());
            out->rekordboxColumns = bytes(rekordbox);
            out->rekordboxMsPerColumn = rekordbox.msPerColumn;
            out->rekordboxLook = QString::fromLatin1(domain::waveformLookName(rekordbox.look));
            out->rekordboxRead = true;
        }
        if (readEngine && !cancel.cancelled()) {
#ifdef SEABASS_HAVE_QT_AUDIO
            std::error_code ec;
            if (!engineFilePath.empty() && fs::is_regular_file(pathFromUtf8(engineFilePath), ec)) {
                const domain::DetailWaveform engine = infrastructure::audio::audioDetailWaveform(
                    engineFilePath, [&cancel] { return cancel.cancelled(); });
                out->engineColumns = bytes(engine);
                out->engineMsPerColumn = engine.msPerColumn;
            }
#else
            (void)engineFilePath;
#endif
            out->engineRead = true;
        }
        return out;
    };
    Request::Ending ending{
        [this, id, generation](std::shared_ptr<ZoomDetail> &&read) {
            if (id != m_zoomId) {
                return;
            }
            // What this read did not read stays, if it is still current.
            if (m_zoomDetail && m_zoomDetail->generation == generation) {
                if (!read->rekordboxRead && m_zoomDetail->rekordboxRead) {
                    read->rekordboxRead = true;
                    read->rekordboxColumns = m_zoomDetail->rekordboxColumns;
                    read->rekordboxMsPerColumn = m_zoomDetail->rekordboxMsPerColumn;
                    read->rekordboxLook = m_zoomDetail->rekordboxLook;
                }
                if (!read->engineRead && m_zoomDetail->engineRead) {
                    read->engineRead = true;
                    read->engineColumns = m_zoomDetail->engineColumns;
                    read->engineMsPerColumn = m_zoomDetail->engineMsPerColumn;
                }
            }
            read->generation = generation;
            m_zoomDetail = std::move(read);
            emit zoomDetailReady(id);
            pumpZoomDetail();
        },
        // A stick gone or a worker refused: the lanes keep what the rows
        // read.
        [](const QString &) {},
        [] {},
    };
    m_zoomWantsRekordbox = false;
    m_zoomWantsEngine = false;
    m_zoomReadsRekordbox = readRekordbox;
    m_zoomReadsEngine = readEngine;
    ++m_zoomDetailReads;
    ++m_rowReadsStarted;
    m_zoomRead.start(id, stickRootOf(m_library->rekordboxPath), std::move(work), std::move(ending));
}

bool BeatGridsController::canStageAnything() const
{
    return m_library && !m_library->engineTooOld && !m_library->stickReadOnly && m_stagedIds.isEmpty() && !writing()
        && (m_options.grids || m_options.waveforms) && m_summary.pending == 0;
}

bool BeatGridsController::canStage() const
{
    return canStageAnything() && m_summary.rows > 0;
}

bool BeatGridsController::canRestore() const
{
    return canStageAnything() && m_summary.restorable > 0;
}

bool BeatGridsController::canLetPlayerAnalyse() const
{
    return canStageAnything() && (m_summary.analysed > 0 || includeEditedGrids());
}

QString BeatGridsController::includeEditedText() const
{
    const int edited = editedTickedCount();
    const QString kind = m_summary.editedUnreadable == 0 ? QStringLiteral("Locked (Hand-Edited)")
        : m_summary.editedUnreadable == edited           ? QStringLiteral("Unreadable")
                                                         : QStringLiteral("Locked (Hand-Edited) or Unreadable");
    if (edited == 1) {
        return (m_summary.editedUnreadable == 1 ? QStringLiteral("Also Analyse Again One Track with an ")
                                                : QStringLiteral("Also Analyse Again One Track with a "))
            + kind + QStringLiteral(" Beat Grid");
    }
    return QStringLiteral("Also Analyse Again %1 Tracks with ").arg(edited) + kind + QStringLiteral(" Beat Grids");
}

void BeatGridsController::setIncludeEditedGrids(bool on)
{
    if (!m_stagedIds.isEmpty() || on == includeEditedGrids() || (on && m_summary.edited.isEmpty())) {
        return;
    }
    m_includedEdited = on ? m_summary.edited : QSet<QString>();
    recount();
}

QString BeatGridsController::notInEngineText() const
{
    if (m_notInEngineShown == 0) {
        return {};
    }
    // Preferences' two switches (music/copyBeatGridsToEngine and
    // music/copyWaveformsToEngine): a track Sync after Rekordbox Export adds
    // is new and unanalysed, so it is completed only with both on. The
    // switches are experimental, as this page is, so a reader here sees
    // them.
    return plural(m_notInEngineShown, QStringLiteral("One track here is"), QStringLiteral("tracks here are"))
        + QStringLiteral(" not in the ") + productName(domain::product_names::kEngineDjLibrary)
        + QStringLiteral(" yet, so nothing can be copied to ")
        + (m_notInEngineShown == 1 ? QStringLiteral("it") : QStringLiteral("them"))
        + QStringLiteral(". Sync the libraries first with <a href=\"sync\">Sync after %1 Export</a>, which "
                         "also copies their beat grids and waveforms as it adds them when both are switched on in "
                         "Preferences, or come back here once the libraries are in step.")
            .arg(productName(domain::product_names::kRekordbox));
}

void BeatGridsController::load(const QString &rekordboxPath, const QString &enginePath)
{
    m_rekordboxPath = rekordboxPath;
    m_enginePath = enginePath;
    attachSession();
    // Held or not by this stick's writes now that its paths are known; the
    // rows ask for their reads once the libraries are in, and the preview
    // runs then (the load's end schedules it). A write that ends before
    // that finds nothing to start yet; one that ends after starts both
    // (onWriteStateChanged()).
    const bool held = rowReadsHeld();
    if (held != m_rowReadsHeld) {
        m_rowReadsHeld = held;
        emit readsHeldChanged();
    }
    startLoad();
}

void BeatGridsController::reloadIfStale()
{
    if (!m_libraryStale || m_rekordboxPath.isEmpty() || m_enginePath.isEmpty()) {
        return;
    }
    m_libraryStale = false;
    startLoad();
}

void BeatGridsController::cancelLoad()
{
    if (m_load.busy()) {
        m_load.cancel();
    }
}

void BeatGridsController::startLoad()
{
    const QString key = m_rekordboxPath + QLatin1Char('\n') + m_enginePath;
    if (m_load.busy() && m_load.key() == key) {
        return;
    }
    setErrorMessage({});
    setLoadProgress(0, 0);

    auto reporter = makeMainThreadShared<QtProgressReporter>();
    const auto current = m_load.speaksForNext();
    connect(reporter.get(), &QtProgressReporter::started, this, [this, current](const QString &label, int total) {
        if (current()) {
            m_loadLabel = label;
            setLoadProgress(0, total);
            emit loadProgressChanged();
        }
    });
    connect(reporter.get(), &QtProgressReporter::phaseChanged, this, [this, current](const QString &label) {
        if (current() && m_loadLabel != label) {
            m_loadLabel = label;
            emit loadProgressChanged();
        }
    });
    connect(reporter.get(), &QtProgressReporter::progressed, this, [this, current](int done) {
        if (current()) {
            setLoadProgress(done, m_loadTotal);
        }
    });

    using Request = AsyncRequest<std::shared_ptr<BeatGridLibrary>>;
    Request::Work work = [rekordboxPath = m_rekordboxPath, enginePath = m_enginePath,
                          reporter](application::CancellationToken cancel) {
        return runLoad(rekordboxPath, enginePath, reporter, cancel);
    };
    Request::Ending ending{
        [this](std::shared_ptr<BeatGridLibrary> &&result) {
            if (!result || result->cancelled) {
                emit loadCancelled();
                return;
            }
            if (!result->error.isEmpty()) {
                setErrorMessage(result->error);
                return;
            }
            adoptLibrary(std::move(result));
        },
        [this](const QString &message) { setErrorMessage(message); },
        [this]() { emit loadCancelled(); },
    };
    m_load.start(key, stickRootOf(m_rekordboxPath.isEmpty() ? m_enginePath : m_rekordboxPath), std::move(work),
                 std::move(ending));
}

void BeatGridsController::adoptLibrary(std::shared_ptr<BeatGridLibrary> library)
{
    m_library = std::move(library);
    m_totalTrackCount = static_cast<int>(std::count_if(
        m_library->tracks.begin(), m_library->tracks.end(), [](const BeatGridLibrary::Track &t) { return !t.conflict; }));
    m_playlistNames.clear();
    m_playlistTrackCounts.clear();
    for (const auto &[name, ids] : m_library->playlists) {
        const QString shown = QString::fromStdString(name);
        m_playlistNames << shown;
        m_playlistTrackCounts.insert(shown, static_cast<int>(ids.size()));
    }
    if (m_ledgerError != m_library->ledgerError) {
        m_ledgerError = m_library->ledgerError;
        emit ledgerWarningChanged();
    }
    // A playlist the library no longer has shows every track.
    if (!m_shownPlaylist.isEmpty() && !m_library->playlists.contains(m_shownPlaylist.toStdString())) {
        m_shownPlaylist.clear();
        emit shownPlaylistChanged();
    }
    // Ticks of tracks that can no longer be ticked go (a library read
    // again after another page's save); the others stay.
    QSet<QString> tickable;
    for (const std::string &id : tickableIn(QString())) {
        tickable.insert(QString::fromStdString(id));
    }
    const QSet<QString> ticked = m_ticked;
    m_ticked.intersect(tickable);
    if (m_ticked != ticked) {
        ++m_tickRevision;
        emit ticksChanged();
    }
    m_states.clear();
    ++m_statesRevision;
    emit statesChanged();
    ++m_generation;
    // Another read of the stick: the rows' analyses are read again, from
    // this one.
    forgetRowAnalyses();
    emit libraryChanged();
    if (m_pairingOnly) {
        return;
    }
    rebuildRows();
    recount();
    schedulePreview();
}

bool BeatGridsController::conflictIn(const std::string &id, const QString &playlist) const
{
    const auto at = m_library ? m_library->trackIndex.find(id) : std::map<std::string, size_t>::const_iterator();
    return m_library && at != m_library->trackIndex.end() && inConflict(m_library->tracks[at->second], playlist);
}

bool BeatGridsController::inConflict(const BeatGridLibrary::Track &track, const QString &playlist)
{
    return track.conflict || (!playlist.isEmpty() && track.conflictIn.contains(playlist.toStdString()));
}

const std::vector<std::string> *BeatGridsController::playlistIds(const QString &name) const
{
    if (!m_library || name.isEmpty()) {
        return nullptr;
    }
    const auto it = m_library->playlists.find(name.toStdString());
    return it == m_library->playlists.end() ? nullptr : &it->second;
}

std::vector<std::string> BeatGridsController::tickableIn(const QString &name, bool withConflicts) const
{
    std::vector<std::string> out;
    if (!m_library || m_library->engineTooOld) {
        return out;
    }
    if (name.isEmpty()) {
        for (const auto &track : m_library->tracks) {
            if (track.item >= 0) {
                out.push_back(track.rekordboxId);
            }
        }
        return out;
    }
    if (const auto *ids = playlistIds(name)) {
        std::set<std::string> seen;
        for (const std::string &id : *ids) {
            const auto at = m_library->trackIndex.find(id);
            if (at != m_library->trackIndex.end() && m_library->tracks[at->second].item >= 0
                && (withConflicts || !inConflict(m_library->tracks[at->second], name)) && seen.insert(id).second) {
                out.push_back(id);
            }
        }
    }
    return out;
}

void BeatGridsController::rebuildRows()
{
    std::vector<BeatGridTrackListModel::Row> rows;
    if (m_library && !m_library->engineTooOld) {
        const auto add = [&](const BeatGridLibrary::Track &track) {
            BeatGridTrackListModel::Row row;
            row.rekordboxId = QString::fromStdString(track.rekordboxId);
            row.title = QString::fromStdString(track.title);
            row.artist = QString::fromStdString(track.artist);
            row.bpm = track.bpm;
            row.keyName = QString::fromStdString(track.key);
            row.artworkUrl = track.artworkUrl;
            row.fallbackArtworkUrl = track.fallbackArtworkUrl;
            row.matched = track.item >= 0;
            row.conflict = inConflict(track, m_shownPlaylist);
            describe(row);
            rows.push_back(std::move(row));
        };
        if (const auto *ids = playlistIds(m_shownPlaylist)) {
            rows.reserve(ids->size());
            for (const std::string &id : *ids) {
                if (const auto at = m_library->trackIndex.find(id); at != m_library->trackIndex.end()) {
                    add(m_library->tracks[at->second]);
                }
            }
        } else {
            rows.reserve(m_library->tracks.size());
            for (const auto &track : m_library->tracks) {
                // A track only OneLibrary has is shown in its playlists.
                if (!track.conflict) {
                    add(track);
                }
            }
        }
    }
    int notInEngine = 0;
    for (const auto &row : rows) {
        notInEngine += row.matched || row.conflict ? 0 : 1;
    }
    m_tracks.setRows(std::move(rows));
    if (notInEngine != m_notInEngineShown) {
        m_notInEngineShown = notInEngine;
        emit notInEngineChanged();
    }
}

void BeatGridsController::describe(BeatGridTrackListModel::Row &row) const
{
    row.ticked = m_ticked.contains(row.rekordboxId);
    row.pending = false;
    row.gridState.clear();
    row.gridTone.clear();
    row.gridTip.clear();
    row.waveformState.clear();
    row.waveformTone.clear();
    row.waveformTip.clear();
    row.note.clear();
    row.noteTone.clear();
    if (row.conflict) {
        row.note = QStringLiteral("rekordbox's two lists on this stick do not agree on this track. Export the "
                                  "playlist from rekordbox again, then copy.");
        row.noteTone = QStringLiteral("warn");
        return;
    }
    if (!row.matched) {
        row.note = QStringLiteral("Not in the ") + productName(domain::product_names::kEngineDjLibrary)
            + QStringLiteral(" yet: sync the libraries first");
        row.noteTone = QStringLiteral("muted");
        return;
    }
    if (!m_options.grids && !m_options.waveforms) {
        row.gridState = row.waveformState = QStringLiteral("Not chosen");
        row.gridTone = row.waveformTone = QStringLiteral("muted");
        return;
    }
    const auto state = m_states.find(row.rekordboxId.toStdString());
    if (state == m_states.end()) {
        row.pending = true;
        return;
    }
    const BeatGridTrackState &s = state->second;
    if (s.failed) {
        row.gridState = row.waveformState = QStringLiteral("Could not be read");
        row.gridTone = row.waveformTone = QStringLiteral("danger");
        row.gridTip = row.waveformTip = s.failure;
        return;
    }
    const Words grid = gridWords(s);
    const Words waveform = waveformWords(s);
    row.gridState = grid.text;
    row.gridTone = grid.tone;
    row.gridTip = grid.tip;
    row.waveformState = waveform.text;
    row.waveformTone = waveform.tone;
    row.waveformTip = waveform.tip;
    // A row completed says so in its two columns ("New"); a note under
    // the artist repeating it on every such row was noise.
    if (!s.result.completedRow && notAnalysed(s)) {
        row.note = whyLeftForThePlayer(s);
        row.noteTone = QStringLiteral("warn");
    }
    // The way back, said quietly on the row whatever else it says.
    if (s.facts.kept == application::EngineAnalysisFacts::Kept::Kept) {
        QString kept = QStringLiteral("Engine's analysis kept");
        // What keeps it from going back (#453), said where it is kept.
        using Outcome = application::EngineAnalysisRestoreResult::Outcome;
        if (s.canRestoreAnyway() && s.restore->outcome == Outcome::CuesOffBeat) {
            kept += QStringLiteral(": putting it back would move the beat under %1 set on today's grid")
                        .arg(plural(s.restore->cuesOffBeat, QStringLiteral("1 cue point"), QStringLiteral("cue points")));
        } else if (s.canRestoreAnyway()) {
            kept += QStringLiteral(": its grid could not be compared with the cue points on the track");
        }
        row.restoreAnyway = s.canRestoreAnyway();
        if (row.note.isEmpty()) {
            row.note = kept;
            row.noteTone = QStringLiteral("muted");
        } else {
            row.note += QStringLiteral(". ") + kept;
        }
    }
}

void BeatGridsController::refreshRows()
{
    m_tracks.refresh([this](BeatGridTrackListModel::Row &row) { describe(row); });
}

void BeatGridsController::refreshRows(const QSet<QString> &rekordboxIds)
{
    m_tracks.refresh([this](BeatGridTrackListModel::Row &row) { describe(row); }, rekordboxIds);
}

void BeatGridsController::setShownPlaylist(const QString &name)
{
    const QString wanted = playlistIds(name) ? name : QString();
    if (wanted == m_shownPlaylist) {
        return;
    }
    m_shownPlaylist = wanted;
    emit shownPlaylistChanged();
    rebuildRows();
    schedulePreview();
}

void BeatGridsController::setPairingOnly(bool on)
{
    if (m_pairingOnly == on) {
        return;
    }
    if (loaded()) {
        // Documented as set before load(): the rows and previews of a
        // library already read would be left as they were built.
        qWarning("BeatGridsController: pairingOnly is set before load(); ignored");
        return;
    }
    m_pairingOnly = on;
    emit optionsChanged();
    if (on && m_preview.busy()) {
        m_preview.cancel();
    }
}

void BeatGridsController::setGrids(bool on)
{
    if (m_options.grids == on || !m_stagedIds.isEmpty()) {
        return;
    }
    m_options.grids = on;
    emit optionsChanged();
    invalidateStates();
}

void BeatGridsController::setWaveforms(bool on)
{
    if (m_options.waveforms == on || !m_stagedIds.isEmpty()) {
        return;
    }
    m_options.waveforms = on;
    emit optionsChanged();
    invalidateStates();
}

void BeatGridsController::setReplaceEngineEdits(bool on)
{
    if (m_options.overwriteEngineEdits == on || !m_stagedIds.isEmpty()) {
        return;
    }
    m_options.overwriteEngineEdits = on;
    emit optionsChanged();
    invalidateStates();
}

void BeatGridsController::setReplacePlayerWaveforms(bool on)
{
    if (m_options.overwritePlayerWaveforms == on || !m_stagedIds.isEmpty()) {
        return;
    }
    m_options.overwritePlayerWaveforms = on;
    emit optionsChanged();
    invalidateStates();
}

void BeatGridsController::invalidateStates()
{
    ++m_generation;
    m_states.clear();
    ++m_statesRevision;
    emit statesChanged();
    if (m_pairingOnly) {
        return;
    }
    refreshRows();
    recount();
    schedulePreview();
}

void BeatGridsController::setTicked(const QString &rekordboxId, bool ticked)
{
    if (!m_stagedIds.isEmpty() || !m_library) {
        return;
    }
    const auto at = m_library->trackIndex.find(rekordboxId.toStdString());
    if (at == m_library->trackIndex.end() || m_library->tracks[at->second].item < 0 || m_library->engineTooOld
        || (ticked && inConflict(m_library->tracks[at->second], m_shownPlaylist))) {
        return;
    }
    // Unticking stays open on a conflict row: the tick may have been made in
    // a playlist where the lists agree, and would otherwise be stuck.
    if (ticked == m_ticked.contains(rekordboxId)) {
        return;
    }
    if (ticked) {
        m_ticked.insert(rekordboxId);
    } else {
        m_ticked.remove(rekordboxId);
    }
    ticksMoved();
}

void BeatGridsController::setPlaylistTicked(const QString &name, bool ticked)
{
    if (!m_stagedIds.isEmpty()) {
        return;
    }
    bool moved = false;
    // Unticking also clears a conflict row, which cannot be ticked, so the
    // box and the rows never disagree.
    for (const std::string &id : tickableIn(name, !ticked)) {
        const QString qid = QString::fromStdString(id);
        if (ticked && !m_ticked.contains(qid)) {
            m_ticked.insert(qid);
            moved = true;
        } else if (!ticked && m_ticked.remove(qid)) {
            moved = true;
        }
    }
    if (moved) {
        ticksMoved();
    }
}

void BeatGridsController::ticksMoved()
{
    ++m_tickRevision;
    emit ticksChanged();
    refreshRows();
    recount();
    schedulePreview();
}

int BeatGridsController::playlistCheckState(const QString &name) const
{
    const auto ids = tickableIn(name);
    int ticked = 0;
    for (const std::string &id : ids) {
        ticked += m_ticked.contains(QString::fromStdString(id)) ? 1 : 0;
    }
    if (ticked == 0) {
        return Qt::Unchecked;
    }
    return ticked == static_cast<int>(ids.size()) ? Qt::Checked : Qt::PartiallyChecked;
}

int BeatGridsController::tickablePlaylistTracks(const QString &name) const
{
    return static_cast<int>(tickableIn(name).size());
}

bool BeatGridsController::isOfKind(const BeatGridTrackState &state, const QString &kind) const
{
    if (state.failed) {
        return false;
    }
    if (kind == QLatin1String("unedited")) {
        return !state.result.rowLocked && !state.result.rowEditedOnEngine;
    }
    if (kind == QLatin1String("unanalysed")) {
        return state.result.completedRow || notAnalysed(state) || state.result.analysedNothingStored;
    }
    return false;
}

int BeatGridsController::selectionCount(const QString &kind) const
{
    int count = 0;
    for (const std::string &id : tickableIn(m_shownPlaylist)) {
        const auto state = m_states.find(id);
        if (state == m_states.end()) {
            return -1;
        }
        count += isOfKind(state->second, kind) ? 1 : 0;
    }
    return count;
}

void BeatGridsController::selectOnly(const QString &kind)
{
    if (!m_stagedIds.isEmpty() || selectionCount(kind) <= 0) {
        return;
    }
    bool moved = false;
    for (const std::string &id : tickableIn(m_shownPlaylist, true)) {
        const QString qid = QString::fromStdString(id);
        // A row in conflict may have no state (runPreview skips it unless it
        // was ticked or shown elsewhere) and is never ticked here: it only
        // takes the untick side.
        const auto state = m_states.find(id);
        const bool takesTick = state != m_states.end() && isOfKind(state->second, kind)
            && !conflictIn(id, m_shownPlaylist);
        if (takesTick) {
            if (!m_ticked.contains(qid)) {
                m_ticked.insert(qid);
                moved = true;
            }
        } else if (m_ticked.remove(qid)) {
            moved = true;
        }
    }
    if (moved) {
        ticksMoved();
    }
}

// --- previews ----------------------------------------------------------

void BeatGridsController::schedulePreview()
{
    // Once per turn of the event loop: a playlist ticked and shown in one
    // go asks once.
    if (m_previewScheduled) {
        return;
    }
    m_previewScheduled = true;
    QTimer::singleShot(0, this, [this]() {
        m_previewScheduled = false;
        runPreview();
    });
}

void BeatGridsController::runPreview()
{
    if (!m_library || m_library->engineTooOld || m_pairingOnly || (!m_options.grids && !m_options.waveforms)) {
        if (m_preview.busy()) {
            m_preview.cancel();
        }
        return;
    }
    // Not while a save writes this stick (#371): the preview reads its
    // database and analysis files. Run again when the write is over
    // (onWriteStateChanged()), for what is shown then.
    if (m_rowReadsHeld) {
        return;
    }
    // The tracks shown first, in the list's order, then the ticked ones:
    // every one that can be copied and has no state of this generation.
    std::vector<application::BeatGridCopyItem> items;
    std::set<std::string> wanted;
    const auto want = [&](const std::string &id) {
        if (m_states.contains(id) || wanted.contains(id)) {
            return;
        }
        const auto at = m_library->trackIndex.find(id);
        if (at == m_library->trackIndex.end() || m_library->tracks[at->second].item < 0) {
            return;
        }
        wanted.insert(id);
        items.push_back(m_library->plan.items[static_cast<size_t>(m_library->tracks[at->second].item)]);
    };
    for (const auto &row : m_tracks.rows()) {
        if (!row.conflict) {
            want(row.rekordboxId.toStdString());
        }
    }
    QStringList ticked(m_ticked.begin(), m_ticked.end());
    ticked.sort();
    for (const QString &id : std::as_const(ticked)) {
        want(id.toStdString());
    }
    if (items.empty()) {
        // What a batch still running would work out is known already.
        if (m_preview.busy()) {
            m_preview.cancel();
        }
        setPreviewProgress(0, 0);
        return;
    }

    QCryptographicHash hash(QCryptographicHash::Sha1);
    for (const auto &item : items) {
        hash.addData(QByteArray::fromStdString(item.rekordboxTrackId));
        hash.addData(QByteArrayView("\n"));
    }
    const QString key = QString::number(m_generation) + QLatin1Char(':') + QString::fromLatin1(hash.resultView().toByteArray().toHex());
    if (m_preview.busy() && m_preview.key() == key) {
        return;
    }

    auto reporter = makeMainThreadShared<QtProgressReporter>();
    const auto current = m_preview.speaksForNext();
    connect(reporter.get(), &QtProgressReporter::started, this, [this, current](const QString &, int total) {
        if (current()) {
            setPreviewProgress(0, total);
        }
    });
    connect(reporter.get(), &QtProgressReporter::progressed, this, [this, current](int done) {
        if (current()) {
            setPreviewProgress(done, m_previewTotal);
        }
    });
    // Rows of a batch that was superseded are still true of their
    // generation, so they are taken whichever batch sent them.
    const std::uint64_t generation = m_generation;
    if (!m_previewSink) {
        QPointer<BeatGridsController> self(this);
        m_previewSink = makeMainThreadShared<PreviewSink>([self](std::uint64_t made, PreviewRows rows) {
            if (self) {
                self->takePreviewRows(made, std::move(rows));
            }
        });
    }
    auto sink = std::static_pointer_cast<PreviewSink>(m_previewSink);

    const int itemCount = int(items.size());
    PreviewInput input{m_library, std::move(items), m_options};
    using Request = AsyncRequest<QString>;
    Request::Work work = [input = std::move(input), reporter, sink, generation](application::CancellationToken cancel) {
        return runPreviewBatch(
            input, [&sink, generation](PreviewRows rows) { sink->post(generation, std::move(rows)); }, reporter,
            cancel);
    };
    Request::Ending ending{
        [this, generation](QString &&ledgerError) {
            if (generation == m_generation && ledgerError != m_ledgerError) {
                m_ledgerError = ledgerError;
                emit ledgerWarningChanged();
            }
            setPreviewProgress(0, 0);
        },
        [this](const QString &message) {
            setErrorMessage(message);
            setPreviewProgress(0, 0);
        },
        []() {},
    };
    setErrorMessage({});
    ++m_previewRunsStarted;
    m_preview.restart(key, stickRootOf(m_rekordboxPath), std::move(work), std::move(ending));
}

void BeatGridsController::takePreviewRows(std::uint64_t generation, std::vector<std::pair<std::string, BeatGridTrackState>> rows)
{
    if (generation != m_generation) {
        return;
    }
    QSet<QString> ids;
    for (auto &[id, state] : rows) {
        ids.insert(QString::fromStdString(id));
        m_states[id] = std::move(state);
    }
    ++m_statesRevision;
    emit statesChanged();
    refreshRows(ids);
    recount();
}

void BeatGridsController::recount()
{
    Summary s;
    std::map<QString, int> reasons;
    // By title, in ticked order made stable: the grids left out (#430).
    QStringList offBeat;
    QStringList notCompared;
    int cueSyncHelps = 0;
    QStringList inOrder(m_ticked.begin(), m_ticked.end());
    inOrder.sort();
    for (const QString &id : std::as_const(inOrder)) {
        const auto state = m_states.find(id.toStdString());
        if (state == m_states.end()) {
            ++s.pending;
            continue;
        }
        const BeatGridTrackState &t = state->second;
        if (!t.failed && m_library
            && (t.result.grid.outcome == Outcome::CuesOffBeat
                || t.result.grid.outcome == Outcome::CuesNotCompared)) {
            const auto at = m_library->trackIndex.find(id.toStdString());
            if (at != m_library->trackIndex.end() && m_library->tracks[at->second].item >= 0) {
                // Named as the save's note names it.
                const auto &item = m_library->plan.items[static_cast<std::size_t>(m_library->tracks[at->second].item)];
                cueSyncHelps += t.result.grid.cueSyncHelps ? 1 : 0;
                (t.result.grid.outcome == Outcome::CuesOffBeat ? offBeat : notCompared)
                    << QString::fromStdString(item.title.empty() ? item.stickRelativePath : item.title);
            }
        }
        if (!t.failed) {
            s.kept += t.facts.kept == application::EngineAnalysisFacts::Kept::Kept ? 1 : 0;
            s.restorable += t.canRestore() ? 1 : 0;
            // What "Let the Player Analyse Again" acts on: an analysed row,
            // or one whose kept entry cannot be read, which it clears. A
            // grid locked or moved on the player is asked about first.
            if (t.letPlayerAnalyseNeedsAnswer()) {
                using NotKept = application::LetPlayerAnalyseResult::NotKept;
                s.edited.insert(id);
                s.editedUnreadable += t.letPlayer.gridLocked || t.letPlayer.gridMoved ? 0 : 1;
                s.seabassGridNotKept += t.letPlayer.notKept == NotKept::SeabassGrid ? 1 : 0;
                s.unreadableNotKept += t.letPlayer.notKept == NotKept::UnreadableData ? 1 : 0;
            } else {
                s.analysed += t.canLetPlayerAnalyse() ? 1 : 0;
            }
            if (t.letPlayer.outcome == application::LetPlayerAnalyseResult::Outcome::CannotKeep) {
                auto &[count, reason] = s.cannotKeepFirst[t.letPlayer.obstacle];
                if (count++ == 0) {
                    reason = QString::fromStdString(t.letPlayer.reason);
                }
            }
        }
        if (t.wouldWrite()) {
            ++s.rows;
            s.grids += t.result.grid.outcome == Outcome::Written ? 1 : 0;
            s.waveforms += t.result.waveform == Waveform::Written ? 1 : 0;
            s.completed += t.result.completedRow ? 1 : 0;
            s.playersWaveforms += t.result.waveform == Waveform::PlayersWaveform ? 1 : 0;
        } else {
            ++s.leftAlone;
            ++reasons[leftAloneReason(t)];
        }
    }
    if (!m_options.grids && !m_options.waveforms) {
        // Nothing is worked out; a tick waits for a part to be chosen.
        s = Summary{};
        s.text = QStringLiteral("Choose beat grids, waveforms or both.");
    }
    std::vector<std::pair<QString, int>> ordered(reasons.begin(), reasons.end());
    std::stable_sort(ordered.begin(), ordered.end(), [](const auto &a, const auto &b) { return a.second > b.second; });
    QStringList parts;
    for (const auto &[reason, count] : ordered) {
        s.groups.append(QVariantMap{{QStringLiteral("reason"), reason}, {QStringLiteral("count"), count}});
        parts << QString::number(count) + QLatin1Char(' ') + reason;
    }
    if (s.leftAlone > 0) {
        s.leftAloneText = plural(s.leftAlone, QStringLiteral("One ticked track is left alone"),
                                 QStringLiteral("ticked tracks are left alone"))
            + QStringLiteral(": ") + parts.join(QStringLiteral(", ")) + QLatin1Char('.');
    }
    if (s.playersWaveforms > 0) {
        // Said the same way for a track whose grid is copied all the same.
        const QString kept = plural(s.playersWaveforms,
                                    QStringLiteral("One track to copy keeps the waveform the player drew"),
                                    QStringLiteral("tracks to copy keep the waveform the player drew"))
            + QLatin1Char('.');
        s.leftAloneText = s.leftAloneText.isEmpty() ? kept : s.leftAloneText + QLatin1Char(' ') + kept;
    }
    if (const QString grids = gridsKeptForCuesText(offBeat, notCompared, cueSyncHelps);
        !grids.isEmpty() && (m_options.grids || m_options.waveforms)) {
        s.leftAloneText = s.leftAloneText.isEmpty() ? grids : s.leftAloneText + QLatin1Char(' ') + grids;
    }
    if (s.text.isEmpty()) {
        const int ticked = static_cast<int>(m_ticked.size());
        if (ticked == 0) {
            s.text = QStringLiteral("Nothing is ticked. Tick a playlist or tracks to copy their beat grids and "
                                    "waveforms.");
        } else {
            QStringList what;
            if (m_options.grids) {
                what << plural(s.grids, QStringLiteral("one beat grid"), QStringLiteral("beat grids"));
            }
            if (m_options.waveforms) {
                what << plural(s.waveforms, QStringLiteral("one waveform"), QStringLiteral("waveforms"));
            }
            QString text = plural(ticked, QStringLiteral("One track ticked"), QStringLiteral("tracks ticked"))
                + QStringLiteral(": ") + what.join(QStringLiteral(" and ")) + QStringLiteral(" to copy");
            if (s.completed > 0) {
                text += QStringLiteral(", ")
                    + plural(s.completed, QStringLiteral("one track then loads"), QStringLiteral("tracks then load"))
                    + QStringLiteral(" without analysis");
            }
            text += QLatin1Char('.');
            if (s.pending > 0) {
                text += QStringLiteral(" Still checking ") + plural(s.pending, QStringLiteral("one of them"),
                                                                       QStringLiteral("of them"))
                    + QLatin1Char('.');
            }
            s.text = text;
        }
    }
    if (s.kept > 0) {
        s.engineAnalysisText = QStringLiteral("Engine's own analysis is kept for ")
            + plural(s.kept, QStringLiteral("one ticked track"), QStringLiteral("ticked tracks"));
        if (s.restorable == s.kept) {
            s.engineAnalysisText += QStringLiteral(", ready to be put back.");
        } else {
            s.engineAnalysisText += QStringLiteral("; ") + QString::number(s.restorable)
                + QStringLiteral(" can be put back, the rest changed on the player since.");
        }
    }
    // An answer is for the tracks it was given for (#633): once all are
    // checked and they are others, it is asked again.
    if (s.pending == 0 && m_includedEdited != s.edited) {
        m_includedEdited.clear();
    }
    // Counts only, one sentence a kind; the ways back are the tip's.
    const auto addTo = [](QString &text, const QString &sentence, QLatin1Char between) {
        text += (text.isEmpty() ? QString() : QString(between)) + sentence;
    };
    const auto say = [&](const QString &sentence) { addTo(s.engineAnalysisText, sentence, QLatin1Char(' ')); };
    const auto tip = [&](const QString &sentence) { addTo(s.engineAnalysisTip, sentence, QLatin1Char('\n')); };
    if (const int edited = static_cast<int>(s.edited.size()); edited > 0) {
        const QString what = s.editedUnreadable == 0 ? QStringLiteral("is locked or moved on the player")
            : s.editedUnreadable == edited           ? QStringLiteral("cannot be read")
                                                     : QStringLiteral("is locked, moved on the player or cannot be read");
        if (m_includedEdited == s.edited) {
            say(QStringLiteral("Let the Player Analyse Again includes ")
                + plural(edited, QStringLiteral("one ticked track"), QStringLiteral("ticked tracks"))
                + QStringLiteral(" whose beat grid ") + what + QLatin1Char('.'));
        } else {
            say(QStringLiteral("Let the Player Analyse Again leaves ")
                + plural(edited, QStringLiteral("one ticked track alone: its"), QStringLiteral("ticked tracks alone: their"))
                + QStringLiteral(" beat grid ") + what + QLatin1Char('.'));
        }
        if (s.seabassGridNotKept + s.unreadableNotKept < edited) {
            tip(QStringLiteral("What was analysed or moved on the player is kept on the stick first, and can be put back "
                               "until the player has analysed the track."));
        }
        QStringList notKept;
        if (s.seabassGridNotKept > 0) {
            notKept << plural(s.seabassGridNotKept, QStringLiteral("one beat grid Seabass wrote"),
                              QStringLiteral("beat grids Seabass wrote"));
            tip(QStringLiteral("A beat grid Seabass wrote is not kept; an analysis kept before it was written stays. To "
                               "have the beat grid back, copy it from rekordbox again, or use Analyse Again where Seabass "
                               "analysed the track itself."));
        }
        if (s.unreadableNotKept > 0) {
            notKept << plural(s.unreadableNotKept, QStringLiteral("one beat grid that cannot be read"),
                              QStringLiteral("beat grids that cannot be read"));
            tip(QStringLiteral("A beat grid that cannot be read is not kept where an analysis was kept before: that one "
                               "stays, and can be put back until the player has analysed the track."));
        }
        if (!notKept.isEmpty()) {
            say(QStringLiteral("Not kept for putting back: ") + notKept.join(QStringLiteral(" and ")) + QLatin1Char('.'));
        }
    }
    int cannotKeep = 0;
    for (const auto &[obstacle, found] : s.cannotKeepFirst) {
        const auto &[count, reason] = found;
        cannotKeep += count;
        tip(plural(count, QStringLiteral("One track cannot be taken: "), QStringLiteral("tracks cannot be taken. The first: "))
            + reason + QStringLiteral(". ") + QString::fromStdString(application::cannotKeepAdvice(obstacle)));
    }
    if (cannotKeep > 0) {
        say(QStringLiteral("Let the Player Analyse Again cannot take ")
            + plural(cannotKeep, QStringLiteral("one ticked track, because its"),
                     QStringLiteral("ticked tracks, because their"))
            + QStringLiteral(" analysis cannot be kept on the stick first."));
    }
    m_summary = std::move(s);
    emit summaryChanged();
}

// --- staging and saving ------------------------------------------------

void BeatGridsController::attachSession()
{
    auto *registry = EditSessionRegistry::instance();
    const QString &any = m_rekordboxPath.isEmpty() ? m_enginePath : m_rekordboxPath;
    LibraryEditSession *session = any.isEmpty() ? nullptr : registry->sessionFor(registry->libraryIdForPath(any));
    if (session == m_session) {
        return;
    }
    if (m_session) {
        disconnect(m_session, nullptr, this, nullptr);
    }
    m_session = session;
    emit writingChanged();
    if (!m_session) {
        return;
    }
    connect(m_session, &LibraryEditSession::stateChanged, this, [this]() {
        emit writingChanged();
        emit summaryChanged();
    });
    connect(m_session, &LibraryEditSession::changesDiscarded, this, &BeatGridsController::clearStaged);
    connect(m_session, &LibraryEditSession::changeApplied, this,
            [this](const QString &id) { m_appliedThisSave << id; });
    connect(m_session, &LibraryEditSession::saveFinished, this, &BeatGridsController::onSaveFinished);
    takeBackOwnRest();
}

void BeatGridsController::takeBackOwnRest()
{
    if (!m_session || !m_stagedIds.isEmpty()) {
        return;
    }
    QStringList ids;
    QString action;
    std::shared_ptr<AnalysisSaveTally> tally;
    QSet<QString> tracks;
    QSet<QString> included;
    std::optional<application::AnalysisImportOptions> copyOptions;
    for (const std::shared_ptr<PendingChange> &change : m_session->pendingChanges()) {
        QString kind;
        const application::BeatGridCopyItem *item = nullptr;
        const std::shared_ptr<AnalysisSaveTally> *itsTally = nullptr;
        if (const auto *copy = dynamic_cast<const CopyAnalysisChange *>(change.get())) {
            kind = QStringLiteral("copy");
            item = &copy->item();
            itsTally = &copy->tally();
        } else if (const auto *engine = dynamic_cast<const EngineAnalysisChange *>(change.get())) {
            kind = engine->kind() == EngineAnalysisChange::Kind::Restore ? QStringLiteral("restore")
                                                                          : QStringLiteral("letPlayerAnalyse");
            item = &engine->item();
            itsTally = &engine->tally();
            if (engine->includesEditedGrid() && !item->rekordboxTrackId.empty()) {
                included.insert(QString::fromStdString(item->rekordboxTrackId));
            }
        } else {
            continue;  // another page's change (Sync after Rekordbox Export copies analysis too)
        }
        if (change->owner() != QLatin1String("beat-grids")) {
            continue;
        }
        // One batch is one action; a change of another kind is not taken.
        if (!action.isEmpty() && kind != action) {
            continue;
        }
        action = kind;
        if (!tally) {
            tally = *itsTally;
        }
        if (!copyOptions) {
            if (const auto *copy = dynamic_cast<const CopyAnalysisChange *>(change.get())) {
                copyOptions = copy->options();
            }
        }
        ids << change->id();
        if (!item->rekordboxTrackId.empty()) {
            tracks.insert(QString::fromStdString(item->rekordboxTrackId));
        }
    }
    if (ids.isEmpty()) {
        return;
    }
    m_stagedIds = ids;
    m_stagedAction = action;
    m_tally = tally;
    // The locked and moved grids that rest was told to include (#633).
    m_includedEdited = included;
    // A copy's options, as it was staged: the boxes and the summary say
    // what that rest writes, not the page's defaults. Only on this page:
    // no preference holds them. Restore and Let the Player Analyse Again
    // have none of their own and leave them as they are.
    if (copyOptions
        && (m_options.grids != copyOptions->grids || m_options.waveforms != copyOptions->waveforms
            || m_options.overwriteEngineEdits != copyOptions->overwriteEngineEdits
            || m_options.overwritePlayerWaveforms != copyOptions->overwritePlayerWaveforms)) {
        m_options.grids = copyOptions->grids;
        m_options.waveforms = copyOptions->waveforms;
        m_options.overwriteEngineEdits = copyOptions->overwriteEngineEdits;
        m_options.overwritePlayerWaveforms = copyOptions->overwritePlayerWaveforms;
        emit optionsChanged();
        invalidateStates();
    }
    if (!tracks.isEmpty() && !(m_ticked.contains(tracks) && tracks.contains(m_ticked))) {
        m_ticked = tracks;
        ++m_tickRevision;
        emit ticksChanged();
    }
    emit stagedChanged();
    emit summaryChanged();
}

void BeatGridsController::onSaveFinished(const QVariantMap &summary)
{
    const QStringList applied = std::exchange(m_appliedThisSave, {});
    // What landed, from the changes of this page the session applied:
    // a change rolled back, failed or never reached is not among them, and
    // one skipped at save time recorded nothing written.
    LastSave counted;
    bool ours = false;
    if (m_tally) {
        for (const QString &id : applied) {
            const auto row = m_tally->rowFor(id);
            if (!row) {
                continue;
            }
            ours = true;
            counted.restored += row->restored ? 1 : 0;
            counted.marked += row->markedForPlayer ? 1 : 0;
            counted.grids += row->grid ? 1 : 0;
            counted.waveforms += row->waveform ? 1 : 0;
            counted.completed += row->completed ? 1 : 0;
            counted.tracks += row->grid || row->waveform ? 1 : 0;
        }
    }
    QStringList still;
    for (const QString &id : std::as_const(m_stagedIds)) {
        if (m_session && m_session->hasChange(id)) {
            still << id;
        }
    }
    if (still != m_stagedIds) {
        m_stagedIds = still;
        emit stagedChanged();
    }
    if (m_stagedIds.isEmpty()) {
        m_tally.reset();
    }
    if (ours && (counted.restored > 0 || counted.marked > 0)) {
        QStringList parts;
        if (counted.restored > 0) {
            parts << QStringLiteral("Engine's analysis restored for ")
                    + plural(counted.restored, QStringLiteral("one track"), QStringLiteral("tracks"));
        }
        if (counted.marked > 0) {
            parts << plural(counted.marked, QStringLiteral("One track"), QStringLiteral("tracks"))
                    + QStringLiteral(" left for the player to analyse");
        }
        QString text = parts.join(QStringLiteral(", "));
        const int skipped = summary.value(QStringLiteral("skipped")).toInt();
        if (skipped > 0) {
            text += QStringLiteral(", ") + plural(skipped, QStringLiteral("one track skipped"),
                                                  QStringLiteral("tracks skipped"));
        }
        counted.text = text;
        m_lastSave = counted;
        emit lastSaveChanged();
    } else if (ours) {
        QStringList parts;
        if (counted.grids > 0 || counted.waveforms == 0) {
            parts << plural(counted.grids, QStringLiteral("One beat grid"), QStringLiteral("beat grids"));
        }
        if (counted.waveforms > 0) {
            parts << plural(counted.waveforms, parts.isEmpty() ? QStringLiteral("One waveform") : QStringLiteral("one waveform"),
                            QStringLiteral("waveforms"));
        }
        QString text = parts.join(QStringLiteral(" and ")) + QStringLiteral(" copied");
        if (counted.completed > 0) {
            text += QStringLiteral(", ")
                + plural(counted.completed, QStringLiteral("one track now loads"), QStringLiteral("tracks now load"))
                + QStringLiteral(" without analysis");
        }
        const int skipped = summary.value(QStringLiteral("skipped")).toInt();
        if (skipped > 0) {
            text += QStringLiteral(", ") + plural(skipped, QStringLiteral("one track skipped"),
                                                  QStringLiteral("tracks skipped"));
        }
        counted.text = text;
        m_lastSave = counted;
        emit lastSaveChanged();
    }
    // Whatever the save was (this page's copies, an undo), the rows may
    // have changed: every state is worked out again. Another page's save
    // (Sync after Rekordbox Export adds Engine rows) may also have changed
    // which tracks are in both libraries: the library is read again when
    // the page is in front again (reloadIfStale()).
    if (m_library) {
        if (!ours) {
            m_libraryStale = true;
        }
        invalidateStates();
    }
    if (ours) {
        const bool whole = summary.value(QStringLiteral("error")).toString().isEmpty()
            && summary.value(QStringLiteral("warning")).toString().isEmpty()
            && !summary.value(QStringLiteral("cancelled")).toBool() && summary.value(QStringLiteral("skipped")).toInt() == 0
            && summary.value(QStringLiteral("written")).toInt() == summary.value(QStringLiteral("total")).toInt();
        emit saveCounted(whole);
    }
}

void BeatGridsController::stage()
{
    if (!canStage()) {
        return;
    }
    setErrorMessage({});
    attachSession();
    if (!m_session) {
        setErrorMessage(QStringLiteral("This stick's library could not be identified; nothing was changed."));
        return;
    }
    m_session->setLibraryPaths(m_rekordboxPath, m_enginePath);
    std::vector<std::pair<const application::BeatGridCopyItem *, const BeatGridTrackState *>> chosen;
    std::vector<std::pair<std::string, std::string>> riders;
    QStringList ticked(m_ticked.begin(), m_ticked.end());
    ticked.sort();
    for (const QString &id : std::as_const(ticked)) {
        const auto state = m_states.find(id.toStdString());
        const auto at = m_library->trackIndex.find(id.toStdString());
        if (state == m_states.end() || at == m_library->trackIndex.end() || m_library->tracks[at->second].item < 0) {
            continue;
        }
        const BeatGridTrackState &t = state->second;
        // A ticked row already the same: no change of its own, but its grid
        // goes into the ledger with the batch, as the command line records
        // it, so a ledger that was lost does not leave it taken for the
        // player's own.
        if (!t.failed && t.result.grid.outcome == Outcome::AlreadySame && !t.result.grid.gridFingerprint.empty()
            && !t.options.keepKey.empty()) {
            riders.emplace_back(t.options.keepKey, t.result.grid.gridFingerprint);
        }
        if (!t.wouldWrite() || t.analysisDigest.empty()) {
            continue;
        }
        chosen.emplace_back(&m_library->plan.items[static_cast<size_t>(m_library->tracks[at->second].item)],
                            &state->second);
    }
    if (chosen.empty()) {
        return;
    }
    auto tally = std::make_shared<AnalysisSaveTally>();
    const int count = static_cast<int>(chosen.size());
    std::vector<std::unique_ptr<PendingChange>> changes;
    changes.reserve(chosen.size());
    QStringList ids;
    for (const auto &[item, state] : chosen) {
        auto change = std::make_unique<CopyAnalysisChange>(
            m_library->enginePath, m_library->rekordboxPath, m_library->stickRoot, *item, state->analysisDigest,
            state->options, state->result.overviewFileRelativePath, count, changes.empty(), tally);
        if (changes.empty()) {
            change->setLedgerRiders(std::move(riders));
        }
        if (state->result.grid.outcome == Outcome::CuesOffBeat
            || state->result.grid.outcome == Outcome::CuesNotCompared) {
            change->setGridKeptAtPreview(state->result.grid);
        }
        changes.push_back(std::move(change));
        ids << CopyAnalysisChange::idFor(item->engineTrackId);
    }
    if (!m_session->stageAll(std::move(changes))) {
        return;  // the session said why (another page's edits, or the lock)
    }
    m_tally = tally;
    m_stagedIds = ids;
    m_stagedAction = QStringLiteral("copy");
    emit stagedChanged();
    emit summaryChanged();
}

void BeatGridsController::stageRestore()
{
    if (canRestore()) {
        stageEngineAnalysisChanges(true);
    }
}

void BeatGridsController::stageLetPlayerAnalyse()
{
    if (canLetPlayerAnalyse()) {
        stageEngineAnalysisChanges(false);
    }
}

void BeatGridsController::stageRestoreAnyway(const QString &rekordboxId)
{
    const auto state = m_states.find(rekordboxId.toStdString());
    if (state == m_states.end() || !state->second.canRestoreAnyway() || !m_stagedIds.isEmpty()) {
        return;
    }
    stageEngineAnalysisChanges(true, rekordboxId);
}

void BeatGridsController::stageEngineAnalysisChanges(bool restore, const QString &anywayId)
{
    setErrorMessage({});
    attachSession();
    if (!m_session) {
        setErrorMessage(QStringLiteral("This stick's library could not be identified; nothing was changed."));
        return;
    }
    m_session->setLibraryPaths(m_rekordboxPath, m_enginePath);
    std::vector<std::pair<const application::BeatGridCopyItem *, const BeatGridTrackState *>> chosen;
    QStringList ticked(m_ticked.begin(), m_ticked.end());
    ticked.sort();
    const bool anyway = !anywayId.isEmpty();
    if (anyway) {
        ticked = QStringList{anywayId};
    }
    for (const QString &id : std::as_const(ticked)) {
        const auto state = m_states.find(id.toStdString());
        const auto at = m_library->trackIndex.find(id.toStdString());
        if (state == m_states.end() || at == m_library->trackIndex.end() || m_library->tracks[at->second].item < 0) {
            continue;
        }
        const BeatGridTrackState &t = state->second;
        if (anyway ? !t.canRestoreAnyway()
            : restore ? !t.canRestore()
                      : (!t.canLetPlayerAnalyse() || (t.letPlayerAnalyseNeedsAnswer() && !includeEditedGrids()))) {
            continue;
        }
        chosen.emplace_back(&m_library->plan.items[static_cast<size_t>(m_library->tracks[at->second].item)], &t);
    }
    if (chosen.empty()) {
        return;
    }
    auto tally = std::make_shared<AnalysisSaveTally>();
    const int count = static_cast<int>(chosen.size());
    std::vector<std::unique_ptr<PendingChange>> changes;
    changes.reserve(chosen.size());
    QStringList ids;
    using Kind = EngineAnalysisChange::Kind;
    for (const auto &[item, state] : chosen) {
        const std::string overview = restore && state->restore ? state->restore->overviewFileRelativePath : std::string();
        auto change = std::make_unique<EngineAnalysisChange>(restore ? Kind::Restore : Kind::LetPlayerAnalyse,
                                                             m_library->enginePath, m_library->stickRoot, *item,
                                                             overview, count, changes.empty(), tally);
        // As far as the row said: more cue points off the beat at the save
        // leave the row all the same.
        const bool counted = anyway && state->restore
                             && state->restore->outcome == application::EngineAnalysisRestoreResult::Outcome::CuesOffBeat;
        change->setOverCues(anyway, counted ? state->restore->cuesOffBeat : std::numeric_limits<int>::max());
        if (!restore) {
            // Included only where the page said so: a grid locked or moved
            // after this leaves its track alone at the save.
            application::LetPlayerAnalyseOptions options = state->letPlayerOptions;
            options.includeEditedGrids = state->letPlayerAnalyseNeedsAnswer();
            change->setLetPlayerAnalyse(std::move(options));
        }
        changes.push_back(std::move(change));
        ids << CopyAnalysisChange::idFor(item->engineTrackId);
    }
    if (!m_session->stageAll(std::move(changes))) {
        return;  // the session said why (another page's edits, or the lock)
    }
    m_tally = tally;
    m_stagedIds = ids;
    m_stagedAction = restore ? QStringLiteral("restore") : QStringLiteral("letPlayerAnalyse");
    emit stagedChanged();
    emit summaryChanged();
}

void BeatGridsController::unstage()
{
    if (m_stagedIds.isEmpty()) {
        return;
    }
    if (m_session) {
        m_session->unstageAll(m_stagedIds);
    }
    clearStaged();
}

void BeatGridsController::clearStaged()
{
    if (m_stagedIds.isEmpty()) {
        return;
    }
    m_stagedIds.clear();
    m_tally.reset();
    emit stagedChanged();
    emit summaryChanged();
}

void BeatGridsController::setErrorMessage(const QString &message)
{
    if (m_errorMessage == message) {
        return;
    }
    m_errorMessage = message;
    emit errorMessageChanged();
}

void BeatGridsController::setLoadProgress(int current, int total)
{
    if (m_loadCurrent == current && m_loadTotal == total) {
        return;
    }
    m_loadCurrent = current;
    m_loadTotal = total;
    emit loadProgressChanged();
}

void BeatGridsController::setPreviewProgress(int current, int total)
{
    if (m_previewCurrent == current && m_previewTotal == total) {
        return;
    }
    m_previewCurrent = current;
    m_previewTotal = total;
    emit previewProgressChanged();
}

}  // namespace seabass::gui
