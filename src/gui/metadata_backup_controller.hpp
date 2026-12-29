// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QAbstractListModel>
#include <QFutureWatcher>
#include <QObject>
#include <QQmlEngine>
#include <QSet>
#include <QStringList>
#include <QVariantList>
#include <QVariantMap>

#include <functional>
#include <memory>
#include <optional>
#include <map>
#include <set>
#include <string>
#include <vector>

#include "application/ports/cancellation_token.hpp"
#include "gui/async_request.hpp"
#include "domain/metadata_backup_plan.hpp"
#include "gui/metadata_backup_proposal_model.hpp"
#include "gui/qt_progress_reporter.hpp"
#include "infrastructure/local/metadata_analysis_backup.hpp"
#include "infrastructure/local/metadata_store.hpp"

namespace seabass::gui
{

// Read-only list model over a page of the metadata store.
//
// Fed page by page from SQL rather than by handing the whole store to
// QML and filtering there: the store outlives any one stick and grows
// with every one it sees, and a browse view that costs the whole store
// to show twenty rows stops being lightweight on exactly the libraries
// this feature is for.
class StoredTrackListModel : public QAbstractListModel
{
    Q_OBJECT
    QML_ELEMENT
    QML_UNCREATABLE("Populated by MetadataBackupController; not constructible from QML")

public:
    enum Roles {
        TrackIdRole = Qt::UserRole + 1,
        TitleRole,
        ArtistRole,
        FilenameRole,
        RelativePathRole,
        DurationTextRole,
        BpmRole,
        MusicKeyRole,
        RatingRole,  // -1 when unrated, so QML can tell it from 0 stars
        CommentRole,
        CueCountRole,
        PlaylistCountRole,
        ArtworkUrlRole,
        StickLabelRole,
        SourceFormatRole,  // the catalog it was backed up from: "rekordbox", "engine", ...
        UpdatedAtRole,
        StagedForDeletionRole,
        DurationMsRole,
    };

    explicit StoredTrackListModel(QObject *parent = nullptr);

    int rowCount(const QModelIndex &parent = QModelIndex()) const override;
    QVariant data(const QModelIndex &index, int role) const override;
    QHash<int, QByteArray> roleNames() const override;

    void reset(std::vector<infrastructure::local::StoredTrack> rows);
    void append(const std::vector<infrastructure::local::StoredTrack> &rows);

    // ---- staged for deletion ------------------------------------------
    // Kept by row id rather than by row number, so it survives the list
    // growing a page, being searched, or being reordered. A mark that
    // silently moved to a different track would be the worst possible
    // bug in a feature whose button deletes things.
    //
    // And it survives a reset() too, which it did not used to. The old
    // rule threw the marks away whenever the list was rebuilt, on the
    // grounds that a mark you cannot see is a mark you might delete by
    // accident -- but it threw them away without telling the controller,
    // so typing in the search box left the page insisting three tracks
    // were staged while every tick box on it had cleared. The floating
    // Save button is the better answer to the same worry: it carries a
    // live count and lists what would go, so a staged row scrolled or
    // searched out of sight is still on screen in the one place that
    // matters. clearStagingFor() is for rows that have genuinely ceased
    // to exist.
    void setStagedForDeletion(int row, bool staged);
    void stageAllLoadedForDeletion();
    void clearDeletionStaging();
    // Forget marks for ids that are gone from the store, called after a
    // delete actually lands.
    void clearStagingFor(const QList<qint64> &trackIds);
    int stagedForDeletionCount() const { return static_cast<int>(m_stagedForDeletion.size()); }
    QList<qint64> stagedForDeletionIds() const;
    bool isStagedForDeletion(qint64 trackId) const { return m_stagedForDeletion.contains(trackId); }
    // One line per staged row, for the save button's tooltip. Only rows
    // currently loaded can describe themselves; the rest are counted.
    QStringList stagedDescriptions() const;

    qint64 trackIdAt(int row) const;

private:
    void emitRowChanged(int row, const QList<int> &roles);

