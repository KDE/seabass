// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QAbstractListModel>
#include <QStringList>
#include <QVariantList>
#include <QVariantMap>
#include <QFutureWatcher>
#include <QObject>
#include <QPointer>
#include <QQmlEngine>

#include <cstdint>
#include <map>
#include <set>
#include <memory>
#include <string>
#include <vector>

#include "infrastructure/audio/alignment_probe_factory.hpp"
#include "application/ports/cancellation_token.hpp"
#include "gui/async_request.hpp"
#include "gui/edit/direct_write_hold.hpp"
#include "application/use_cases/real_file_sizes.hpp"
#include "domain/duplicate_cleanup.hpp"
#include "gui/qt_progress_reporter.hpp"
#include "infrastructure/cleanup/pending_deletion_manifest.hpp"
#include "infrastructure/cleanup/unused_files_scan.hpp"

namespace seabass::gui
{

class LibraryEditSession;

// Read-only Qt list model over the cleanup plans CleanupController last
// computed. Only groups DuplicateCleanupPlanner found something
// actually removable for (toRemove non-empty) are exposed. A
// degenerate single-track "group" has nothing to clean up.
class CleanupPlanListModel : public QAbstractListModel
{
    Q_OBJECT
    QML_ELEMENT
    QML_UNCREATABLE("Populated by CleanupController; not constructible from QML")

public:
    enum Roles {
        SurvivorRole = Qt::UserRole + 1,
        ToRemoveRole,
        DiffersRole,
        WastedBytesHumanRole,
        NewCueCountRole,
        IncludedRole,
        HasUnpreservableDataAtRiskRole,
        // How many of this group's copies are files no catalog
        // references, and how many of those the planner refuses to
        // delete. Separate from toRemove's own count because the two are
        // removed by different acts -- a row is dropped, a file is
        // deleted -- and the page has to say which it is about to do.
        UnreferencedCountRole,
        UnreferencedHeldBackCountRole,
        // This group's clean-up is staged in the edit session.
        StagedRole,
        StagedDescriptionRole,
        // Why this copy is the one kept, in a sentence: whether the
        // copies really differ, or are identical and a tie was broken.
        SurvivorReasonRole,
        // A copy being removed could not be lined up with the survivor
        // and carries cues it lacks (DuplicateCleanupPlan::
        // hasCuesOnUnalignedCopy): those cues would be lost.
        CuesOnUnalignedCopyRole,
        // Cues of a removed copy that would land off the copy kept once
        // moved onto it, and that the merge would have added
        // (DuplicateCleanupPlan::cuesLeftOut): lost if the group is
        // cleaned up.
        CuesLeftOutRole,
        // The copies are in more than one file format
        // (DuplicateCleanupPlan::mixedFormats), and the sentence that
        // names them.
        MixedFormatsRole,
        MixedFormatsNoteRole,
        // What lining the copies up measured: a sentence for each removed
        // copy that is shifted against the survivor, could not be lined up
        // with it, or would have cues land off its ends. Empty otherwise.
        AlignmentNoteRole,
    };

    explicit CleanupPlanListModel(QObject *parent = nullptr);

    int rowCount(const QModelIndex &parent = QModelIndex()) const override;
    QVariant data(const QModelIndex &index, int role) const override;
    bool setData(const QModelIndex &index, const QVariant &value, int role) override;
    QHash<int, QByteArray> roleNames() const override;
    // Whether row `row` can take the keyboard at all (TabListView's
    // rowUsable): reads only the staged mark, not every role, so a long
    // list is walked over cheaply. False past the end.
    Q_INVOKABLE bool rowTabbable(int row) const;

