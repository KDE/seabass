// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "metadata_backup_controller.hpp"

#include "gui/edit/edit_session_registry.hpp"
#include "gui/playlist_scope.hpp"
#include "gui/stick_path.hpp"
#include "gui/unsupported_schema.hpp"
#include "gui/future_result.hpp"
#include "gui/main_thread_shared.hpp"
#include "gui/sleep_inhibitor.hpp"

#include <QLoggingCategory>
#include <QtConcurrent/QtConcurrentRun>

#include <filesystem>

#include <algorithm>
#include <exception>
#include <map>
#include <set>
#include <string>
#include <utility>

#include "application/genre_spelling.hpp"
#include "application/use_cases/collapse_catalog_rows.hpp"
#include "domain/metadata_backup_plan.hpp"
#include "domain/metadata_merge.hpp"
#include "domain/unread_cues.hpp"
#include "gui/local_file_url.hpp"
#include "gui/metadata_row_text.hpp"
#include "application/phased_progress.hpp"
#include "gui/qt_path.hpp"
#include "gui/seabass_settings.hpp"
#include "gui/unread_cues_text.hpp"
#include "gui/stick_catalogs.hpp"
#include "infrastructure/local/metadata_analysis_backup.hpp"
#include "infrastructure/paths/seabass_paths.hpp"