    std::vector<infrastructure::local::StoredTrack> m_rows;
    QSet<qint64> m_stagedForDeletion;
};

// What one backup run did. Built entirely on a worker thread.
// A bar one task leaves for the next to continue (#58): its total and
// where it stood.
struct ContinuedBar
{
    size_t total = 0;
    size_t at = 0;
};

struct MetadataBackupTaskResult
{
    bool succeeded = false;
    QString errorMessage;
    infrastructure::local::MetadataBackupSummary summary;
    QStringList leftAlone;  // summary.leftAlone, by name
    // The beat grids and waveforms kept beside the rows (#149), of every
    // stored track on the stick. Their phase runs after the rows are
    // committed: where it fails, the rows are kept all the same and
    // `analysisError` says what failed.
    infrastructure::local::AnalysisBackupSummary analyses;
    QString analysisError;
    // The store's bar, for the re-read that follows to continue.
    std::optional<ContinuedBar> bar;
    // Catalogs that were read, and catalogs present but unreadable. A
    // run that only saw one of three says so: this is a backup, so a
    // partial read costs coverage rather than correctness, but a user
    // who thinks their Engine cues are safe when they were never read
    // has been misled.
    QStringList catalogsRead;
    QStringList catalogsUnreadable;
};

// What a scan of one stick found: the plan, and the playlists to filter
// it by. Built entirely on a worker thread.
struct MetadataBackupScanResult
{
    domain::MetadataBackupPlan plan;
    // Every track read from the stick, for the save (MetadataSource::wholeStick).
    std::vector<domain::Track> stickTracks;
    QStringList playlistNames;
    QVariantMap playlistTrackCounts;
    // Why the songs in Engine's playlists did not read, or empty (#647). With
    // this or a library in catalogsUnreadable no playlists are backed up.
    std::string enginePlaylistsUnread;
    int storedTrackCount = 0;
    // Stored tracks on the stick whose beat grids and waveforms the store
    // does not hold as the stick has them (#149): a Save keeps them, even
    // with nothing else staged.
    int analysesToKeep = 0;
    // And those whose cue origins record (#192) is new or changed.
    int cueOriginsToKeep = 0;
    // Which of stickTracks they are (infrastructure::local::AnalysisBackupSummary).
    std::vector<std::size_t> analysesAt;
    std::vector<std::size_t> cueOriginsAt;
    // Whether the analyses are backed up at all, and what they cost
    // (the properties of the same names).
    bool backsUpAnalyses = false;
    qint64 detailedWaveformBytes = 0;
    qint64 analysisBytes = 0;
    QStringList catalogsRead;
    QStringList catalogsUnreadable;
    QString errorMessage;
    bool cancelled = false;
};

// Reads a stick's metadata into the local store, and browses what is in
// there. See docs/metadata-backup-plan.md.
//
// Only ever writes to the store. Nothing on the stick is at risk from a
// backup, so this needs no edit session and no lock -- unlike its
// counterpart, which puts data back.
//
// It does take the shape of one, though. A backup used to be a button
// that read the whole stick and told you afterwards what it had done;
// now it plans first, shows what would change, and waits. The staging,
// the floating Save button and the leave guard are the same pattern
// every editing page in Seabass uses, and the properties below named
// pendingCount/dirty/state/pendingDescriptions exist so SaveOverlayButton
// can drive this controller without knowing it is not an edit session.
// That button takes its session as an untyped `var` precisely so a page
// with something else to save can hand it something else.
//
// Two populations share one list, chosen by which source the page picks:
// a stick, and the list is that stick measured against the store; or the
// store itself, and the list is what has been backed up. Deletions are
// staged in the second and additions in the first, and one Save commits
// whatever is staged in either.
//
// The three catalogs are collapsed into files before planning
// (application::collapseCatalogRows), so a track that rekordbox, Engine
// and OneLibrary all list is one row holding the union of their cues,
// not three rows overwriting each other in turn.
class MetadataBackupController : public QObject
{
    Q_OBJECT
    QML_ELEMENT
    Q_PROPERTY(bool busy READ busy NOTIFY busyChanged)
    // True while the list is re-read after a backup that landed. The
    // store just changed, so the plan is stale and is worked out again;
    // but to the person who pressed Back Up, the backup is over, and its
    // bar ran to the end. Showing that re-read as a second progress bar
    // starting from nothing under "Reading this stick" read as the backup
    // starting over. The page keeps its controls disabled (busy stays
    // true) and shows no progress for it.
    Q_PROPERTY(bool refreshing READ refreshing NOTIFY busyChanged)
    Q_PROPERTY(int progressCurrent READ progressCurrent NOTIFY progressChanged)
    Q_PROPERTY(int progressTotal READ progressTotal NOTIFY progressChanged)
    Q_PROPERTY(QString currentPhase READ currentPhase NOTIFY currentPhaseChanged)
    Q_PROPERTY(QString errorMessage READ errorMessage NOTIFY errorMessageChanged)
    Q_PROPERTY(bool hasResult READ hasResult NOTIFY resultChanged)
    Q_PROPERTY(QVariantMap lastRun READ lastRun NOTIFY resultChanged)