    void setPlans(std::vector<domain::DuplicateCleanupPlan> plans);
    const std::vector<domain::DuplicateCleanupPlan> &plans() const { return m_plans; }
    bool included(size_t index) const;
    int includedCount() const;
    // Whether a plan passes the current search, and how many included plans
    // do. Staging from a narrowed list says how many of the selected groups
    // the search is hiding, and by default stages only the ones it shows.
    bool isVisible(size_t index) const;
    int includedVisibleCount() const;
    // Removes specific plans (by index into plans()/included(), not
    // visible row) without a full rescan -- for CleanupController::
    // apply() after a successful write: those groups are now merged
    // and gone, and removing them can't change any other group's own
    // classification (DuplicateTrackFinder groups by filename/title+
    // artist+duration only, never cues or row existence). Keeps
    // m_included and m_visibleIndices (the current search filter) in
    // sync with the shrunk m_plans, unlike a naive setPlans() call,
    // which would reset every remaining row's checkbox back to its
    // default and lose whatever the user had actually checked.
    void removePlansAt(std::vector<int> indices);
    // Sets every row's included flag at once (select all / deselect all) -
    // only the currently *visible* rows (see setFilter()), so selecting all
    // while a search is active doesn't silently touch groups scrolled out
    // of view by the filter.
    void setAllIncluded(bool included);

    // Case-insensitive substring match against every track's title/artist
    // in each group (the survivor and every copy to remove). A group is
    // visible if any of them match. Filtering never touches m_included:
    // it's purely a view over the same underlying selection state, so
    // clearing/changing the search text never loses what was checked.
    // Empty query shows everything.
    void setFilter(const QString &query);

    // The plans() index behind a visible row, -1 when out of range.
    int rawIndexForRow(int row) const;
    void setStaged(size_t rawIndex, bool staged, const QString &description);
    void clearStaged();

private:
    std::vector<domain::DuplicateCleanupPlan> m_plans;
    std::vector<QString> m_stagedDescriptions;  // empty = not staged; parallel to m_plans
    // Parallel to m_plans, default true unless the plan differs, has
    // data at risk, has cues on a copy that could not be lined up, or
    // mixes file formats (see those flags in DuplicateCleanupPlan for why
    // each defaults to excluded).
    std::vector<bool> m_included;
    // Indices into m_plans/m_included that pass the current filter, in
    // order, what QML's row-based data()/setData() actually iterate.
    // included(size_t)/plans() stay index-into-m_plans-based (unfiltered)
    // since apply() needs to act on every included group regardless of
    // what the search box currently shows.
    std::vector<size_t> m_visibleIndices;
};

// Read-only Qt list model over the audio files a past cleanup's DB edit
// orphaned but hasn't deleted from disk yet (see PendingDeletionManifest's
// own class comment). Mirrors CleanupPlanListModel's included/excluded
// per-row selection pattern exactly, for the same reason: "act on
// everything found" is rarely what you want to click through blind.
class PendingDeletionListModel : public QAbstractListModel
{
    Q_OBJECT
    QML_ELEMENT
    QML_UNCREATABLE("Populated by CleanupController; not constructible from QML")

public:
    enum Roles {
        FormatRole = Qt::UserRole + 1,
        TitleRole,
        ArtistRole,
        FilePathRole,
        BackupIdRole,
        TimestampRole,
        IncludedRole,
        SizeHumanRole,
    };

    explicit PendingDeletionListModel(QObject *parent = nullptr);

    int rowCount(const QModelIndex &parent = QModelIndex()) const override;
    QVariant data(const QModelIndex &index, int role) const override;
    bool setData(const QModelIndex &index, const QVariant &value, int role) override;
    QHash<int, QByteArray> roleNames() const override;