namespace seabass::gui
{

namespace fs = std::filesystem;
using infrastructure::local::MetadataSource;
using infrastructure::local::MetadataStore;
using infrastructure::local::StoredTrack;

namespace
{

Q_LOGGING_CATEGORY(lcMetadataBackup, "seabass.metadatabackup", QtInfoMsg)

// One page of the browse list. Big enough that a normal library needs
// one or two, small enough that the first page paints immediately.
constexpr int PageSize = 200;

std::function<void()> &storeGate()
{
    static std::function<void()> gate;
    return gate;
}


// What a backup keeps of the analyses (#149): the one all-or-nothing
// preference, on by default. On, a backup keeps the whole analysis part (beat
// grids, overview and detailed waveforms, where the cue points were first);
// off, none of it. Read on the GUI thread.
infrastructure::local::AnalysisBackupOptions analysisBackupOptions()
{
    infrastructure::local::AnalysisBackupOptions options;
    const QSettings settings = openSeabassSettings();
    options.analyses = settings.value(QStringLiteral("metadataBackup/beatGridsAndWaveforms"), true).toBool();
    return options;
}

// How many of a list the summary names; the log has all.
constexpr int ListedForPage = 20;

// Rows whose tick is taken away, as part of a sentence.
QString noLongerTickedText(int count)
{
    return count == 1 ? QStringLiteral("one of the tracks you picked would now replace something in the backup that may come "
                                       "from another stick or be newer, and is no longer ticked")
                      : QStringLiteral("%1 of the tracks you picked would now replace something in the backup that may come "
                                       "from another stick or be newer, and are no longer ticked")
                            .arg(count);
}

// The problems of a run's analysis phase, as the page's summary lists them:
// the first few, the count beside them says the rest.
QStringList analysisProblemsForPage(const std::vector<std::string> &problems)
{
    QStringList lines;
    for (std::size_t i = 0; i < problems.size() && i < std::size_t(ListedForPage); ++i) {
        lines << QString::fromStdString(problems[i]);
    }
    return lines;
}

// Reads every catalog on the stick, folds them into files, and works out
// what storing them would change. Runs entirely on a background thread --
// no access to the controller.
//
// One bar (#58): every catalog read the cache still has to make, then
// the store read. After a backup it is the backup's own bar, continued
// from where the store left it (`continuing`), so the page sees one bar
// from "Storing" to the refreshed list.
MetadataBackupScanResult runScanTask(QString libraryPath, QString strongId, std::shared_ptr<QtProgressReporter> reporter,
                                      application::CancellationToken cancel,
                                      std::optional<ContinuedBar> continuing,
                                      infrastructure::local::AnalysisBackupOptions analysisOptions)
{
    MetadataBackupScanResult result;
    try {
        const auto readUnits = plannedUnitsForAllStickCatalogs(libraryPath.toStdString(), cancel);
        const size_t ownUnits = readUnits ? *readUnits + 1 : 0;
        const size_t total = continuing ? continuing->total : ownUnits;
        application::PhasedProgress progress(*reporter, "Reading this stick", readUnits ? total : 0,
                                             continuing ? continuing->at : 0, /*announce=*/!continuing);
        const auto read = readAllStickCatalogs(libraryPath.toStdString(), progress, cancel);
        for (const auto &name : read.catalogs.present()) {
            result.catalogsRead << QString::fromStdString(name);
        }
        for (const auto &name : read.failed) {
            result.catalogsUnreadable << QString::fromStdString(name);
        }
        result.enginePlaylistsUnread = read.enginePlaylistsUnread;
        if (result.catalogsRead.isEmpty()) {
            result.errorMessage = result.catalogsUnreadable.isEmpty()
                ? QStringLiteral("No rekordbox or Engine library was found on this stick.")
                : QStringLiteral("None of this stick's catalogs could be read.");
            return result;
        }

        // Rows from every catalog, folded into one Track per file: the
        // three formats are one library, so a file they all list is one
        // proposal holding the union of their cues, not three proposals
        // that each look like a separate track to back up.
        std::vector<domain::Track> rows;
        for (const auto *catalog : {&read.catalogs.rekordbox, &read.catalogs.oneLibrary, &read.catalogs.engine}) {
            if (*catalog) {
                rows.insert(rows.end(), (*catalog)->begin(), (*catalog)->end());
            }
        }
        // Before the fold, so that rekordbox's cues for the same file are
        // still taken.
        auto cuesAtAGuess = domain::takeGuessedCuesAsUnread(rows);
        // OneLibrary's rating and comment left out of the fold, as before
        // its reader read them: see withoutOneLibraryAnnotations().
        auto stickTracks = application::collapseCatalogRows(application::withoutOneLibraryAnnotations(rows));
        // A cover the catalog names but the stick no longer holds would be
        // offered on every run: store() finds nothing to copy, so the row
        // never gets one. Seen on a real stick. Dropped here, before the
        // plan, so the plan stays free of filesystem questions.
        // Nor one that may be another song's (#644): the store keeps the
        // first cover it gets.
        for (auto &track : stickTracks) {
            if (!track.artworkPath.empty()
                && (track.artworkByNumber || !MetadataStore::canTakeArtwork(track.artworkPath))) {
                track.artworkPath.clear();
            }
        }

        // Playlists to filter by, counted off the collapsed files rather
        // than the raw rows: a track three catalogs list belongs to its
        // playlist once, not three times. Sorted, because a std::map is,
        // and a picker whose order changed between scans of the same
        // stick would be its own small bug.
        domain::PlaylistNames playlists;
        playlists.count(stickTracks);
        listPlaylists(playlists, result.playlistNames, result.playlistTrackCounts);

        progress.start("Reading the metadata store", 0);
        MetadataStore store;
        const auto storedTracks = store.readAll();
        // For display only, and fetched separately rather than carried
        // on domain::Track so nothing in the matching or merging can
        // reach for it.
        const auto stickLabels = store.stickLabelsByTrackId();
        // Whose values a backup would replace (#460). For what the page
        // says and Select All leaves, not for the merging either.
        const domain::KnownOrigins origins = store.knownOriginsFor(strongId.toStdString());
        progress.finish();
        result.storedTrackCount = static_cast<int>(storedTracks.size());

        if (cancel.cancelled()) {
            result.cancelled = true;
            return result;
        }

        // When this stick's catalogs were last written. The merge rule
        // consults it only where nothing else separates two copies, but
        // where it does the answer turns on it, so it is read from the
        // files rather than assumed.
        // Each track is compared with the row the Save would write it into.
        MetadataSource source;
        source.stickRoot = pathFromQString(libraryPath).parent_path();
        source.wholeStick = stickTracks;
        source.libraryUnread = !read.failed.empty();
        const std::vector<std::int64_t> rowIds = store.rowIdsFor(stickTracks, source);
        std::vector<std::string> storeRows;
        storeRows.reserve(rowIds.size());
        for (const std::int64_t id : rowIds) {
            storeRows.push_back(id == 0 ? std::string() : std::to_string(id));
        }
        // What only the unread library has would look changed or gone, and
        // the save takes these tracks from the plan (#647).
        std::vector<domain::Track> planned = stickTracks;
        if (!read.failed.empty()) {
            const bool rekordboxUnread = std::find(read.failed.begin(), read.failed.end(), "rekordbox") != read.failed.end();
            std::map<std::string, const domain::Track *> storedById;
            for (const domain::Track &stored : storedTracks) {
                storedById.emplace(stored.sourceId, &stored);
            }
            for (std::size_t i = 0; i < planned.size(); ++i) {
                if (const auto stored = storedById.find(storeRows[i]); stored != storedById.end()) {
                    domain::leaveWhatTheBackupHas(planned[i], *stored->second, rekordboxUnread);
                }
            }
        }
        const std::int64_t libraryAt = catalogsLastModified(libraryPath.toStdString());
        result.plan = domain::planMetadataBackup(
            planned, storedTracks, libraryAt, origins, storeRows,
            [](std::string_view a, std::string_view b) { return application::sameGenre(a, b); },
            [&](const std::string &analysisFile) {
                return infrastructure::local::cuesMayBeLaterThan(libraryAt, source.stickRoot / "PIONEER", analysisFile);
            },
            !read.failed.empty() || !read.enginePlaylistsUnread.empty());
        result.plan.cuesAtAGuess = std::move(cuesAtAGuess);
        // Kept for the save: store() asks how many tracks on the stick
        // share a key, which is not something the ticked ones can answer.
        result.stickTracks = stickTracks;

        // The stored tracks whose beat grids and waveforms the store does
        // not hold as the stick has them (#149): a grid replaced by Analyse
        // again, Copy Beat Grids or a player, with nothing else changed,
        // is still something a Save keeps. Reads the stick's analysis
        // files and Engine's rows; writes nothing.
        // With the box off only what the cost line and the offered box need
        // is read: the file sizes of the detailed waveforms, and whether the
        // store is a newer build. Nothing of the stick's analysis is read or
        // compared, and the phase for it is not shown. Turning the box on
        // counts what there is to keep itself (setBeatGridsAndWaveforms).
        {
            const bool analysesOn = analysisOptions.analyses;
            analysisOptions.analyses = true;
            analysisOptions.countOnly = true;
            analysisOptions.sizesOnly = !analysesOn;
            if (analysesOn) {
                progress.start("Comparing beat grids and waveforms", 0);
            }
            application::NullProgressReporter quiet;
            const auto count = infrastructure::local::backUpAnalyses(
                store, stickTracks, rowIds, source.stickRoot,
                analysisOptions, quiet, cancel);
            if (analysesOn) {
                result.analysesToKeep = count.tracksToKeep;
                result.cueOriginsToKeep = count.cueOriginsKept;
                result.analysesAt = count.analysesAt;
                result.cueOriginsAt = count.cueOriginsAt;
            }
            result.backsUpAnalyses = !store.analysisTablesFromNewerBuild();
            result.detailedWaveformBytes = static_cast<qint64>(count.detailedBytesOnStick);
            result.analysisBytes = static_cast<qint64>(store.analysisBytesOnDisk());
            if (analysesOn) {
                progress.finish();
            }
            if (count.cancelled) {
                result.cancelled = true;
                return result;
            }
        }

        for (auto &proposal : result.plan.proposals) {
            if (proposal.storedId.empty()) {
                continue;
            }
            // storedId is the row id as text, which is how the store
            // spells it on a domain::Track; stoll is safe on anything
            // readAll() produced and guarded for anything that was not.
            try {
                const auto found = stickLabels.find(std::stoll(proposal.storedId));
                if (found != stickLabels.end()) {
                    proposal.storedFrom = found->second;
                }
            } catch (const std::exception &) {
                // No label, so the row simply does not say where its
                // stored copy came from. Not worth failing a scan over.
            }
        }
    } catch (const application::OperationCancelled &) {
        result.cancelled = true;
    } catch (const std::exception &e) {
        result.errorMessage = userFacingReadError(QString::fromUtf8(e.what()));
    }
    return result;
}

// Writes the chosen tracks into the store. Runs entirely on a background
// thread -- no access to the controller.
//
// Takes the tracks rather than re-reading the stick: they were read once
// by the scan the user has been looking at, and reading again would let
// the list they ticked and the write they authorised disagree about a
// stick edited in between.
//
// Its bar (#58) has the re-read that follows planned in as its last
// stretch: the store writes nothing to the stick, so that read is the
// catalogs the cache still has to read (none, as a rule) plus the store
// itself. The result carries the bar for the re-read to continue.
MetadataBackupTaskResult runStoreTask(std::vector<domain::Track> tracks, std::vector<domain::ReplacedValues> replacesAsShown,
                                       std::vector<domain::Track> wholeStick, bool libraryUnread,
                                       std::vector<domain::Track> analysisScope, QString libraryPath, QString libraryId, QString stickLabel,
                                       QString strongId, infrastructure::local::AnalysisBackupOptions analysisOptions,
                                       bool analysesOfScope, std::shared_ptr<QtProgressReporter> reporter,
                                       application::CancellationToken cancel)
{
    MetadataBackupTaskResult result;
    const auto refreshUnits = plannedUnitsForAllStickCatalogs(libraryPath.toStdString());
    // The tracks whose beat grids and waveforms are kept (#149): every
    // stored track in the backup's scope (the picked playlist, else the
    // whole stick), so a grid that changed with nothing else is kept too,
    // and a store an older Seabass filled gains them all; only those
    // stored now where the person unstaged the analyses. The scope is
    // all that is read, kept and counted: a playlist's backup takes
    // nothing of the tracks outside it. What the store already holds of
    // them stays as it is: a record is only ever added to, and the sweep
    // takes only parts no record names, whoever's run it was.
    const bool scopeAnalyses = analysesOfScope && !analysisScope.empty();
    const size_t analysisTracks = !analysisOptions.analyses ? 0 : scopeAnalyses ? analysisScope.size() : tracks.size();
    // The store, then each track's beat grids and waveforms, then the
    // re-read.
    const size_t total = refreshUnits ? tracks.size() + analysisTracks + *refreshUnits + 1 : 0;
    application::PhasedProgress progress(*reporter, "Storing", total, 0, true, /*endsOperation=*/false);
    try {
        MetadataSource source;
        source.stickRoot = pathFromQString(libraryPath).parent_path();
        source.libraryId = libraryId.toStdString();
        source.stickLabel = stickLabel.toStdString();
        source.strongId = strongId.toStdString();
        // Read from the files, not from the rows: the merge rule's last
        // step needs to know whether this stick has been worked on since
        // an entry was stored, and a catalog's mtime is the only date a
        // stick offers.
        source.catalogModifiedAt = catalogsLastModified(libraryPath.toStdString());
        source.wholeStick = std::move(wholeStick);
        source.libraryUnread = libraryUnread;
        source.replacesAsShown = std::move(replacesAsShown);

        MetadataStore store;
        if (!tracks.empty()) {
            result.summary = store.store(tracks, source, progress, cancel);
            for (const std::size_t left : result.summary.leftAlone) {
                result.leftAlone << metadataTrackName(tracks[left]);
            }
        }
        // Beside the rows just stored: each library's beat grid and
        // waveforms (#149). After the rows, since they are keyed on them;
        // a cancel between the two keeps the rows, and so does a failure:
        // they are committed, and the result says what failed after them.
        if (analysisOptions.analyses && !result.summary.cancelled) {
            try {
                const std::vector<domain::Track> &analysed = scopeAnalyses ? analysisScope : tracks;
                const std::vector<std::int64_t> rowIds =
                    scopeAnalyses ? store.rowIdsFor(analysed, source) : result.summary.rowIds;
                progress.start("Storing beat grids and waveforms", analysed.size());
                result.analyses = infrastructure::local::backUpAnalyses(store, analysed, rowIds, source.stickRoot,
                                                                        analysisOptions, progress, cancel);
                progress.finish();
                result.summary.cancelled = result.analyses.cancelled;
            } catch (const application::OperationCancelled &) {
                throw;
            } catch (const std::exception &e) {
                result.analysisError = QString::fromUtf8(e.what());
            }
        }
        result.succeeded = true;
    } catch (const application::OperationCancelled &) {
        result.succeeded = true;
        result.summary.cancelled = true;
    } catch (const std::exception &e) {
        result.errorMessage = userFacingReadError(QString::fromUtf8(e.what()));
    }
    progress.finish();
    if (total > 0) {
        result.bar = ContinuedBar{total, progress.position()};
    }
    return result;
}
}  // namespace

// ---- model ----------------------------------------------------------

StoredTrackListModel::StoredTrackListModel(QObject *parent) : QAbstractListModel(parent) {}

int StoredTrackListModel::rowCount(const QModelIndex &parent) const
{
    return parent.isValid() ? 0 : static_cast<int>(m_rows.size());
}

QHash<int, QByteArray> StoredTrackListModel::roleNames() const
{
    return {
        {TrackIdRole, "trackId"},         {TitleRole, "title"},
        {ArtistRole, "artist"},           {FilenameRole, "filename"},
        {RelativePathRole, "relativePath"}, {DurationTextRole, "durationText"},
        {BpmRole, "bpm"},                 {MusicKeyRole, "musicKey"},
        {RatingRole, "rating"},           {CommentRole, "comment"},
        {CueCountRole, "cueCount"},       {PlaylistCountRole, "playlistCount"},
        {ArtworkUrlRole, "artworkUrl"},   {StickLabelRole, "stickLabel"},
        {SourceFormatRole, "sourceFormat"},
        {UpdatedAtRole, "updatedAt"},
        {StagedForDeletionRole, "stagedForDeletion"},
        {DurationMsRole, "durationMs"},
    };
}

QVariant StoredTrackListModel::data(const QModelIndex &index, int role) const
{
    if (index.row() < 0 || index.row() >= static_cast<int>(m_rows.size())) {
        return {};
    }
    const StoredTrack &row = m_rows[static_cast<std::size_t>(index.row())];
    switch (role) {
    case TrackIdRole:
        return QVariant::fromValue(static_cast<qint64>(row.id));
    case TitleRole:
        return QString::fromStdString(row.title);
    case ArtistRole:
        return QString::fromStdString(row.artist);
    case FilenameRole:
        return QString::fromStdString(row.filename);
    case RelativePathRole:
        return QString::fromStdString(row.relativePath);
    case DurationTextRole:
        return metadataDurationText(row.durationSeconds);
    case BpmRole:
        return row.bpm;
    case MusicKeyRole:
        return QString::fromStdString(row.key);
    case RatingRole:
        // -1, not 0: "unrated" and "rated zero stars" are different
        // facts and the store keeps them apart, so the model must too.
        return row.rating.value_or(-1);
    case CommentRole:
        return QString::fromStdString(row.comment);
    case CueCountRole:
        return row.cueCount;
    case PlaylistCountRole:
        return row.playlistCount;
    case ArtworkUrlRole:
        return toLocalFileUrl(row.artworkPath);
    case StickLabelRole:
        return QString::fromStdString(row.stickLabel);
    case SourceFormatRole:
        return QString::fromStdString(row.sourceFormat);
    case UpdatedAtRole:
        return QString::fromStdString(row.updatedAt);
    case StagedForDeletionRole:
        return m_stagedForDeletion.contains(static_cast<qint64>(row.id));
    case DurationMsRole:
        return row.durationSeconds * 1000.0;
    default:
        return {};
    }
}

void StoredTrackListModel::reset(std::vector<StoredTrack> rows)
{
    beginResetModel();
    m_rows = std::move(rows);
    // The marks stay. They are keyed by store row id, so they cannot
    // land on the wrong track however the list is rebuilt underneath
    // them.
    //
    // They used to be dropped here, on the argument that a mark you
    // cannot see is a mark you might delete by accident -- true, but the
    // cure was worse: reset() is what a changed search term runs
    // through, so typing in the search box silently cleared every tick
    // while the page went on reporting them as staged, because nothing
    // told the controller. One search, and the count and the tick boxes
    // disagreed until you left the page.
    //
    // The floating Save button answers the original worry properly: it
    // carries a live count of everything staged and lists it, so a row
    // filtered or paged out of sight is still visible in the one place
    // that decides. clearStagingFor() handles rows that have genuinely
    // stopped existing.
    endResetModel();
}

void StoredTrackListModel::append(const std::vector<StoredTrack> &rows)
{
    if (rows.empty()) {
        return;
    }
    const int first = static_cast<int>(m_rows.size());
    beginInsertRows(QModelIndex(), first, first + static_cast<int>(rows.size()) - 1);
    m_rows.insert(m_rows.end(), rows.begin(), rows.end());
    endInsertRows();
}

// ---- selection and deletion staging ---------------------------------

qint64 StoredTrackListModel::trackIdAt(int row) const
{
    if (row < 0 || row >= static_cast<int>(m_rows.size())) {
        return 0;
    }
    return static_cast<qint64>(m_rows[static_cast<std::size_t>(row)].id);
}

void StoredTrackListModel::emitRowChanged(int row, const QList<int> &roles)
{
    const QModelIndex at = index(row);
    emit dataChanged(at, at, roles);
}

void StoredTrackListModel::setStagedForDeletion(int row, bool staged)
{
    const qint64 id = trackIdAt(row);
    if (id == 0) {
        return;
    }
    if (staged) {
        m_stagedForDeletion.insert(id);
    } else {
        m_stagedForDeletion.remove(id);
    }
    emitRowChanged(row, {StagedForDeletionRole});
}

void StoredTrackListModel::stageAllLoadedForDeletion()
{
    if (m_rows.empty()) {
        return;
    }
    for (const auto &row : m_rows) {
        m_stagedForDeletion.insert(static_cast<qint64>(row.id));
    }
    emit dataChanged(index(0), index(static_cast<int>(m_rows.size()) - 1), {StagedForDeletionRole});
}

void StoredTrackListModel::clearDeletionStaging()
{
    if (m_stagedForDeletion.isEmpty()) {
        return;
    }
    m_stagedForDeletion.clear();
    if (!m_rows.empty()) {
        emit dataChanged(index(0), index(static_cast<int>(m_rows.size()) - 1), {StagedForDeletionRole});
    }
}

QList<qint64> StoredTrackListModel::stagedForDeletionIds() const
{
    // Straight from the set rather than walked in list order: a row can
    // be staged and then scrolled out of the loaded page, and a delete
    // that quietly dropped it would leave the page reporting a count it
    // did not act on.
    return QList<qint64>(m_stagedForDeletion.begin(), m_stagedForDeletion.end());
}


void StoredTrackListModel::clearStagingFor(const QList<qint64> &trackIds)
{
    for (const qint64 id : trackIds) {
        m_stagedForDeletion.remove(id);
    }
}

QStringList StoredTrackListModel::stagedDescriptions() const
{
    QStringList lines;
    QSet<qint64> described;
    for (const auto &row : m_rows) {
        const qint64 id = static_cast<qint64>(row.id);
        if (!m_stagedForDeletion.contains(id)) {
            continue;
        }
        described.insert(id);
        QString name = QString::fromStdString(row.title.empty() ? row.filename : row.title);
        if (!row.artist.empty()) {
            name = QString::fromStdString(row.artist) + QStringLiteral(" - ") + name;
        }
        lines << QStringLiteral("Forget %1").arg(name);
    }
    // A row can be staged and then filtered or paged out of the loaded
    // list. It still gets deleted, so it still has to be accounted for
    // here -- named where the list can name it, counted where it cannot.
    const int unnamed = m_stagedForDeletion.size() - described.size();
    if (unnamed > 0) {
        lines << QStringLiteral("Forget %1 more not currently listed").arg(unnamed);
    }
    return lines;
}

// ---- controller -----------------------------------------------------

void MetadataBackupController::setStoreGateForTesting(std::function<void()> gate)
{
    storeGate() = std::move(gate);
}

MetadataBackupController::MetadataBackupController(QObject *parent) : QObject(parent)
{
    connect(&m_saveWatcher, &QFutureWatcher<MetadataBackupTaskResult>::finished, this,
            &MetadataBackupController::onSaveFinished);
    connect(EditSessionRegistry::instance(), &EditSessionRegistry::stateChanged, this,
            &MetadataBackupController::onStickWritesChanged);
    refresh();
}

bool MetadataBackupController::stickBeingSaved(const QString &libraryPath) const
{
    return !libraryPath.isEmpty() && EditSessionRegistry::instance()->writingAt(stickRootOf(libraryPath));
}

bool MetadataBackupController::stopWaitingForStick()
{
    if (!m_scanWaitsForStick && !m_saveWaitsForStick && !m_recountWaitsForStick) {
        return false;
    }
    const bool save = m_saveWaitsForStick;
    m_scanWaitsForStick = false;
    m_scanWaitsForStickBar.reset();
    m_saveWaitsForStick = false;
    m_recountWaitsForStick = false;
    emit busyChanged();
    return save;
}

QString MetadataBackupController::sourceStickName() const
{
    return m_sourceStickLabel.isEmpty() ? QStringLiteral("the stick") : QStringLiteral("USB Stick ") + m_sourceStickLabel;
}

void MetadataBackupController::onStickWritesChanged()
{
    const bool written = !m_browsingStore && stickBeingSaved(m_sourceLibraryPath);
    // A save of the stick started while the page reads it (#371): the read
    // is stopped, nothing of it lands on the list, and it runs again once
    // the save is over. What the page had picked to keep stays.
    if (written && m_scan.busy() && !m_scanWaitsForStick) {
        const auto kept = m_keptStaging;
        const bool refreshing = m_refreshingAfterSave;
        const bool saveAfter = m_saveAfterRescan;
        m_scan.cancel();
        m_keptStaging = kept;
        m_refreshingAfterSave = refreshing;
        m_saveAfterRescan = saveAfter;
        m_scanCancelled = false;
        m_scanWaitsForStick = true;
        setCurrentPhase(QStringLiteral("Reading this stick"));
        emit analysisChanged();
        emit busyChanged();
        return;
    }
    if (written && m_recount.busy() && !m_recountWaitsForStick) {
        m_recount.cancel();
        m_recountWaitsForStick = true;
        setCurrentPhase(QStringLiteral("Comparing beat grids and waveforms"));
        emit busyChanged();
        return;
    }
    if ((!m_scanWaitsForStick && !m_saveWaitsForStick && !m_recountWaitsForStick) || written) {
        return;
    }
    const bool scan = m_scanWaitsForStick;
    const bool recount = m_recountWaitsForStick;
    const std::optional<ContinuedBar> bar = m_scanWaitsForStickBar;
    const bool save = stopWaitingForStick();
    // Pulled while it was saved: nothing to read. The page shows the
    // stick unread, as after a read that was stopped, and a Save that
    // waited says it did not run.
    std::error_code ec;
    if (!std::filesystem::exists(pathFromQString(m_sourceLibraryPath), ec)) {
        setCurrentPhase({});
        // A Save waiting for its second read (rescanThenSave()) is dropped
        // too, and what was picked with the list that read replaced.
        const bool saveDropped = scan && m_saveAfterRescan;
        if (scan) {
            endScanWithoutAPlan({});
        }
        if (save || saveDropped) {
            setErrorMessage(QStringLiteral("Nothing was backed up: %1 was taken out while the Save waited for a "
                                           "save of it to finish. %2")
                                .arg(sourceStickName(),
                                     save ? QStringLiteral("What you picked stays picked: put the stick back and "
                                                           "press Save again.")
                                          : QStringLiteral("Put the stick back, pick it again and press Save.")));
        }
        return;
    }
    if (scan) {
        launchScan(bar);
    } else if (recount) {
        startRecount(beatGridsAndWaveforms());
    } else if (save) {
        rescanThenSave();
    }
}

void MetadataBackupController::rescanThenSave()
{
    const QString playlist = m_playlist;
    const auto ticked = m_proposalModel.stagedAsShown();
    const bool analysesUnstaged = m_analysesUnstagedByHand;
    startScan(m_sourceLibraryPath, m_sourceLibraryId, m_sourceStickLabel);
    // After startScan(), which clears them for a stick it switches to.
    m_playlist = playlist;
    m_keptStaging = ticked;
    m_saveAfterRescan = true;
    m_rescanTicked.clear();
    for (const auto &[key, shown] : ticked) {
        m_rescanTicked.insert(key);
    }
    m_rescanAnalysesUnstaged = analysesUnstaged;
    emit filterChanged();
    emit busyChanged();
}

MetadataBackupController::~MetadataBackupController()
{
    m_cancel.cancel();
    // awaitQuietly(), not waitForFinished(): a destructor is noexcept,
    // and waitForFinished() rethrows whatever the task stored, so
    // leaving this page while its scan had thrown called std::terminate
    // straight out of the unwinder. That crash is why the helper exists
    // (see future_result.hpp); every other controller here uses it.
    // isRunning() is dropped with it -- awaitQuietly() on a watcher with
    // no future is a no-op, and the check invited the raw call back.
    // The scan is m_scan's: it cancels its worker and lets it go.
    awaitQuietly(m_saveWatcher);
}

int MetadataBackupController::pendingCount() const
{
    int count = stagedAddCount() + stagedForDeletionCount() + analysisTracksToKeep();
    if (m_analysesStaged && stagedAddCount() > 0) {
        // A track staged and also with an analysis to keep is one change.
        count -= m_proposalModel.stagedAmong(m_analysisKeys);
    }
    return count;
}

void MetadataBackupController::rememberAnalysisKeys()
{
    m_analysisKeys.clear();
    for (const auto *list : {&m_analysesAt, &m_cueOriginsAt}) {
        for (const std::size_t at : *list) {
            if (at < m_stickTracks.size()) {
                m_analysisKeys.insert(backupTrackKey(m_stickTracks[at]));
            }
        }
    }
}

bool MetadataBackupController::inPickedPlaylist(const domain::Track &track) const
{
    if (m_playlist.isEmpty()) {
        return true;
    }
    const domain::PlaylistChoice wanted(m_playlist.toStdString(), {});
    return std::any_of(track.playlists.begin(), track.playlists.end(),
                       [&wanted](const domain::PlaylistMembership &member) { return wanted.holds(member); });
}

std::vector<domain::Track> MetadataBackupController::stickTracksInScope() const
{
    if (m_playlist.isEmpty()) {
        return m_stickTracks;
    }
    std::vector<domain::Track> tracks;
    for (const domain::Track &track : m_stickTracks) {
        if (inPickedPlaylist(track)) {
            tracks.push_back(track);
        }
    }
    return tracks;
}

int MetadataBackupController::analysesToKeep() const
{
    if (!m_analysesStaged) {
        return 0;
    }
    if (m_playlist.isEmpty()) {
        return m_analysesToKeep;
    }
    return static_cast<int>(std::count_if(m_analysesAt.begin(), m_analysesAt.end(), [this](std::size_t at) {
        return at < m_stickTracks.size() && inPickedPlaylist(m_stickTracks[at]);
    }));
}

int MetadataBackupController::cueOriginsToKeep() const
{
    if (!m_analysesStaged) {
        return 0;
    }
    if (m_playlist.isEmpty()) {
        return m_cueOriginsToKeep;
    }
    return static_cast<int>(std::count_if(m_cueOriginsAt.begin(), m_cueOriginsAt.end(), [this](std::size_t at) {
        return at < m_stickTracks.size() && inPickedPlaylist(m_stickTracks[at]);
    }));
}

int MetadataBackupController::analysisTracksToKeep() const
{
    if (!m_analysesStaged) {
        return 0;
    }
    std::set<std::size_t> tracks(m_analysesAt.begin(), m_analysesAt.end());
    tracks.insert(m_cueOriginsAt.begin(), m_cueOriginsAt.end());
    return static_cast<int>(std::count_if(tracks.begin(), tracks.end(), [this](std::size_t at) {
        return at < m_stickTracks.size() && inPickedPlaylist(m_stickTracks[at]);
    }));
}

QString MetadataBackupController::storeLocation() const
{
    return pathToQString(MetadataStore::defaultDatabasePath().parent_path());
}

QString MetadataBackupController::state() const
{
    // The one string SaveOverlayButton compares against. It disables
    // itself while a save is in flight and keeps itself visible, which
    // is exactly the behaviour wanted here.
    return m_writing ? QStringLiteral("writing") : QStringLiteral("idle");
}

QStringList MetadataBackupController::pendingDescriptions() const
{
    QStringList lines = m_proposalModel.stagedDescriptions();
    if (analysesToKeep() > 0) {
        lines << QStringLiteral("Keep the beat grids and waveforms of %1 stored track(s)").arg(analysesToKeep());
    }
    if (cueOriginsToKeep() > 0) {
        lines << (cueOriginsToKeep() == 1
                      ? QStringLiteral("Keep where the cue points of 1 track were first")
                      : QStringLiteral("Keep where the cue points of %1 tracks were first").arg(cueOriginsToKeep()));
    }
    lines << m_browseModel.stagedDescriptions();
    return lines;
}

MetadataStore *MetadataBackupController::store()
{
    if (!m_store) {
        try {
            m_store = std::make_unique<MetadataStore>();
        } catch (const std::exception &e) {
            setErrorMessage(userFacingReadError(QString::fromUtf8(e.what())));
            return nullptr;
        }
    }
    return m_store.get();
}

void MetadataBackupController::refresh()
{
    auto *db = store();
    if (!db) {
        return;
    }
    try {
        m_storedTrackCount = db->trackCount();
        m_matchCount = m_search.isEmpty() ? m_storedTrackCount : db->trackCount(m_search.toStdString());
        m_artworkBytes = static_cast<qint64>(db->artworkBytesOnDisk());
        m_browseModel.reset(db->browse(m_search.toStdString(), PageSize, 0));
        emit storeChanged();
        // The marks survive a reset now, so the count that depends on
        // them has to be re-announced with the list. Leaving this out is
        // what made a search clear every tick box on screen while the
        // page went on insisting three tracks were staged.
        emit selectionChanged();
    } catch (const std::exception &e) {
        setErrorMessage(userFacingReadError(QString::fromUtf8(e.what())));
    }
}

// ---- choosing what the list shows ------------------------------------

bool MetadataBackupController::selectStick(const QString &libraryPath, const QString &libraryId,
                                            const QString &stickLabel)
{
    // The stick the save is writing from, picked again while it writes:
    // the last choice wins, so a different stick asked for in between is
    // no longer wanted. The save's own rescan answers this one.
    if (m_saving && !m_browsingStore && m_sourceLibraryPath == libraryPath) {
        m_scanAfterSave.reset();
    }
    // Same stick, already scanned: nothing to do, and re-scanning would
    // throw away staging for no reason.
    if (!m_browsingStore && m_sourceLibraryPath == libraryPath && m_hasScanned) {
        return true;
    }
    // Staged by the person: the analyses a scan stages are counted again
    // by the next one, so they are no reason to ask.
    if (stagedAddCountAll() + stagedForDeletionCount() > 0) {
        // The page puts the question; this only refuses. Staging was
        // decided against numbers a new scan replaces, so carrying it
        // over would stage a choice made about a different stick.
        return false;
    }
    startScan(libraryPath, libraryId, stickLabel);
    return true;
}

void MetadataBackupController::discardStagingAndSelectStick(const QString &libraryPath, const QString &libraryId,
                                                             const QString &stickLabel)
{
    clearAllStaging();
    startScan(libraryPath, libraryId, stickLabel);
}

void MetadataBackupController::startScan(const QString &libraryPath, const QString &libraryId,
                                          const QString &stickLabel, std::optional<ContinuedBar> continuing)
{
    m_refreshingAfterSave = false;
    m_keptStaging.clear();
    // The last choice wins: a read waiting for another stick's save is
    // no longer wanted, nor a Save that waited for it, which is said once
    // the page has moved on.
    const QString leftName = sourceStickName();
    const bool saveDropped = stopWaitingForStick() || std::exchange(m_saveAfterRescan, false);
    // A save is writing the store: the stick is read once it is over,
    // from the save's own ending. Dropped here, as it used to be, the page
    // was told yes and then shown the stick it had just left.
    if (m_saving) {
        if (!m_browsingStore && libraryPath == m_sourceLibraryPath) {
            m_scanAfterSave.reset();  // the save's own rescan is this read
        } else {
            m_scanAfterSave = ScanRequest{libraryPath, libraryId, stickLabel};
        }
        return;
    }
    // Already reading this stick: that read answers this request too.
    // Starting again would throw away a read half done for the same
    // answer.
    if (!m_browsingStore && m_scan.busy() && m_scan.key() == libraryPath) {
        m_sourceLibraryId = libraryId;
        m_sourceStickLabel = stickLabel;
        emit sourceChanged();
        return;
    }
    m_recount.cancel();
    setErrorMessage({});
    if (saveDropped) {
        setErrorMessage(QStringLiteral("Nothing was backed up from %1: another stick was picked while the Save "
                                       "waited for a save of it to finish. Pick it again to back it up.")
                            .arg(leftName));
    }
    m_sourceLibraryPath = libraryPath;
    m_sourceLibraryId = libraryId;
    m_sourceStickLabel = stickLabel;
    m_browsingStore = false;
    m_hasScanned = false;
    m_scanCancelled = false;
    m_catalogsUnreadable.clear();
    m_playlistsUnreadNote.clear();
    m_unreadCuesNote.clear();
    // The playlist filter belonged to the stick being left. Keeping it
    // would silently narrow the new stick's list by a playlist that may
    // not even exist on it.
    m_playlist.clear();
    m_playlistNames.clear();
    m_playlistTrackCounts.clear();
    m_proposalModel.clear();
    m_analysesToKeep = 0;
    m_cueOriginsToKeep = 0;
    m_analysesAt.clear();
    m_cueOriginsAt.clear();
    m_analysisKeys.clear();
    m_analysesStaged = false;
    m_analysesUnstagedByHand = false;
    emit sourceChanged();
    emit filterChanged();
    emit analysisChanged();
    emit selectionChanged();

    if (!continuing) {
        setProgress(0, 0);
    }
    setCurrentPhase(QStringLiteral("Reading this stick"));
    launchScan(continuing);
}

void MetadataBackupController::launchScan(std::optional<ContinuedBar> continuing)
{
    const QString libraryPath = m_sourceLibraryPath;
    // The stick is being saved (#371): read halfway, the list would mix
    // the library before and after. Read once the save is over.
    if (stickBeingSaved(libraryPath)) {
        m_scan.cancel();
        m_scanWaitsForStick = true;
        m_scanWaitsForStickBar = continuing;
        emit busyChanged();
        return;
    }
    // Any other read still outstanding is superseded by this one: its
    // worker is told to stop and whatever it returns is dropped, so a
    // list for the stick the page left can never land under this one.
    auto reporter = makeReporter(m_scan.speaksForNext());
    const QString stickRoot = stickRootOf(libraryPath);
    m_sourceStrongId = EditSessionRegistry::instance()->strongStickIdentityAt(stickRoot);
    m_scan.start(
        libraryPath, stickRoot,
        [libraryPath, strongId = m_sourceStrongId, reporter, continuing, analysisOptions = stickAnalysisOptions()](application::CancellationToken cancel) {
            return runScanTask(libraryPath, strongId, reporter, cancel, continuing, analysisOptions);
        },
        {
            [this](MetadataBackupScanResult &&result) { onScanFinished(std::move(result)); },
            [this](const QString &message) { endScanWithoutAPlan(message); },
            [this]() { endScanWithoutAPlan({}); },
        });
}

bool MetadataBackupController::browseStore()
{
    if (m_browsingStore) {
        return true;
    }
    if (stagedAddCountAll() + stagedForDeletionCount() > 0) {
        return false;
    }
    discardStagingAndBrowseStore();
    return true;
}

void MetadataBackupController::discardStagingAndBrowseStore()
{
    // The store is the last choice: a stick asked for during a save is
    // not read after it.
    m_scanAfterSave.reset();
    const QString leftName = sourceStickName();
    const bool saveDropped = stopWaitingForStick() || std::exchange(m_saveAfterRescan, false);
    // A stick still being read is not what the list shows any more; its
    // plan must not land over the store's rows.
    m_scan.cancel();
    m_recount.cancel();
    clearAllStaging();
    m_browsingStore = true;
    m_hasScanned = false;
    m_scanCancelled = false;
    m_catalogsUnreadable.clear();
    m_playlistsUnreadNote.clear();
    m_unreadCuesNote.clear();
    m_sourceLibraryPath.clear();
    m_sourceLibraryId.clear();
    m_sourceStrongId.clear();
    m_sourceStickLabel.clear();
    m_playlist.clear();
    m_playlistNames.clear();
    m_playlistTrackCounts.clear();
    m_proposalModel.clear();
    m_analysesToKeep = 0;
    m_cueOriginsToKeep = 0;
    m_analysesAt.clear();
    m_cueOriginsAt.clear();
    m_analysisKeys.clear();
    m_analysesStaged = false;
    m_analysesUnstagedByHand = false;
    emit sourceChanged();
    emit filterChanged();
    emit analysisChanged();
    refresh();
    if (saveDropped) {
        setErrorMessage(QStringLiteral("Nothing was backed up from %1: the backups on this computer were opened "
                                       "while the Save waited for a save of it to finish. Pick the stick again to "
                                       "back it up.")
                            .arg(leftName));
    }
}

infrastructure::local::AnalysisBackupOptions MetadataBackupController::stickAnalysisOptions() const
{
    auto options = analysisBackupOptions();
    options.libraryId = m_sourceLibraryId.toStdString();
    options.stickLabel = m_sourceStickLabel.toStdString();
    return options;
}

bool MetadataBackupController::beatGridsAndWaveforms() const
{
    return analysisBackupOptions().analyses;
}

void MetadataBackupController::setBeatGridsAndWaveforms(bool on)
{
    if (busy() || on == beatGridsAndWaveforms()) {
        return;
    }
    bool stored = false;
    {
        QSettings settings = openSeabassSettings();
        settings.setValue(QStringLiteral("metadataBackup/beatGridsAndWaveforms"), on);
        settings.sync();
        stored = settings.status() == QSettings::NoError;
        if (!stored) {
            // The settings of this process share one in-memory copy of the
            // file: take the unstored value out of it, or every read after
            // this one still says what the file does not.
            settings.setValue(QStringLiteral("metadataBackup/beatGridsAndWaveforms"), !on);
        }
    }
    // What a backup will do is what the store says, so what the box shows
    // is read back from it: a switch that was not stored is no switch.
    if (!stored || beatGridsAndWaveforms() != on) {
        setErrorMessage(QStringLiteral("The beat grids and waveforms setting could not be saved, so it stays %1. "
                                           "Seabass could not write its settings file. Check that this computer's disk is not full, then try again.")
                            .arg(beatGridsAndWaveforms() ? QStringLiteral("on") : QStringLiteral("off")));
        emit beatGridsAndWaveformsChanged();
        return;
    }
    emit beatGridsAndWaveformsChanged();
    if (!detailedWaveformsOffered()) {
        return;
    }
    if (!on) {
        // Nothing of the analysis part is kept any more: no count, no
        // pending change. The ticks on the list stay.
        m_analysesToKeep = 0;
        m_cueOriginsToKeep = 0;
        m_analysesAt.clear();
        m_cueOriginsAt.clear();
        m_analysisKeys.clear();
        m_analysesStaged = false;
        emit selectionChanged();
        return;
    }
    startRecount(on);
}

void MetadataBackupController::startRecount(bool on)
{
    // Only the count of what there is to keep turns on it: not a scan,
    // which would drop every tick on the list.
    setProgress(0, 0);
    setCurrentPhase(QStringLiteral("Comparing beat grids and waveforms"));
    m_recount.start(
        m_sourceLibraryPath + (on ? QStringLiteral("\non") : QStringLiteral("\noff")), stickRootOf(m_sourceLibraryPath),
        [tracks = m_stickTracks, libraryPath = m_sourceLibraryPath, libraryUnread = !m_catalogsUnreadable.isEmpty(),
         options = stickAnalysisOptions()](application::CancellationToken cancel) mutable {
            options.countOnly = true;
            MetadataSource source;
            source.stickRoot = pathFromQString(libraryPath).parent_path();
            source.wholeStick = tracks;
            source.libraryUnread = libraryUnread;
            MetadataStore store;
            application::NullProgressReporter quiet;
            return infrastructure::local::backUpAnalyses(store, tracks, store.rowIdsFor(tracks, source),
                                                         source.stickRoot, options, quiet, cancel);
        },
        {
            [this](infrastructure::local::AnalysisBackupSummary &&count) {
                setCurrentPhase({});
                if (count.cancelled) {
                    return;
                }
                // Unstaged by hand, they stay so, through the box turned off
                // and on again.
                const bool unstaged = m_analysesUnstagedByHand;
                m_analysesToKeep = count.tracksToKeep;
                m_cueOriginsToKeep = count.cueOriginsKept;
                m_analysesAt = count.analysesAt;
                m_cueOriginsAt = count.cueOriginsAt;
                rememberAnalysisKeys();
                m_analysesStaged = !unstaged && m_analysesToKeep + m_cueOriginsToKeep > 0;
                emit selectionChanged();
            },
            [this](const QString &message) {
                setCurrentPhase({});
                setErrorMessage(message);
            },
            [this]() { setCurrentPhase({}); },
        });
}

void MetadataBackupController::cancel()
{
    if (m_scanWaitsForStick || m_saveWaitsForStick || m_recountWaitsForStick) {
        const bool scan = m_scanWaitsForStick;
        stopWaitingForStick();
        setCurrentPhase({});
        if (scan) {
            endScanWithoutAPlan({});
        }
        return;
    }
    if (m_recount.busy()) {
        m_recount.cancel();
        return;
    }
    if (m_scan.busy()) {
        // Over at once for the page, whatever the worker is in the middle
        // of; see AsyncRequest.
        m_scan.cancel();
        return;
    }
    m_cancel.cancel();
}

void MetadataBackupController::endScanWithoutAPlan(const QString &errorMessage)
{
    // A Save waiting for this read does not run; its error, if any, says
    // why, and a Cancel was asked for.
    m_saveAfterRescan = false;
    setCurrentPhase({});
    m_stickTracks.clear();
    m_keptStaging.clear();
    if (!errorMessage.isEmpty()) {
        setErrorMessage(errorMessage);
    }
    // There is no plan, and the page must not pretend one is coming:
    // without this hasScanned stayed false with the stick still selected,
    // and the page sat on "Reading X..." with an empty list, looking hung.
    m_scanCancelled = true;
    emit analysisChanged();
}

void MetadataBackupController::onScanFinished(MetadataBackupScanResult &&result)
{
    if (!result.errorMessage.isEmpty() || result.cancelled) {
        endScanWithoutAPlan(result.errorMessage);
        return;
    }
    setCurrentPhase({});
    m_stickTracks = std::move(result.stickTracks);

    // Catalogs that are on the stick but could not be read. Not an error
    // -- what was read is still worth storing -- but the tracks only the
    // unreadable one held are silently missing from this plan, and a
    // user who believes their Engine cues were just backed up when
    // Engine was never opened has been misled.
    m_catalogsUnreadable = result.catalogsUnreadable;
    m_playlistsUnreadNote = result.enginePlaylistsUnread.empty()
        ? QString()
        : enginePlaylistsUnreadMessage(result.enginePlaylistsUnread, QStringLiteral("no playlists are backed up this time"),
                                       QStringLiteral("this stick's"),
                                       QStringLiteral("The backup keeps the playlists it has, and everything else is backed "
                                                      "up as usual."));
    // The page names it, and this says what it means.
    if (!m_catalogsUnreadable.isEmpty()) {
        m_playlistsUnreadNote = QStringLiteral(
            "Because not every library on this stick could be read, this backup only adds what the backup does not have "
            "yet. No playlists are backed up this time, and the playlists, cues, genres, ratings, comments and play counts "
            "already in the backup stay as they are. If another program was using the library just now, wait until it is "
            "done and pick the stick again. If it still cannot be read then, that library is damaged: restore the stick "
            "from a backup, or export to it again.");
    }
    m_scanCancelled = false;
    m_storedTrackCount = result.storedTrackCount;
    m_tracksSeen = result.plan.tracksSeen;
    m_alreadyCurrent = result.plan.alreadyCurrent;
    m_unreadCuesNote = unreadCuesText(result.plan);
    m_withoutIdentity = result.plan.withoutIdentity;
    m_otherCopies = result.plan.otherCopies;
    m_playlistNames = result.playlistNames;
    m_playlistTrackCounts = result.playlistTrackCounts;
    m_proposalModel.setProposals(result.plan.proposals);
    const int noLongerTicked = m_proposalModel.restage(std::exchange(m_keptStaging, {}));
    m_proposalModel.setFilter(m_search, m_playlist);
    m_analysesToKeep = result.analysesToKeep;
    m_cueOriginsToKeep = result.cueOriginsToKeep;
    m_analysesAt = std::move(result.analysesAt);
    m_cueOriginsAt = std::move(result.cueOriginsAt);
    rememberAnalysisKeys();
    m_analysesStaged = m_analysesToKeep + m_cueOriginsToKeep > 0;
    m_analysesUnstagedByHand = false;
    m_backsUpAnalyses = result.backsUpAnalyses;
    m_detailedWaveformBytes = result.detailedWaveformBytes;
    m_analysisBytes = result.analysisBytes;
    m_hasScanned = true;
    emit analysisChanged();
    emit selectionChanged();
    // storedTrackCount's NOTIFY is storeChanged, not analysisChanged.
    // The browse summary and the stored list's empty state both read it,
    // and without this they kept the previous number until something
    // else happened to emit it.
    emit storeChanged();
    if (std::exchange(m_saveAfterRescan, false)) {
        if (m_rescanAnalysesUnstaged) {
            m_analysesStaged = false;
            m_analysesUnstagedByHand = true;
            emit selectionChanged();
        }
        const auto now = m_proposalModel.stagedAsShown();
        const auto gone = std::count_if(m_rescanTicked.begin(), m_rescanTicked.end(),
                                        [&now](const std::string &key) { return !now.contains(key); })
            - noLongerTicked;
        m_rescanTicked.clear();
        if (gone == 0 && noLongerTicked == 0) {
            // The same tracks, as the stick has them now.
            beginSave();
            return;
        }
        QStringList why;
        if (gone > 0) {
            why << (gone == 1 ? QStringLiteral("one of the tracks you picked is no longer offered for backup")
                              : QStringLiteral("%1 of the tracks you picked are no longer offered for backup").arg(gone));
        }
        if (noLongerTicked > 0) {
            why << noLongerTickedText(noLongerTicked);
        }
        setErrorMessage(QStringLiteral("The stick or the backup changed while the Save waited for a save of the stick: %1. "
                                       "Nothing was backed up yet: check the list and press Save again.")
                            .arg(why.join(QStringLiteral("; "))));
        emit saveLeftWork();
    } else if (noLongerTicked > 0) {
        emit actionFeedback(QStringLiteral("The stick or the backup changed: %1. Check the list, and tick again what you "
                                           "want backed up.")
                                .arg(noLongerTickedText(noLongerTicked)),
                            false);
    }
}

// ---- staging ---------------------------------------------------------

void MetadataBackupController::toggleStagedForAdd(int row)
{
    const int index = m_proposalModel.sourceIndexOfRow(row);
    if (index < 0) {
        return;
    }
    m_proposalModel.setStaged(index, !m_proposalModel.isStaged(index));
    emit selectionChanged();
}

void MetadataBackupController::stageAllForAdd()
{
    const int left = m_proposalModel.stageAll();
    m_analysesStaged = m_analysesToKeep + m_cueOriginsToKeep > 0;
    m_analysesUnstagedByHand = false;
    emit selectionChanged();
    if (left > 0) {
        emit actionFeedback(left == 1
                                ? QStringLiteral("1 track was left as it is: backing it up would replace cues, their "
                                                 "names, a rating or a comment in the backup that may come from another stick or be newer. "
                                                 "Tick it by hand to back it up.")
                                : QStringLiteral("%1 tracks were left as they are: backing them up would replace cues, "
                                                 "their names, ratings or comments in the backup that may come from another stick or be newer. "
                                                 "Tick them by hand to back them up.")
                                      .arg(left),
                            false);
    }
}

void MetadataBackupController::unstageAllForAdd()
{
    m_proposalModel.unstageAll();
    m_analysesStaged = false;
    m_analysesUnstagedByHand = true;
    emit selectionChanged();
}

void MetadataBackupController::toggleStagedForDeletion(int row)
{
    const qint64 id = m_browseModel.trackIdAt(row);
    if (id == 0) {
        return;
    }
    m_browseModel.setStagedForDeletion(row, !m_browseModel.isStagedForDeletion(id));
    emit selectionChanged();
}

void MetadataBackupController::stageAllForDeletion()
{
    m_browseModel.stageAllLoadedForDeletion();
    emit selectionChanged();
}

void MetadataBackupController::clearDeletionStaging()
{
    m_browseModel.clearDeletionStaging();
    emit selectionChanged();
}

void MetadataBackupController::clearAllStaging()
{
    m_browseModel.clearDeletionStaging();
    // Everything, the rows outside the picked playlist too: this is Clear
    // and Discard, not the toolbar's Unstage all.
    m_proposalModel.unstageEverything();
    m_analysesStaged = false;
    m_analysesUnstagedByHand = false;
    emit selectionChanged();
}

// ---- committing ------------------------------------------------------

void MetadataBackupController::save()
{
    if (busy() || pendingCount() == 0) {
        return;
    }
    if (stagedForDeletionCount() > 0) {
        // Adding to a backup is safe and reversible; taking something
        // out of one is neither, and what goes may be the only copy
        // left. The page asks, then calls saveConfirmed().
        emit deletionConfirmationRequired();
        return;
    }
    beginSave();
}

void MetadataBackupController::saveConfirmed()
{
    if (busy() || pendingCount() == 0) {
        return;
    }
    beginSave();
}

void MetadataBackupController::beginSave()
{
    setErrorMessage({});
    m_hasResult = false;
    m_lastRun.clear();
    emit resultChanged();

    std::vector<domain::Track> tracks = m_proposalModel.stagedTracks();
    // Short lists: store() would write them over the whole ones it has (#647).
    if (!m_playlistsUnreadNote.isEmpty()) {
        for (domain::Track &track : tracks) {
            track.playlists.clear();
        }
    }
    if (tracks.empty() && analysisTracksToKeep() == 0) {
        // Deletions only. No stick to read and nothing to write, so this
        // is a database delete and does not need a thread or a bar.
        if (applyStagedDeletions()) {
            emit saveCompleted();
        }
        return;
    }

    setProgress(0, 0);
    setCurrentPhase(QStringLiteral("Storing"));
    // The Save reads the stick again: its covers, beat grids and
    // waveforms, and its catalogs' dates (runStoreTask). Not while the
    // stick is being saved (#371).
    if (stickBeingSaved(m_sourceLibraryPath)) {
        m_saveWaitsForStick = true;
        emit busyChanged();
        return;
    }
    m_storeBar.reset();
    m_cancel = application::CancellationToken();
    // From here until the worker is done, a save of the stick is refused
    // (#371): the Save reads the stick throughout and cannot be started
    // over. Asked and set on this thread, before anything reads.
    m_storeReadMark = EditSessionRegistry::instance()->holdLibraryReads(
        QStringList{stickRootOf(m_sourceLibraryPath)}, QString(), m_sourceLibraryId, m_sourceStickLabel,
        EditSessionRegistry::LibraryReader::MetadataBackup);
    setSaving(true);
    setWriting(true);
    // Awake for the whole backup: see SleepInhibitor.
    auto keepAwake = SleepInhibitor::hold(QStringLiteral("Backing up metadata to this computer"));
    m_saveWatcher.setFuture(QtConcurrent::run(
        [keepAwake, readMark = m_storeReadMark, tracks, shown = m_proposalModel.stagedReplacements(), wholeStick = m_stickTracks, libraryUnread = !m_catalogsUnreadable.isEmpty(), analysisScope = stickTracksInScope(), libraryPath = m_sourceLibraryPath,
         libraryId = m_sourceLibraryId, stickLabel = m_sourceStickLabel, strongId = m_sourceStrongId,
         analysisOptions = stickAnalysisOptions(), scopeAnalyses = analysisTracksToKeep() > 0, reporter = makeReporter(), cancel = m_cancel,
         gate = storeGate()]() {
            if (gate) {
                gate();
            }
            return runStoreTask(tracks, shown, wholeStick, libraryUnread, std::move(analysisScope), libraryPath, libraryId, stickLabel,
                                strongId, analysisOptions, scopeAnalyses, reporter, cancel);
        }));
}

void MetadataBackupController::onSaveFinished()
{
    QString thrown;
    MetadataBackupTaskResult result = takeResult(m_saveWatcher, &thrown);
    if (!thrown.isEmpty()) {
        result.errorMessage = thrown;
    }
    // The worker is done reading; its own copy of the mark goes with it.
    m_storeReadMark.reset();
    setSaving(false);
    setWriting(false);
    setCurrentPhase({});
    // Asked for while the save wrote; read now, whatever the save did.
    const std::optional<ScanRequest> asked = std::exchange(m_scanAfterSave, std::nullopt);
    if (!result.succeeded) {
        if (asked) {
            startScan(asked->libraryPath, asked->libraryId, asked->stickLabel);
        }
        // After the scan starts, which clears the banner for its own
        // errors: a save that failed must still say so.
        setErrorMessage(result.errorMessage);
        return;
    }

    const auto &summary = result.summary;
    m_lastRun = QVariantMap{
        {"tracksSeen", summary.tracksSeen},
        {"tracksAdded", summary.tracksAdded},
        {"tracksUpdated", summary.tracksUpdated},
        {"tracksSkipped", summary.tracksSkipped},
        {"tracksUnchanged", summary.tracksUnchanged},
        {"tracksWithoutIdentity", summary.tracksWithoutIdentity},
        {"cuesStored", summary.cuesStored},
        {"cuesAtStartLeftOut", summary.cuesAtStartLeftOut},
        {"artworkFilesAdded", summary.artworkFilesAdded},
        {"artworkBytesAdded", static_cast<qint64>(summary.artworkBytesAdded)},
        {"artworkProblemCount", static_cast<int>(summary.artworkProblems.size())},
        {"artworkProblems", analysisProblemsForPage(summary.artworkProblems)},
        {"tracksLeftAloneCount", static_cast<int>(result.leftAlone.size())},
        {"tracksLeftAlone", result.leftAlone.mid(0, ListedForPage)},
        {"cancelled", summary.cancelled},
        {"analysesRead", result.analyses.analysesRead},
        {"analysisTracksKept", result.analyses.tracksToKeep},
        {"cueOriginsKept", result.analyses.cueOriginsKept},
        {"analysesAdded", result.analyses.analysesAdded},
        {"analysesUnchanged", result.analyses.analysesUnchanged},
        {"analysisFilesAdded", result.analyses.filesAdded},
        {"analysisBytesAdded", static_cast<qint64>(result.analyses.bytesAdded)},
        {"analysesUnreadable", result.analyses.unreadable},
        {"analysisPartsLeftOut", result.analyses.partsLeftOut},
        {"analysesDamaged", result.analyses.recordsDamaged},
        {"analysesLeftOut", result.analyses.recordsLeftOut},
        {"analysesChangedWhileRead", result.analyses.changedWhileRead},
        {"analysisEngine1xNotKept", result.analyses.engine1xNotKept},
        {"analysisProblemCount", static_cast<int>(result.analyses.problems.size())},
        {"analysisProblems", analysisProblemsForPage(result.analyses.problems)},
        {"analysisError", result.analysisError},
        // No catalog lists here. A save reads no catalogs -- the scan
        // did that, and the tracks came with it -- so reporting the
        // empty ones would be answering a question this run never
        // asked. The scan's own lists live on catalogsUnreadable.
    };
    m_hasResult = true;
    if (result.analyses.engine1xNotKept) {
        qCWarning(lcMetadataBackup) << "beat grids and waveforms: the stick's Engine library is Engine 1.x, none kept";
    }
    // Every problem named in the log; the page's summary gets the count and
    // the first few.
    for (const std::string &line : summary.artworkProblems) {
        qCWarning(lcMetadataBackup).noquote() << "cover art:" << QString::fromStdString(line);
    }
    for (const QString &name : result.leftAlone) {
        qCWarning(lcMetadataBackup).noquote() << "left alone, the backup or the stick changed since the list was read:" << name;
    }
    for (const std::string &line : result.analyses.problems) {
        qCWarning(lcMetadataBackup).noquote() << "beat grids and waveforms:" << QString::fromStdString(line);
    }
    if (!result.analysisError.isEmpty()) {
        qCWarning(lcMetadataBackup).noquote() << "beat grids and waveforms not kept:" << result.analysisError;
    }
    // The rows are committed: said on the banner, so the person does not
    // take the run for a failure, nor for a whole one. Set after any read
    // this handler starts, which clears the banner for its own errors.
    const auto sayAnalysisError = [this, error = result.analysisError]() {
        if (!error.isEmpty()) {
            setErrorMessage(
                QStringLiteral("The tracks were backed up, their beat grids and waveforms were not: %1").arg(error));
        }
    };

    if (summary.cancelled) {
        // Stopped part way. What is still staged is the best description
        // of what is left to do, so it stays -- and the deletions do NOT
        // happen: the user pressed Cancel, and taking that as consent to
        // permanently forget the rows this page warns may be the last
        // copy of anything would be the worst thing on the page.
        emit resultChanged();
        if (asked) {
            startScan(asked->libraryPath, asked->libraryId, asked->stickLabel);
        }
        sayAnalysisError();
        return;
    }

    // Staged additions have landed, so they are no longer staged: those of
    // the picked playlist, which is what the Save was of. A row staged
    // outside it was not saved and stays staged, through the refresh.
    m_proposalModel.unstageAll();
    const auto keptStaging = m_proposalModel.stagedAsShown();
    m_analysesStaged = false;
    m_analysesUnstagedByHand = false;
    // Deletions ride along in the same Save, after the write, so a run
    // that fails to store does not also forget things.
    const bool deletionsDone = applyStagedDeletions();
    emit resultChanged();

    // And the plan is now stale by exactly the amount that was just
    // written. Leaving it up meant a list still headed "1469 tracks to
    // back up", with every row still badged "new", describing work that
    // had already happened -- the page contradicting the summary dialog
    // in front of it. Cheap to redo: the catalogs this re-reads are the
    // ones LibraryCatalogCache is still holding.
    //
    // A cancelled run never reaches here: it returned above with its
    // staging intact, because that staging is still the best
    // description of what is left to do.
    if (asked && asked->libraryPath != m_sourceLibraryPath) {
        // Another stick was picked while this saved: that is the list the
        // page wants now, not this stick's again.
        startScan(asked->libraryPath, asked->libraryId, asked->stickLabel);
    } else if (!m_browsingStore && !m_sourceLibraryPath.isEmpty()) {
        // Kept across the rescan. startScan() drops the playlist filter
        // because it is normally switching to a different stick, whose
        // playlists are not this one's -- but this is the same stick,
        // and someone working through a library playlist by playlist
        // should not be thrown back to "All tracks" by each save they
        // make. Restored after the call, which onScanFinished() then
        // applies when the new proposals arrive.
        const QString playlist = m_playlist;
        startScan(m_sourceLibraryPath, m_sourceLibraryId, m_sourceStickLabel, result.bar);
        m_playlist = playlist;
        m_keptStaging = keptStaging;
        // After startScan(), which clears it: this read is the refresh of
        // a backup that is over, not a scan anyone asked for.
        m_refreshingAfterSave = true;
        emit busyChanged();
        emit filterChanged();
    }
    sayAnalysisError();

    // Last, and after the rescan rather than before it. A page waiting
    // to leave pops itself in this handler, which destroys this object;
    // starting a fresh scan afterwards would launch a thread on a
    // controller already scheduled for deletion and then block the UI
    // thread in ~MetadataBackupController waiting for it to notice the
    // cancel.
    //
    // Only when the whole save did what it said. A delete half that
    // failed left its marks in place on purpose, and calling that
    // "completed" would carry the user off the page, away from both the
    // message and the staging that is still sitting there.
    // The same for a track left alone: the summary names it.
    if (!result.leftAlone.isEmpty()) {
        emit saveLeftWork();
    } else if (deletionsDone) {
        emit saveCompleted();
    }
}

bool MetadataBackupController::applyStagedDeletions()
{
    const QList<qint64> ids = m_browseModel.stagedForDeletionIds();
    if (ids.isEmpty()) {
        refresh();
        emit selectionChanged();
        return true;
    }
    auto *db = store();
    if (!db) {
        // store() has already set the error message. The marks stay --
        // nothing was deleted, so nothing should look as though it was
        // -- and the page is told, because the caller may have just
        // reported a successful run whose delete half never ran.
        emit selectionChanged();
        emit actionFeedback(QStringLiteral("The metadata backup could not be opened; nothing was deleted."),
                            true);
        return false;
    }
    int removed = 0;
    try {
        removed = db->removeTracks(std::vector<std::int64_t>(ids.begin(), ids.end()));
    } catch (const std::exception &e) {
        setErrorMessage(userFacingReadError(QString::fromUtf8(e.what())));
        emit selectionChanged();
        emit actionFeedback(QStringLiteral("Nothing was deleted: %1").arg(userFacingReadError(QString::fromUtf8(e.what()))), true);
        return false;
    }
    // The rows they referred to are gone, so the marks go with them.
    // Explicitly, because a reset no longer does it.
    m_browseModel.clearStagingFor(ids);
    refresh();
    emit selectionChanged();
    emit actionFeedback(removed == 1 ? QStringLiteral("One track removed from the metadata backup.")
                                     : QStringLiteral("%1 tracks removed from the metadata backup.").arg(removed),
                        false);
    return true;
}

// ---- filtering -------------------------------------------------------

void MetadataBackupController::search(const QString &text)
{
    const QString trimmed = text.trimmed();
    if (m_search == trimmed) {
        return;
    }
    m_search = trimmed;
    // Both populations, because either may be the one showing and the
    // field is the same field. The proposal list filters in memory; the
    // browse list re-queries, which is what refresh() does.
    m_proposalModel.setFilter(m_search, m_playlist);
    emit analysisChanged();
    emit filterChanged();
    refresh();
}

void MetadataBackupController::setPlaylist(const QString &name)
{
    if (m_playlist == name) {
        return;
    }
    m_playlist = name;
    m_proposalModel.setFilter(m_search, m_playlist);
    emit analysisChanged();
    emit filterChanged();
    // The Save count, the list and the backup are of this playlist now.
    emit selectionChanged();
}

void MetadataBackupController::loadMore()
{
    auto *db = store();
    if (!db || !canLoadMore()) {
        return;
    }
    try {
        m_browseModel.append(db->browse(m_search.toStdString(), PageSize, m_browseModel.rowCount()));
        emit storeChanged();
    } catch (const std::exception &e) {
        setErrorMessage(userFacingReadError(QString::fromUtf8(e.what())));
    }
}

QVariantMap MetadataBackupController::cueDetailFor(qint64 trackId)
{
    auto *db = store();
    if (!db) {
        return {};
    }
    // One read, both shapes: the open row wants the cues for its waveform
    // and every cue on a line for its tooltip, and asking twice read the
    // same rows from the store twice.
    const auto cues = db->cuesFor(trackId);
    return {
        {QStringLiteral("cues"), metadataCueList(cues)},
        {QStringLiteral("summary"), metadataCueSummary(cues)},
    };
}

QString MetadataBackupController::cueSummaryFor(qint64 trackId)
{
    auto *db = store();
    if (!db) {
        return {};
    }
    return metadataCueSummary(db->cuesFor(trackId));
}

QVariantMap MetadataBackupController::waveformSourceAt(int row) const
{
    if (m_browsingStore) {
        return {};
    }
    const int index = m_proposalModel.sourceIndexOfRow(row);
    if (index < 0) {
        return {};
    }
    return metadataWaveformSource(m_proposalModel.proposals()[static_cast<std::size_t>(index)].stickTrack,
                                  m_sourceLibraryPath);
}

QString MetadataBackupController::storedTrackFile(const QString &relativePath, const QString &stickLabel,
                                                  const QVariantList &libraries) const
{
    return storedTrackFileOnSticks(relativePath, stickLabel, libraries);
}

QStringList MetadataBackupController::playlistsFor(qint64 trackId)
{
    QStringList names;
    auto *db = store();
    if (!db) {
        return names;
    }
    for (const auto &playlist : db->playlistsFor(trackId)) {
        names << QString::fromStdString(playlist.name);
    }
    return names;
}

QString MetadataBackupController::mergeRuleHelp() const
{
    return QString::fromStdString(domain::mergeRuleExplanation());
}

// ---- progress and state ----------------------------------------------

std::shared_ptr<QtProgressReporter> MetadataBackupController::makeReporter(std::function<bool()> speaks)
{
    // A scan's reporter speaks only while its scan is the current one.
    const auto current = [speaks = std::move(speaks)]() { return !speaks || speaks(); };
    auto reporter = makeMainThreadShared<QtProgressReporter>();
    // One announcement per operation (#58): the task folds its reads
    // and the store onto one bar (application::PhasedProgress), names
    // each stretch as a phase, and the count only ever goes up.
    connect(reporter.get(), &QtProgressReporter::started, this, [this, current](const QString &label, int total) {
        if (current()) {
            setCurrentPhase(label);
            setProgress(0, total);
        }
    });
    connect(reporter.get(), &QtProgressReporter::phaseChanged, this, [this, current](const QString &label) {
        if (current()) {
            setCurrentPhase(label);
        }
    });
    connect(reporter.get(), &QtProgressReporter::progressed, this, [this, current](int done) {
        if (current()) {
            setProgress(done, m_progressTotal);
        }
    });
    return reporter;
}

void MetadataBackupController::setSaving(bool saving)
{
    if (m_saving == saving) {
        return;
    }
    m_saving = saving;
    emit busyChanged();
}

void MetadataBackupController::setWriting(bool writing)
{
    if (m_writing == writing) {
        return;
    }
    m_writing = writing;
    // state() is what SaveOverlayButton watches, and it hangs off
    // busyChanged -- the same signal, so the button and the progress bar
    // cannot disagree about whether a write is in flight.
    emit busyChanged();
}

void MetadataBackupController::setProgress(int current, int total)
{
    if (m_progressCurrent == current && m_progressTotal == total) {
        return;
    }
    m_progressCurrent = current;
    m_progressTotal = total;
    emit progressChanged();
}

void MetadataBackupController::setCurrentPhase(const QString &phase)
{
    if (m_currentPhase == phase) {
        return;
    }
    m_currentPhase = phase;
    emit currentPhaseChanged();
}

void MetadataBackupController::setErrorMessage(const QString &message)
{
    if (m_errorMessage == message) {
        return;
    }
    m_errorMessage = message;
    emit errorMessageChanged();
}

}  // namespace seabass::gui