    // ---- the browse population ----------------------------------------
    Q_PROPERTY(StoredTrackListModel *browseModel READ browseModel CONSTANT)
    Q_PROPERTY(int storedTrackCount READ storedTrackCount NOTIFY storeChanged)
    Q_PROPERTY(int matchCount READ matchCount NOTIFY storeChanged)
    Q_PROPERTY(QString storeLocation READ storeLocation CONSTANT)
    Q_PROPERTY(qint64 artworkBytes READ artworkBytes NOTIFY storeChanged)
    Q_PROPERTY(bool canLoadMore READ canLoadMore NOTIFY storeChanged)
    Q_PROPERTY(int loadedCount READ loadedCount NOTIFY storeChanged)
    Q_PROPERTY(int stagedForDeletionCount READ stagedForDeletionCount NOTIFY selectionChanged)
    Q_PROPERTY(bool allLoadedStaged READ allLoadedStaged NOTIFY selectionChanged)

    // ---- the diff population ------------------------------------------
    Q_PROPERTY(BackupProposalListModel *proposals READ proposals CONSTANT)
    // Which population the one list is showing. True means the store
    // itself; false means the stick named by sourceStickLabel.
    Q_PROPERTY(bool browsingStore READ browsingStore NOTIFY sourceChanged)
    Q_PROPERTY(QString sourceStickLabel READ sourceStickLabel NOTIFY sourceChanged)
    // The catalog path the plan was made against. What the source picker
    // matches on: a label is not unique across two sticks and this is.
    Q_PROPERTY(QString sourceLibraryPath READ sourceLibraryPath NOTIFY sourceChanged)
    Q_PROPERTY(bool hasScanned READ hasScanned NOTIFY analysisChanged)
    Q_PROPERTY(int proposalCount READ proposalCount NOTIFY analysisChanged)
    Q_PROPERTY(int visibleProposalCount READ visibleProposalCount NOTIFY analysisChanged)
    Q_PROPERTY(int stagedOutsideCount READ stagedOutsideCount NOTIFY selectionChanged)
    Q_PROPERTY(int scopedProposalCount READ scopedProposalCount NOTIFY selectionChanged)
    Q_PROPERTY(int stagedAddCount READ stagedAddCount NOTIFY selectionChanged)
    Q_PROPERTY(bool allProposalsStaged READ allProposalsStaged NOTIFY selectionChanged)
    Q_PROPERTY(int tracksSeen READ tracksSeen NOTIFY analysisChanged)
    Q_PROPERTY(int alreadyCurrent READ alreadyCurrent NOTIFY analysisChanged)
    // Names the tracks with cues that could not be read; empty for none.
    Q_PROPERTY(QString unreadCuesNote READ unreadCuesNote NOTIFY analysisChanged)
    Q_PROPERTY(int withoutIdentity READ withoutIdentity NOTIFY analysisChanged)
    // Further copies of a recording already listed or current: counted so
    // the summary adds up (domain::MetadataBackupPlan::otherCopies).
    Q_PROPERTY(int otherCopies READ otherCopies NOTIFY analysisChanged)
    // A scan that was cancelled (or failed) left no plan. The page has
    // to say so rather than sit on "Reading..." with an empty list.
    Q_PROPERTY(bool scanCancelled READ scanCancelled NOTIFY analysisChanged)
    // Catalogs present on the stick that could not be read. Whatever
    // only they held is missing from the plan, so this is said before
    // the save rather than discovered after it.
    Q_PROPERTY(QStringList catalogsUnreadable READ catalogsUnreadable NOTIFY analysisChanged)
    // That a library, or Engine's playlists alone, did not read and what of
    // the backup is therefore left as it is, with what to do; empty when all
    // did (#647).
    Q_PROPERTY(QString playlistsUnreadNote READ playlistsUnreadNote NOTIFY analysisChanged)
    // Index 0 is "All tracks", the same convention every other playlist
    // picker in Seabass follows.
    Q_PROPERTY(QStringList playlistNames READ playlistNames NOTIFY analysisChanged)
    Q_PROPERTY(QVariantMap playlistTrackCounts READ playlistTrackCounts NOTIFY analysisChanged)
    Q_PROPERTY(QString selectedPlaylist READ selectedPlaylist NOTIFY filterChanged)