    void setEntries(std::vector<infrastructure::cleanup::PendingDeletion> entries);
    // Only the rows currently checked, what deleteSelectedPendingFiles() acts on.
    std::vector<infrastructure::cleanup::PendingDeletion> includedEntries() const;
    int includedCount() const;
    // Sets every row's included flag at once (select all / deselect all).
    void setAllIncluded(bool included);
    // Sum of every listed entry's fileSizeBytes, and just the checked
    // ones, "how much space is here" vs "how much would this delete
    // free up right now."
    std::uint64_t totalBytes() const;
    std::uint64_t includedBytes() const;

private:
    std::vector<infrastructure::cleanup::PendingDeletion> m_entries;
    // Parallel to m_entries, default true (everything selected), same
    // default-selected convention as CleanupPlanListModel except when a
    // plan `differs` (there's no equivalent ambiguity here to default
    // away from).
    std::vector<bool> m_included;
};

// The stray-file half of a scan, as the page needs to talk about it.
// A count on its own would be the failure mode this whole area has:
// every field here exists so the page can say what the number is based
// on rather than presenting a partial answer as a complete one. See
// infrastructure/cleanup/stray_file_scan.hpp.
struct StrayFileSummary
{
    int filesFound = 0;
    qulonglong bytesFound = 0;
    int unreadable = 0;
    // The catalogs' own format names ("rekordbox", "engine",
    // "onelibrary"), not display text: FormatLabels.qml is the single
    // source of truth for what a DJ is shown a format called, and this
    // side of the app has no business deciding it.
    QStringList catalogsConsulted;
    bool walkIncomplete = false;
    // The stick's pending-deletion list could not be read: files Clean Up
    // already scheduled may be among the count. Implies walkIncomplete.
    bool pendingDeletionsUnreadable = false;
    bool probeAvailable = false;
    bool usable = false;
    QString refusal;  // shown instead of a count when !usable
};

// Result of a background scan+plan task, see CleanupController::
// rescan(). Built entirely on a worker thread, no access to the
// controller.
struct CleanupTaskResult
{
    std::vector<domain::DuplicateCleanupPlan> plans;
    StrayFileSummary strays;
    // Gathered before scoping, so the picker never shrinks its own
    // choices once a playlist is selected -- same rule as
    // SyncController's playlistNames.
    QStringList playlistNames;
    QString errorMessage;
    // The playlist picked may be either of two, as ambiguousPlaylistText()
    // has it: no plans, but playlistNames is whole, so one can be picked.
    QString playlistRefusal;
    bool cancelled = false;  // stopped via cancelScan(); nothing else is set

    // Groups the scan found and deliberately did not offer, because
    // applying them would take a recording out of one catalog entirely
    // (DuplicateCleanupPlan::wouldStrandAFormat). Counted rather than
    // silently dropped: a group that vanishes with no explanation reads
    // as a scan that missed it, and the DJ would go looking.
    int groupsHeldBackStranding = 0;

    // What the filesystem said about the files these plans would remove.
    // See application::measureRealFileSizes(): the catalogs cannot answer
    // this, because two of the three record no file size at all.
    application::MeasuredFileSizes sizes;

    // How many audio files this scan decoded in order to compare where
    // their music starts and stops (Preferences, "Same
    // duration within N sec will compare audio"). Zero when no pair was
    // in doubt, when the setting leaves no window to be in doubt in, or
    // when the answers were all already cached on the stick.
    //
    // Counted and shown rather than left implicit: decoding is the one
    // part of a duplicate scan that costs real time, and a scan that
    // suddenly takes a minute longer with nothing said about it is
    // exactly the kind of quiet behaviour this project keeps finding.
    int filesAudioCompared = 0;
    // Files the decoder was asked about and gave no answer for: a
    // container it would not open, a file gone from the stick. Counted
    // apart from the successes so "nothing was comparable" and "nothing
    // needed comparing" cannot look the same on the page.
    int filesAudioUnreadable = 0;
    // True when the setting asks for audio comparison and nothing could
    // do it: no decoder built in, or one that is linked but did not
    // load and answered nothing for every file it was handed. Either
    // way the scan fell back to comparing stored lengths alone, and
    // says so rather than reporting a clean run.
    bool audioComparisonUnavailable = false;

    // True when rows from every catalog on the stick were folded into
    // files before grouping. False when a catalog could not be read, in
    // which case this scan saw one catalog's rows and cannot say what
    // the others hold -- see runRescanTask() for why that forbids
    // collapsing rather than merely reducing what is found.
    bool collapsedAcrossCatalogs = false;