    // ---- what SaveOverlayButton reads ---------------------------------
    // Named for the edit-session interface it is standing in for, not
    // for what this class calls things internally. See the class comment.
    // Stored tracks whose beat grids and waveforms a Save would keep (#149),
    // staged by every scan; part of pendingCount while staged.
    Q_PROPERTY(int analysesToKeep READ analysesToKeep NOTIFY selectionChanged)
    // The same for where their cue points were first (#192), staged with them.
    Q_PROPERTY(int cueOriginsToKeep READ cueOriginsToKeep NOTIFY selectionChanged)
    // Whether the one box, "Also back up waveforms and beat grids", is
    // offered, with its cost: what the detailed waveforms (the .EXT and
    // .2EX) take on the stick, and what beat grids and waveforms take in the
    // backup now. All or nothing, a setting, on by default. Not offered
    // where no stick is shown, the store is browsed, or the store's
    // analysis tables are a newer build's; it stays offered with the box
    // off, so that it can be turned on again.
    Q_PROPERTY(bool detailedWaveformsOffered READ detailedWaveformsOffered NOTIFY analysisChanged)
    Q_PROPERTY(bool beatGridsAndWaveforms READ beatGridsAndWaveforms WRITE setBeatGridsAndWaveforms NOTIFY beatGridsAndWaveformsChanged)
    Q_PROPERTY(qint64 detailedWaveformBytes READ detailedWaveformBytes NOTIFY analysisChanged)
    Q_PROPERTY(qint64 analysisBytes READ analysisBytes NOTIFY analysisChanged)
    Q_PROPERTY(int pendingCount READ pendingCount NOTIFY selectionChanged)
    Q_PROPERTY(bool dirty READ dirty NOTIFY selectionChanged)
    Q_PROPERTY(QString state READ state NOTIFY busyChanged)
    Q_PROPERTY(QStringList pendingDescriptions READ pendingDescriptions NOTIFY selectionChanged)

    // The merge rule as prose, straight from the domain function that
    // implements it, so the help popup cannot describe a policy the
    // program no longer follows.
    Q_PROPERTY(QString mergeRuleHelp READ mergeRuleHelp CONSTANT)

public:
    explicit MetadataBackupController(QObject *parent = nullptr);
    ~MetadataBackupController() override;

    // A scan outstanding (see AsyncRequest) or a save running.
    bool busy() const
    {
        return m_scan.busy() || m_recount.busy() || m_saving || m_scanWaitsForStick || m_saveWaitsForStick
            || m_recountWaitsForStick;
    }
    bool refreshing() const { return m_refreshingAfterSave && m_scan.busy() && !m_saving; }
    int progressCurrent() const { return m_progressCurrent; }
    int progressTotal() const { return m_progressTotal; }
    QString currentPhase() const { return m_currentPhase; }
    QString errorMessage() const { return m_errorMessage; }
    bool hasResult() const { return m_hasResult; }
    QVariantMap lastRun() const { return m_lastRun; }

    StoredTrackListModel *browseModel() { return &m_browseModel; }
    int storedTrackCount() const { return m_storedTrackCount; }
    int matchCount() const { return m_matchCount; }
    QString storeLocation() const;
    qint64 artworkBytes() const { return m_artworkBytes; }
    bool canLoadMore() const { return m_browseModel.rowCount() < m_matchCount; }
    int loadedCount() const { return m_browseModel.rowCount(); }
    int stagedForDeletionCount() const { return m_browseModel.stagedForDeletionCount(); }
    bool allLoadedStaged() const
    {
        return m_browseModel.rowCount() > 0 && m_browseModel.stagedForDeletionCount() == m_browseModel.rowCount();
    }

    BackupProposalListModel *proposals() { return &m_proposalModel; }
    bool browsingStore() const { return m_browsingStore; }
    QString sourceStickLabel() const { return m_sourceStickLabel; }
    QString sourceLibraryPath() const { return m_sourceLibraryPath; }
    bool hasScanned() const { return m_hasScanned; }
    int proposalCount() const { return m_proposalModel.totalCount(); }
    // In the picked playlist, or all where none is: what a Save is of.
    int scopedProposalCount() const { return m_proposalModel.scopedCount(); }
    int visibleProposalCount() const { return m_proposalModel.rowCount(); }
    int stagedAddCount() const { return m_proposalModel.stagedCount(); }
    // Whatever the picked playlist: for the guards that would drop staging.
    int stagedAddCountAll() const { return m_proposalModel.stagedCountAll(); }
    // Staged, but outside the picked playlist: not part of a Save.
    int stagedOutsideCount() const { return stagedAddCountAll() - stagedAddCount(); }
    bool allProposalsStaged() const
    {
        return m_proposalModel.scopedCount() > 0 && m_proposalModel.stagedCount() == m_proposalModel.scopedCount();
    }
    int tracksSeen() const { return m_tracksSeen; }
    int alreadyCurrent() const { return m_alreadyCurrent; }
    QString unreadCuesNote() const { return m_unreadCuesNote; }
    int withoutIdentity() const { return m_withoutIdentity; }
    int otherCopies() const { return m_otherCopies; }
    bool scanCancelled() const { return m_scanCancelled; }
    QStringList catalogsUnreadable() const { return m_catalogsUnreadable; }
    QString playlistsUnreadNote() const { return m_playlistsUnreadNote; }
    QStringList playlistNames() const { return m_playlistNames; }
    QVariantMap playlistTrackCounts() const { return m_playlistTrackCounts; }
    QString selectedPlaylist() const { return m_playlist; }

    // Within the picked playlist, or the whole stick where none is: a
    // backup of one playlist keeps nothing of the tracks outside it.
    int analysesToKeep() const;
    int cueOriginsToKeep() const;
    // The tracks of either, each counted once.
    int analysisTracksToKeep() const;
    bool detailedWaveformsOffered() const { return m_hasScanned && !m_browsingStore && m_backsUpAnalyses; }
    bool beatGridsAndWaveforms() const;
    // Refused while busy. Counts again what there is to keep; the ticks
    // stay as they are.
    void setBeatGridsAndWaveforms(bool on);
    qint64 detailedWaveformBytes() const { return m_detailedWaveformBytes; }
    qint64 analysisBytes() const { return m_analysisBytes; }
    // What a Save would do: the picked playlist's, each track once.
    int pendingCount() const;
    // Something staged anywhere, a row outside the picked playlist
    // included: what asks before the page is left or the stick changed.
    bool dirty() const { return pendingCount() > 0 || stagedAddCountAll() > 0; }
    QString state() const;
    QStringList pendingDescriptions() const;

    QString mergeRuleHelp() const;