    // Lining the copies up before their cues are merged (domain/
    // duplicate_cue_shift.hpp): pairs that could not be lined up, and
    // whether audio can be decoded here at all, and if not, why (not in
    // this build, or its decoder did not load).
    int pairsNotLinedUp = 0;
    // The tracks whose group was left alone, their cues unread.
    std::vector<domain::Track> unreadCues;
    infrastructure::audio::AudioDecoding alignmentDecoding = infrastructure::audio::AudioDecoding::Available;
};

// Result of a background pending-deletion apply task, see
// CleanupController::deleteSelectedPendingFiles(). There's nothing here to undo (a deleted audio file
// is gone, the DB edit that orphaned it was already backed up
// separately, back when it was first removed from the library), so
// there's no UndoableBackup list.
struct PendingDeletionApplyResult
{
    QString errorMessage;
    QString statusMessage;
    int deleted = 0;  // gone from disk (or found already gone)
    int failed = 0;   // still on disk after a delete was tried
    int total = 0;    // files the fresh scan confirmed safe to delete
    bool cancelled = false;
};

// One automatic backup record nothing in Seabass can restore from any
// more, as the Free Up Space page lists it. See
// CleanupController::refreshStaleBackups().
struct StaleBackup
{
    QString id;
    QString label;
    QString when;
    std::uint64_t bytes = 0;
};

// Result of a background listing of stale backups. `generation` lets the
// controller drop an answer a newer request has overtaken.
struct StaleBackupsListResult
{
    std::vector<StaleBackup> backups;
    int generation = 0;
};

// What a background look for unused files found (#385), see
// CleanupController::refreshUnusedFiles(). `generation` lets the controller
// drop an answer a newer request has overtaken.
struct UnusedFilesTaskResult
{
    infrastructure::cleanup::UnusedFilesScan scan;
    QString errorMessage;
    int generation = 0;
};

// Result of a background prune, see CleanupController::pruneStaleBackups().
struct StaleBackupsPruneResult
{
    QString errorMessage;
    int removed = 0;
    int failed = 0;
    int total = 0;
    bool cancelled = false;
};

// Wraps DuplicateCleanupPlanner + both formats' LibraryCleanupWriter
// implementations for QML: scans a library, finds duplicate groups,
// plans a survivor for each, and (for included groups) removes every
// other copy, merging their cues onto the survivor first and fixing
// up playlist membership on both formats, backing up before every
// write, mirroring every other controller's safety pattern exactly.
//
// Deliberately does NOT delete the doomed tracks' audio files: apply()
// stops at removing their library entries and appending them to
// PendingDeletionManifest, so the actual (irreversible, cross-format)
// file deletion stays a distinct, separately-reviewed step.
//
// Clean-ups are staged, not written: apply() stages one CleanupGroupChange
// per included group in the library's LibraryEditSession (the first one
// takes the edit lock), rows show it, and the page's Save writes them; a
// group whose change reached the stick disappears. deleteSelectedPendingFiles()
// stays a direct write (it deletes files, there is nothing to stage).
class CleanupController : public QObject
{
    Q_OBJECT
    QML_ELEMENT
    Q_PROPERTY(seabass::gui::CleanupPlanListModel *plans READ plansModel CONSTANT)
    Q_PROPERTY(bool busy READ busy NOTIFY busyChanged)
    // True while a read-only rescan or manual-merge plan runs (never
    // during a write): it can be stopped via cancelScan(), after which
    // scanCancelled() fires.
    Q_PROPERTY(bool scanCancellable READ scanCancellable NOTIFY busyChanged)
    Q_PROPERTY(bool writing READ writing NOTIFY writingChanged)
    // A pending-file deletion is running and can still be stopped
    // between two files (see cancelWrite()).
    Q_PROPERTY(bool writeCancellable READ writeCancellable NOTIFY writingChanged)
    Q_PROPERTY(int stagedCount READ stagedCount NOTIFY plansChanged)
    Q_PROPERTY(int scanCurrent READ scanCurrent NOTIFY scanProgressChanged)
    Q_PROPERTY(int scanTotal READ scanTotal NOTIFY scanProgressChanged)
    Q_PROPERTY(QString errorMessage READ errorMessage NOTIFY errorMessageChanged)
    Q_PROPERTY(QString statusMessage READ statusMessage NOTIFY statusMessageChanged)
    // What the last scan's audio comparison did, in one line, or empty
    // when there is nothing to say. Its own property rather than folded
    // into statusMessage, which is the green "saved" line and would
    // either be overwritten by the next save or colour this as a
    // success it is not.
    Q_PROPERTY(QString audioComparisonNote READ audioComparisonNote NOTIFY plansChanged)
    Q_PROPERTY(bool canUndo READ canUndo NOTIFY canUndoChanged)
    Q_PROPERTY(QString totalWastedBytesHuman READ totalWastedBytesHuman NOTIFY plansChanged)
    Q_PROPERTY(QStringList playlistNames READ playlistNames NOTIFY plansChanged)
    // The error on show is that the playlist asked for may be either of two
    // (ambiguousPlaylistText()): the page stays on it, it is not missing.
    Q_PROPERTY(bool playlistRefused READ playlistRefused NOTIFY plansChanged)
    // Raw byte counts, for the space diagram on the Clean Up page. The
    // *Human strings above stay because they are what the prose reads
    // from; a bar drawn to scale needs the numbers themselves, and
    // parsing "8.7 GB" back out of a formatted string to draw it would
    // be both lossy and absurd.
    Q_PROPERTY(qlonglong totalWastedBytes READ totalWastedBytes NOTIFY plansChanged)
    Q_PROPERTY(qlonglong includedWastedBytes READ includedWastedBytes NOTIFY includedChanged)
    // Capacity of the stick being cleaned, so the diagram can show what
    // is reclaimed against what is actually there. 0 when it cannot be
    // read (no stick, or a path that is not on one) -- QML must treat 0
    // as "unknown" and draw nothing rather than an empty disk.
    Q_PROPERTY(qlonglong stickTotalBytes READ stickTotalBytes NOTIFY plansChanged)
    Q_PROPERTY(qlonglong stickFreeBytes READ stickFreeBytes NOTIFY plansChanged)
    Q_PROPERTY(int includedCount READ includedCount NOTIFY includedChanged)
    // The included groups the search currently shows; equal to
    // includedCount without a search.
    Q_PROPERTY(int includedVisibleCount READ includedVisibleCount NOTIFY includedChanged)
    // The stray-file half of the last scan, for the page's own account
    // of what it looked at: {filesFound, bytesHuman, unreadable,
    // catalogsConsulted, walkIncomplete, pendingDeletionsUnreadable,
    // probeAvailable, usable, refusal}. A map rather than nine properties because it is one
    // paragraph of text on one page, and every field of it is only ever
    // read together with the others.
    Q_PROPERTY(QVariantMap unreferencedFiles READ unreferencedFiles NOTIFY plansChanged)
    // The analysis, artwork and temporary files no library on the stick
    // uses (#385), as refreshUnusedFiles() found them: {state, fileCount,
    // bytesHuman, analysisCount, artworkCount, tempCount, notes,
    // consulted, walkIncomplete, refusal}. state is "idle" before a look,
    // "scanning", "nothing", "list" or "refused".
    Q_PROPERTY(QVariantMap unusedFiles READ unusedFiles NOTIFY unusedFilesChanged)
    // The files unusedFiles counts, each {path, bytesHuman, kind} ("analysis", "artwork" or "leftover"), for
    // the page to show before anything is staged.
    Q_PROPERTY(QVariantList unusedFilesList READ unusedFilesList NOTIFY unusedFilesChanged)
    // The removal is staged and waits for Save.
    Q_PROPERTY(bool unusedFilesStaged READ unusedFilesStaged NOTIFY unusedFilesChanged)
    Q_PROPERTY(seabass::gui::PendingDeletionListModel *pendingDeletions READ pendingDeletionsModel CONSTANT)
    Q_PROPERTY(int pendingDeletionsIncludedCount READ pendingDeletionsIncludedCount NOTIFY pendingDeletionsChanged)
    Q_PROPERTY(QString totalPendingBytesHuman READ totalPendingBytesHuman NOTIFY pendingDeletionsChanged)
    Q_PROPERTY(QString includedPendingBytesHuman READ includedPendingBytesHuman NOTIFY pendingDeletionsChanged)
    // The automatic backups from earlier saves that nothing in Seabass can
    // restore from any more (see refreshStaleBackups()), oldest first, each
    // {id, label, when, sizeHuman, bytes}.
    Q_PROPERTY(QVariantList staleBackups READ staleBackups NOTIFY staleBackupsChanged)
    Q_PROPERTY(int staleBackupCount READ staleBackupCount NOTIFY staleBackupsChanged)
    Q_PROPERTY(QString staleBackupBytesHuman READ staleBackupBytesHuman NOTIFY staleBackupsChanged)
    // The write running is pruneStaleBackups(), not the file deletion, so
    // the page can say which it is.
    Q_PROPERTY(bool pruningBackups READ pruningBackups NOTIFY writingChanged)
    // True from a refreshStaleBackups() until its answer lands, so the page
    // does not say "no old backups" about a stick it has not looked at yet.
    Q_PROPERTY(bool listingStaleBackups READ listingStaleBackups NOTIFY staleBackupsChanged)

public:
    explicit CleanupController(QObject *parent = nullptr);
    ~CleanupController() override;

    CleanupPlanListModel *plansModel() { return &m_model; }
    // A scan or merge plan outstanding (docs/async-requests.md), or the
    // pending-deletion write running.
    bool busy() const { return m_scan.busy() || m_deleting; }
    bool writing() const;
    QString writingRefusalText() const;
    int stagedCount() const { return static_cast<int>(m_stagedBySurvivor.size()); }
    int scanCurrent() const { return m_scanCurrent; }
    int scanTotal() const { return m_scanTotal; }
    QString errorMessage() const { return m_errorMessage; }
    QString statusMessage() const { return m_statusMessage; }
    QString audioComparisonNote() const { return m_audioComparisonNote; }
    bool canUndo() const;
    QString totalWastedBytesHuman() const;
    QStringList playlistNames() const { return m_playlistNames; }
    bool playlistRefused() const { return !m_playlistRefusal.isEmpty() && errorMessage() == m_playlistRefusal; }
    qlonglong totalWastedBytes() const;
    qlonglong includedWastedBytes() const;
    qlonglong stickTotalBytes() const;
    qlonglong stickFreeBytes() const;
    int includedCount() const { return m_model.includedCount(); }
    int includedVisibleCount() const { return m_model.includedVisibleCount(); }
    QVariantMap unreferencedFiles() const;
    QVariantMap unusedFiles() const;
    QVariantList unusedFilesList() const;
    bool unusedFilesStaged() const;
    PendingDeletionListModel *pendingDeletionsModel() { return &m_pendingModel; }
    int pendingDeletionsIncludedCount() const { return m_pendingModel.includedCount(); }
    QString totalPendingBytesHuman() const;
    QString includedPendingBytesHuman() const;
    QVariantList staleBackups() const;
    int staleBackupCount() const { return static_cast<int>(m_staleBackups.size()); }
    QString staleBackupBytesHuman() const;
    bool pruningBackups() const { return m_pruning; }
    bool listingStaleBackups() const { return m_listingStaleBackups; }