    // ---- choosing what the list shows ---------------------------------
    // libraryPath is any catalog directory on the stick (".../PIONEER",
    // ".../Engine Library"); every catalog on that stick is read,
    // whichever one the caller happened to have.
    //
    // Refuses while anything is staged: the page asks first, because the
    // staging was decided against the numbers this scan is about to
    // replace. discardStagingAndSelectStick() is what the dialog's
    // "discard" button calls.
    Q_INVOKABLE bool selectStick(const QString &libraryPath, const QString &libraryId, const QString &stickLabel);
    Q_INVOKABLE void discardStagingAndSelectStick(const QString &libraryPath, const QString &libraryId,
                                                   const QString &stickLabel);
    Q_INVOKABLE bool browseStore();
    Q_INVOKABLE void discardStagingAndBrowseStore();
    Q_INVOKABLE void cancel();

    // ---- staging ------------------------------------------------------
    // Every index a page passes is a ListView row, which is not a
    // proposal index whenever a filter is narrowing the list. The
    // translation happens here, at the one boundary where QML and the
    // proposal list meet, rather than being something each call site has
    // to remember.
    Q_INVOKABLE void toggleStagedForAdd(int row);
    // Leaves tracks that would replace what another stick may have brought,
    // and says how many (actionFeedback).
    Q_INVOKABLE void stageAllForAdd();
    Q_INVOKABLE void unstageAllForAdd();

    // Ticking a stored row and pressing its delete button are one state,
    // not two: there is no separate selection to keep in step with the
    // marks, and so no way for the two to disagree.
    Q_INVOKABLE void toggleStagedForDeletion(int row);
    Q_INVOKABLE void stageAllForDeletion();
    Q_INVOKABLE void clearDeletionStaging();
    // Everything, in both populations. What the page's "nothing is
    // staged after all" escape hatch calls.
    Q_INVOKABLE void clearAllStaging();

    // ---- committing ---------------------------------------------------
    // Writes the staged additions into the store and deletes the staged
    // removals from it. Nothing on any stick is touched either way.
    //
    // A save that would only add things just runs. A save that would
    // forget something stops and emits deletionConfirmationRequired()
    // instead, because the store's copy of a cue set may be the only one
    // left if the stick it came from has been rebuilt since -- staging
    // is an intention, and this is the step that asks whether you meant
    // it. The page answers with saveConfirmed().
    Q_INVOKABLE void save();
    Q_INVOKABLE void saveConfirmed();

    // ---- filtering ----------------------------------------------------
    // Narrows whichever population is showing. The browse list pages
    // from SQL so its search is a re-query; the proposal list is already
    // in memory so its is a filter.
    Q_INVOKABLE void search(const QString &text);
    Q_INVOKABLE void setPlaylist(const QString &name);
    Q_INVOKABLE void loadMore();
    // Re-reads counts and the first page of the browse list.
    Q_INVOKABLE void refresh();
    // An opened stored row's cues, read once: {cues, summary}, the list
    // WaveformView draws and every cue on a line for the tooltip.
    Q_INVOKABLE QVariantMap cueDetailFor(qint64 trackId);
    Q_INVOKABLE QStringList playlistsFor(qint64 trackId);
    // Where the waveform of the stick track on proposal row `row` can be
    // read: {format, libraryPath, sourceId} for
    // PlaybackController::waveformFor, or an empty map. Empty on the
    // store's own list always: a metadata backup holds no waveforms, so
    // only a stick's analysis can supply one. Called once by a row that is
    // open or hovered, or while the player has a track the row may be,
    // never for the whole list as it scrolls.
    Q_INVOKABLE QVariantMap waveformSourceAt(int row) const;
    // Where a stored row's audio file is on a plugged-in stick, or empty:
    // see storedTrackFileOnSticks(). Asked by the row under the pointer or
    // the open one, so the stat never runs for the whole list.
    Q_INVOKABLE QString storedTrackFile(const QString &relativePath, const QString &stickLabel,
                                        const QVariantList &libraries) const;
    // Every cue on one line each, for the hover tooltip on a closed
    // browse row's cue badge (an open one has cueDetailFor's). Called on
    // hover rather than per row: the browse
    // list is paged precisely so that showing twenty rows costs twenty
    // rows, and fetching every cue of every row to fill tooltips nobody
    // opens would undo that.
    Q_INVOKABLE QString cueSummaryFor(qint64 trackId);

    // Test seam: called on the save's worker before it writes anything,
    // so a test can hold a save while it asks for something else.
    static void setStoreGateForTesting(std::function<void()> gate);

signals:
    void busyChanged();
    void beatGridsAndWaveformsChanged();
    void selectionChanged();
    void progressChanged();
    void currentPhaseChanged();
    void errorMessageChanged();
    void resultChanged();
    void storeChanged();
    void sourceChanged();
    void analysisChanged();
    void filterChanged();
    void actionFeedback(const QString &message, bool isError);
    // Raised by save() when something is staged for deletion. The page
    // puts the question and calls saveConfirmed() on a yes.
    void deletionConfirmationRequired();
    // A save that actually finished its work. Not emitted for a
    // cancelled or failed one, and not for a save() that stopped to ask
    // about deletions -- so a page waiting to leave once its changes are
    // safe can wait on exactly this and nothing else.
    void saveCompleted();
    // A save ended without doing all that was ticked, and the page has to be
    // read: whoever was leaving with it stays.
    void saveLeftWork();

private:
    // The re-read after a backup continues the backup's own bar (#58):
    // `continuing` carries that bar's total and where it stood when the
    // store finished, and the read then runs it to the end.
    void startScan(const QString &libraryPath, const QString &libraryId, const QString &stickLabel,
                   std::optional<ContinuedBar> continuing = std::nullopt);
    void beginSave();
    void onScanFinished(MetadataBackupScanResult &&result);
    void endScanWithoutAPlan(const QString &errorMessage);
    void onSaveFinished();
    // False when the store could not be opened or the delete threw,
    // in which case the marks are deliberately left standing.
    bool applyStagedDeletions();
    void setSaving(bool saving);
    void setWriting(bool writing);
    void setProgress(int current, int total);
    void setCurrentPhase(const QString &phase);
    void setErrorMessage(const QString &message);
    // speaks: whether the reporter may move the bar right now (a scan's,
    // from AsyncRequest::speaksForNext()); always, when empty (the save).
    std::shared_ptr<QtProgressReporter> makeReporter(std::function<bool()> speaks = {});
    // Opened lazily, on the UI thread, for browsing only. A scan and a
    // save each open their own connection on their own thread.
    infrastructure::local::MetadataStore *store();

    QFutureWatcher<MetadataBackupTaskResult> m_saveWatcher;
    StoredTrackListModel m_browseModel;
    BackupProposalListModel m_proposalModel;
    std::unique_ptr<infrastructure::local::MetadataStore> m_store;
    application::CancellationToken m_cancel;