    // format is "rekordbox" or "engine"; path is the corresponding
    // DetectedStick.rekordboxPath / .enginePath.
    //
    // playlistName and searchQuery scope the review to part of the
    // library, empty meaning the whole of it. Both can narrow at once.
    // Scoping applies to the
    // finished track list, stray files included: a stray copy of a
    // scoped track must stay reachable, or narrowing would hide exactly
    // the copies this page exists to find.
    Q_INVOKABLE void scan(const QString &format, const QString &path, const QString &playlistName = QString(),
                           const QString &searchQuery = QString());

    // Same convention as ScanController::hasOneLibrary(), lets QML show
    // that a rekordbox-format cleanup also mirrors into OneLibrary when
    // it's present on this stick.
    Q_INVOKABLE bool hasOneLibrary(const QString &pioneerRoot) const;

    // Whether plan row `row` can take the keyboard (TabListView's
    // rowUsable), answered by the model without building every role.
    Q_INVOKABLE bool rowTabbablePlan(int row) const { return m_model.rowTabbable(row); }

    // Builds and populates `plans` with a single manually-declared merge
    // of exactly two tracks (by sourceId), reusing the same survivor/cue-
    // merge planning DuplicateCleanupPlanner already does for auto-
    // detected groups, for ScanPage.qml's "Merge with..." picker,
    // where the user (not DuplicateTrackFinder) has already decided these
    // two are the same track. apply() then works exactly as it does for
    // an auto-detected plan, no separate apply path needed.
    Q_INVOKABLE void planManualMerge(const QString &format, const QString &path, const QString &sourceIdA,
                                      const QString &sourceIdB);

    Q_INVOKABLE void setIncluded(int index, bool included);
    Q_INVOKABLE void setAllIncluded(bool included);

    // Filters the visible duplicate groups by title/artist (see
    // CleanupPlanListModel::setFilter()). Purely a view filter, never
    // changes which groups are included, and apply() still acts on every
    // included group regardless of the current search text.
    Q_INVOKABLE void search(const QString &query);

    // Stages cleaning up every currently-included group: cues merged onto
    // the survivor, playlist membership fixed up on both formats, backed
    // up first. Does NOT delete any audio file, see the class comment.
    // matchingSearchOnly leaves out included groups the search is hiding.
    Q_INVOKABLE void apply(bool matchingSearchOnly = false);
    // row is the visible row (the delegate index).
    Q_INVOKABLE void unstage(int row);
    // Every staged group at once, for Escape. Loses no work: the
    // checkboxes keep their state, so staging again restores exactly
    // what was there.
    Q_INVOKABLE void unstageAll();

    // Reverts every file the last save touched (the session's undo).
    Q_INVOKABLE void undoLastOperation();

    // Re-reads this format's pending-deletion entries from
    // Seabass/orphaned/pending-deletions.jsonl on the stick and repopulates
    // pendingDeletions. Cheap (a small text file plus a stat() per entry
    // for its current size), so this runs synchronously rather than on a
    // background thread, called automatically after every scan()/
    // apply(), but QML can also call it directly.
    Q_INVOKABLE void refreshPendingDeletions();

    // Sets format/path and loads pendingDeletions only, unlike scan(),
    // does NOT kick off the (potentially slow, whole-library) duplicate-
    // group rescan. For PendingDeletionsPage, whose entire purpose is the
    // pending-deletions list: forcing a full rescan just to show a small
    // manifest file would be a pointless wait.
    Q_INVOKABLE void loadPendingDeletionsOnly(const QString &format, const QString &path);

    Q_INVOKABLE void setPendingDeletionIncluded(int index, bool included);
    Q_INVOKABLE void setAllPendingDeletionIncluded(bool included);

    // For every currently-checked pendingDeletions entry: re-scans the
    // library fresh and, ONLY for entries resolvePendingDeletions()
    // confirms are genuinely no longer referenced by any current track,
    // deletes the file from disk and clears it from the manifest.
    // Entries still referenced (by anything, whether checked or not) are
    // never deleted no matter what the manifest said, see
    // resolvePendingDeletions()'s own doc comment for why the manifest
    // alone is never trusted. Irreversible: unlike apply(), there is no
    // undo for an actual file deletion.
    Q_INVOKABLE void deleteSelectedPendingFiles();
    // Stops deleteSelectedPendingFiles() after the file being deleted
    // right now; pendingDeletionsWriteFinished() then says how many went.
    Q_INVOKABLE void cancelWrite();
    bool writeCancellable() const { return m_writing && !m_pendingDeleteCancel.cancelled(); }

    // Lists, on a worker thread, the automatic backup records on this
    // stick that Undo Last Save cannot use: every one except those the
    // library's open edit session would restore and those an interrupted
    // save's note names. Undo is the only thing in Seabass that reads a
    // record back, so the rest only take space. A backup the user asked
    // for is never listed. No backups folder is an empty list, not an
    // error.
    Q_INVOKABLE void refreshStaleBackups();
    // Looks on the stick `libraryPath` belongs to for files no library on
    // it uses, off the GUI thread; unusedFiles follows. Lists only.
    Q_INVOKABLE void refreshUnusedFiles(const QString &libraryPath);
    // Stages the removal of the files unusedFiles lists, as a save of its own (RemoveUnusedFilesChange):
    // refused, and said, while anything else is staged, while a write runs, or when the stick has not the
    // room to back every file up for Undo. False when nothing was staged.
    Q_INVOKABLE bool stageUnusedFilesRemoval();
    Q_INVOKABLE void unstageUnusedFilesRemoval();
    // Deletes the listed stale backups, oldest first, under the stick's
    // write lock, cancellable between two records like
    // deleteSelectedPendingFiles(). What Undo needs is worked out again
    // right before it starts, and only records that are still stale then
    // go. staleBackupsPruneFinished() carries the summary.
    Q_INVOKABLE void pruneStaleBackups();