    bool m_saving = false;
    bool m_writing = false;
    bool m_hasResult = false;
    bool m_hasScanned = false;
    bool m_scanCancelled = false;
    // The store is the starting population: a page that opens on a stick
    // it has not scanned would show an empty list and look broken.
    bool m_browsingStore = true;
    bool m_refreshingAfterSave = false;
    int m_progressCurrent = 0;
    int m_progressTotal = 0;
    // The backup's bar, so the re-read after it can continue it.
    std::optional<ContinuedBar> m_storeBar;
    int m_storedTrackCount = 0;
    int m_matchCount = 0;
    int m_tracksSeen = 0;
    int m_alreadyCurrent = 0;
    QString m_unreadCuesNote;
    int m_withoutIdentity = 0;
    int m_otherCopies = 0;
    // From the last scan (MetadataBackupScanResult::analysesToKeep), and
    // whether a Save keeps them: staged by the scan, unstaged with the
    // rest of the staging. Unstaged, a Save keeps the analyses of the
    // tracks it stores only.
    int m_analysesToKeep = 0;
    int m_cueOriginsToKeep = 0;
    // Which of m_stickTracks they are, to count the picked playlist's.
    // Staged rows a Save left alone (outside the picked playlist), staged
    // again in the plan the refresh after it brings.
    std::map<std::string, domain::ReplacedValues> m_keptStaging;
    // The tracks with an analysis or cue origins to keep, by backupTrackKey().
    std::set<std::string> m_analysisKeys;
    void rememberAnalysisKeys();
    std::vector<std::size_t> m_analysesAt;
    std::vector<std::size_t> m_cueOriginsAt;
    bool m_analysesStaged = false;
    // The person unstaged the analyses (Unstage all); kept through the box
    // turned off and on. Cleared by Stage all, a scan, Clear or Discard, and
    // a successful Save.
    bool m_analysesUnstagedByHand = false;
    bool m_backsUpAnalyses = false;
    // The settings, for the stick shown.
    infrastructure::local::AnalysisBackupOptions stickAnalysisOptions() const;
    // The stick's tracks in the picked playlist (all where none is).
    std::vector<domain::Track> stickTracksInScope() const;
    bool inPickedPlaylist(const domain::Track &track) const;
    qint64 m_detailedWaveformBytes = 0;
    qint64 m_analysisBytes = 0;
    qint64 m_artworkBytes = 0;
    QString m_search;
    QString m_playlist;
    QString m_currentPhase;
    QString m_errorMessage;
    QVariantMap m_lastRun;
    QStringList m_playlistNames;
    QStringList m_catalogsUnreadable;
    QString m_playlistsUnreadNote;
    QVariantMap m_playlistTrackCounts;

    // The stick the proposal list was planned against, kept so a save
    // can name its source and a rescan can repeat it.
    QString m_sourceLibraryPath;
    QString m_sourceLibraryId;
    // strongStickIdentityAt(the stick) as the list was read, empty when it
    // has none: whose values are its own (#460). Never shown, never logged.
    QString m_sourceStrongId;
    QString m_sourceStickLabel;
    // The last scan's whole stick reading; see MetadataBackupScanResult.
    std::vector<domain::Track> m_stickTracks;

    // A stick asked for while a save was writing, read once the save is
    // over (docs/async-requests.md: accepted, never dropped).
    struct ScanRequest
    {
        QString libraryPath;
        QString libraryId;
        QString stickLabel;
    };
    std::optional<ScanRequest> m_scanAfterSave;
    // A save of the stick this page reads is running (#371): the read of
    // it, or the Save that reads it again, waits until that save is over,
    // however it ends. Shown as the page's own busy state.
    bool m_scanWaitsForStick = false;
    std::optional<ContinuedBar> m_scanWaitsForStickBar;
    bool m_saveWaitsForStick = false;
    // And the other way round: a save of the stick that starts while the
    // page reads it stops the read, which runs again once the save is
    // over; the count of what there is to keep too.
    bool m_recountWaitsForStick = false;
    // While the Save reads the stick, a save of it is refused (the
    // registry's read mark). Held by the worker too, so it goes only
    // once nothing reads the stick any more.
    std::shared_ptr<void> m_storeReadMark;
    // A Save that waited for a save of the stick reads the stick again
    // first (#371): what was scanned before that save would be stored
    // under a date after it. What was ticked goes over by track; the Save
    // then runs on its own if every ticked track is still offered, and none
    // would replace another stick's value its row did not name.
    bool m_saveAfterRescan = false;
    std::set<std::string> m_rescanTicked;
    bool m_rescanAnalysesUnstaged = false;
    void rescanThenSave();
    bool stickBeingSaved(const QString &libraryPath) const;
    void onStickWritesChanged();
    void launchScan(std::optional<ContinuedBar> continuing);
    void startRecount(bool on);
    // Ends any wait; true when a Save was waiting, which then did not run.
    bool stopWaitingForStick();
    QString sourceStickName() const;

    // Last, so it is destroyed first: its destructor cancels the scan and
    // lets its worker go before anything the endings touch is gone.
    AsyncRequest<infrastructure::local::AnalysisBackupSummary> m_recount{this, [this]() { emit busyChanged(); }};
    AsyncRequest<MetadataBackupScanResult> m_scan{this, [this]() { emit busyChanged(); }};
};

}  // namespace seabass::gui