    bool scanCancellable() const { return m_scan.busy() && !writing(); }
    Q_INVOKABLE void cancelScan();

signals:
    void scanCancelled();
    void busyChanged();
    void writingChanged();
    void scanProgressChanged();
    void errorMessageChanged();
    void statusMessageChanged();
    void canUndoChanged();
    void plansChanged();
    void includedChanged();
    void pendingDeletionsChanged();
    // After deleteSelectedPendingFiles(): {written, total, unit, verb,
    // cancelled, error}, the OperationSummaryDialog shape.
    void pendingDeletionsWriteFinished(const QVariantMap &summary);
    void staleBackupsChanged();
    void unusedFilesChanged();
    // After pruneStaleBackups(): the same OperationSummaryDialog shape.
    void staleBackupsPruneFinished(const QVariantMap &summary);
    // Another instance is editing this library; no file was deleted.
    void lockRefused(const QVariantMap &holder);

private:
    // restart: supersede even a scan of the same scope, because what it
    // read is out of date (after an undo or a write).
    void rescan(bool restart = false);
    void startScanRequest(const QString &key, bool restart, AsyncRequest<CleanupTaskResult>::Work work);
    void onRescanFinished(CleanupTaskResult &&result);
    void onDeletePendingFinished();
    void onPruneFinished();
    // The backup records Undo Last Save could still use that the GUI
    // thread knows of: the open session's, or the one the registry kept
    // when that session went. The interrupted-save note is
    // read on the worker, beside the records themselves.
    std::set<std::string> sessionBackupIds() const;
    void attachSession();
    void stagePlan(size_t rawIndex);
    int cleanupItemCountHint() const;
    int indexOfSurvivor(const std::string &survivorSourceId) const;
    void setDeleting(bool deleting);
    void setWriting(bool writing);
    void setScanProgress(int current, int total);
    void setErrorMessage(const QString &message);
    void setStatusMessage(const QString &message);
    // A "Staged N ... Press Save" line, true only while something is
    // staged: cleared when the last group lands, is unstaged, or is
    // discarded. Kept apart from other status messages so clearing it
    // never wipes one of those.
    void setStagedStatusMessage(const QString &message);
    void clearStagedStatusIfNothingStaged();
    // speaks: whether it may move the bar right now; a scan passes
    // m_scan.speaksForNext(), the delete (no scan runs beside it) always.
    std::shared_ptr<QtProgressReporter> makeReporter(std::function<bool()> speaks);

    CleanupPlanListModel m_model;
    PendingDeletionListModel m_pendingModel;
    StrayFileSummary m_strays;
    application::CancellationToken m_pendingDeleteCancel;  // fresh per deleteSelectedPendingFiles()
    // The library's lock for the pending-deletion write, released by the
    // write's own ending or, whatever happens to that, by this going away.
    // It names the library it took, so a scope change mid-write cannot
    // make it give back another one's.
    DirectWriteHold m_writeHold;
    // A scan asked for while the write ran, answered once it is over.
    bool m_rescanAfterWrite = false;
    QPointer<LibraryEditSession> m_session;
    struct StagedInfo
    {
        QString changeId;
        QString description;
    };
    std::map<std::string, StagedInfo> m_stagedBySurvivor;  // survivor sourceId -> what is staged
    QFutureWatcher<PendingDeletionApplyResult> m_pendingWriteWatcher;
    QFutureWatcher<StaleBackupsPruneResult> m_pruneWatcher;
    std::vector<StaleBackup> m_staleBackups;
    int m_staleGeneration = 0;
    int m_unusedGeneration = 0;
    bool m_unusedScanning = false;
    bool m_unusedLooked = false;
    infrastructure::cleanup::UnusedFilesScan m_unusedFiles;
    QString m_unusedError;
    QString m_unusedLibraryPath;
    bool m_pruning = false;
    bool m_listingStaleBackups = false;
    QString m_format;
    QString m_playlistName;
    QStringList m_playlistNames;
    QString m_playlistRefusal;
    QString m_searchQuery;
    QString m_path;
    QString m_pathStrongId;  // strongStickIdentityAt(m_path's stick) when it was read
    bool m_deleting = false;
    bool m_writing = false;
    int m_scanCurrent = 0;
    int m_scanTotal = 0;
    QString m_errorMessage;
    QString m_statusMessage;
    QString m_audioComparisonNote;
    bool m_statusIsAboutStaging = false;

    // Last, so it is destroyed first: it cancels a scan and lets it go.
    AsyncRequest<CleanupTaskResult> m_scan{this, [this]() { emit busyChanged(); }};
};

}  // namespace seabass::gui
