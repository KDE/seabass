// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QFutureWatcher>
#include <QObject>
#include <QPointer>
#include <QQmlEngine>
#include <QSet>
#include <QStringList>
#include <QVariantList>
#include <QVariantMap>

#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "domain/cross_source_sync_conflict.hpp"
#include "domain/sync_planning.hpp"
#include "infrastructure/engine/engine_import_state.hpp"
#include "application/ports/cancellation_token.hpp"
#include "application/use_cases/copy_beat_grids.hpp"
#include "gui/qt_progress_reporter.hpp"
#include "domain/cue_offset_repair.hpp"
#include "gui/cue_offset_list_model.hpp"
#include "gui/staged_cue_edit_controller.hpp"
#include "gui/sync_plan_list_model.hpp"

namespace seabass::application
{
class StretchWeights;
}

namespace seabass::gui
{

class LibraryEditSession;
struct SyncAnalysisStaging;

// Result of a background analyze task, see SyncController::analyze().
// Built entirely on a worker thread, with no access to the controller.
struct SyncTaskResult
{
    std::vector<domain::SyncPlan> plans;  // combined across every present pair, actionable only, conflict-free
    std::vector<domain::CrossSourceSyncConflict> conflicts;  // see CrossSourceConflictDetector::detect()
    int rekordboxTrackCount = 0;
    int engineTrackCount = 0;
    int oneLibraryTrackCount = 0;  // 0 when this stick has no OneLibrary export
    // Union of playlist names across every catalog scanned, built from the
    // *unfiltered* scan regardless of which TrackScope analyze() was asked
    // for -- so picking a playlist never shrinks the picker's own list of
    // choices. Same shape as ScanController's own playlistNames/
    // playlistTrackCounts.
    QStringList playlistNames;
    // The playlist picked may be either of two, as ambiguousPlaylistText()
    // has it: nothing compared, but the names are whole.
    QString playlistRefusal;
    QVariantMap playlistTrackCounts;
    QString errorMessage;  // empty on success
    bool cancelled = false;  // stopped via cancelScan(); nothing else is set
    // Whether a Denon player will offer to import the rekordbox library
    // over the Engine one (see engine_import_state.hpp), read with the
    // catalogs so the page can offer to settle it with the sync.
    infrastructure::engine::RekordboxImportState importState;
    // With an analysis switch on only: the tracks in scope no plan or
    // conflict carries to Engine whose analysis a copy would change (rows
    // of their own, SyncPlanListModel), and what the plans whose cues go
    // from rekordbox onto Engine carry of it, by Engine sourceId.
    std::vector<SyncAnalysisOnlyTrack> analysisOnly;
    std::map<std::string, SyncRiderAnalysis> riders;
    // Whether the analysis could be copied at all (rekordbox and Engine on
    // the stick), and the switches the preview ran with (both off when
    // not): staging compares Preferences with these.
    bool analysisApplies = false;
    bool analysedGrids = false;
    bool analysedWaveforms = false;
    // Tracks whose analysis the preview could not check, and whether the
    // whole preview failed: unsure, said on the page, never "in step".
    int analysisUnchecked = 0;
    // Tracks without a row whose grid was left out for Engine's cues (#414),
    // by title: off its beats, and not to be compared.
    QStringList gridsLeftOut;
    QStringList gridsNotCompared;
    bool analysisCheckFailed = false;
    // The tracks left alone for their unread cues (#263).
    std::vector<domain::Track> unreadCues;
    // #516, over every plan, the quiet ones too: tracks with a hot cue and
    // a loop on one rekordbox pad, and tracks with a loop of Engine's no
    // rekordbox pad was free for.
    int padPairTracks = 0;
    int loopsLeftOutTracks = 0;
    // Matched tracks whose cues are a few milliseconds off on
    // one side (#121, domain::findCueOffsets): rekordbox and Engine rows
    // only, MP3s whose lead-in was read, with the stick's log as evidence.
    std::vector<domain::CueOffsetFinding> cueOffsets;
};

// Wraps SyncLibraries for QML: two-phase, non-destructive sync across
// every pair of catalogs actually present on a stick. Originally this
// only ever compared rekordbox against Engine, with OneLibrary bolted on
// as a one-directional best-effort mirror whenever a write landed on
// rekordbox; that meant OneLibrary's own cues (if it had any rekordbox/
// Engine didn't) never propagated anywhere, and the mirror only fired for
// one of the three possible pairs. Every pair now gets the exact same
// real diff+direction treatment (domain::TrackMatcher / domain::
// SyncPlanner, matching primarily by exact resolved file path -- the
// same physical file on the same stick, format-agnostic and far more
// reliable than title+artist+duration), and all three pairs' actionable
// plans are combined into one list. analyze() only ever reads.
//
// Edits are staged, not written, and the tick is the staging (#548): what
// is ticked is what Save writes. No track starts ticked; ticking one, or
// Select All, stages one SyncPlanChange per target track in the library's
// LibraryEditSession (the first one takes the edit lock), and the page's
// Save writes them all. resolveConflict() is the other way in -- a pick is itself the
// edit, so it stages at once. A row whose change reached the stick
// disappears from the list.
class SyncController : public StagedCueEditController
{
    Q_OBJECT
    QML_ELEMENT
    Q_PROPERTY(seabass::gui::SyncPlanListModel *plans READ plansModel CONSTANT)
    Q_PROPERTY(int rekordboxTrackCount READ rekordboxTrackCount NOTIFY analysisChanged)
    Q_PROPERTY(int engineTrackCount READ engineTrackCount NOTIFY analysisChanged)
    Q_PROPERTY(int oneLibraryTrackCount READ oneLibraryTrackCount NOTIFY analysisChanged)
    // Backs the Playlist picker in SyncPage.qml -- same shape/convention as
    // ScanController's own playlistNames/playlistTrackCounts (index 0 of
    // ["All tracks"] + these is the "no filter" choice; see
    // PlaylistListView.qml).
    Q_PROPERTY(QStringList playlistNames READ playlistNames NOTIFY analysisChanged)
    // The error on show is that the playlist asked for may be either of two
    // (ambiguousPlaylistText()): the page stays on it, it is not missing.
    Q_PROPERTY(bool playlistRefused READ playlistRefused NOTIFY analysisChanged)
    Q_PROPERTY(QVariantMap playlistTrackCounts READ playlistTrackCounts NOTIFY analysisChanged)
    // The list's own numbers, straight from SyncPlanListModel. A "plan" is
    // a track ready to sync and a "conflict" one waiting for a decision;
    // "visible" is what the search shows; "selected" is ticked.
    Q_PROPERTY(int planCount READ planCount NOTIFY listChanged)
    Q_PROPERTY(int conflictCount READ conflictCount NOTIFY listChanged)
    Q_PROPERTY(int visiblePlanCount READ visiblePlanCount NOTIFY listChanged)
    Q_PROPERTY(int visibleConflictCount READ visibleConflictCount NOTIFY listChanged)
    Q_PROPERTY(int selectedCount READ selectedCount NOTIFY listChanged)
    Q_PROPERTY(int selectedVisibleCount READ selectedVisibleCount NOTIFY listChanged)
    // Ticked and not on show: the search hides it, or it was ticked with
    // another playlist open. Save writes it all the same.
    Q_PROPERTY(int selectedElsewhereCount READ selectedElsewhereCount NOTIFY listChanged)
    // The player's import prompt, the same fact Library Health shows. A
    // sync is where a DJ finds out the hard way: the stick's rekordbox
    // library moved on since the player last imported it (a rekordbox
    // export), the player offers the import, and accepting it replaces
    // the Engine side, the cues this page just levelled included. The
    // save loop keeps the two level only when they were level before a
    // save; an offer to mark it imported belongs here as well.
    // Cues that arrived on their targets in the saves made since the last
    // staging began: what the page says once the list is empty ("12 cues
    // synced"). Counted the way a row counts them (cueChangeOf: gained hot
    // and memory cues, in the source's terms), added as each change lands.
    Q_PROPERTY(int syncedCueCount READ syncedCueCount NOTIFY syncedChanged)
    Q_PROPERTY(bool playerWillOfferImport READ playerWillOfferImport NOTIFY importStateChanged)
    Q_PROPERTY(bool importMarkStaged READ importMarkStaged NOTIFY importStateChanged)
    // With "Copy beat grids/waveforms from rekordbox to Engine" on
    // (Preferences): how many of the ready tracks have their cues already
    // in step and get only rekordbox's analysis (SyncAnalysisOnlyTrack).
    // They are rows like the others, counted in planCount and the
    // selected counts, ticked like them. 0 with both switches
    // off.
    Q_PROPERTY(int analysisOnlyCount READ analysisOnlyCount NOTIFY listChanged)
    // The ready tracks whose plan writes Engine's cue over a 0:00 cue on
    // rekordbox (SyncPlan::Reason::StartCueOverEngine, "Ignore cues at
    // 0:00" on): the page's inline note above the list counts them and
    // links to Cues at 0:00. Straight from the list, so it moves with it
    // (a rescan, a row whose change landed). 0 with the preference off:
    // then a 0:00 cue is a cue like any other and no plan carries the
    // reason. The count is what the plan does, not what will be saved: an
    // unticked row still counts, and a track that needs a decision is
    // left out (its plan carries no such reason).
    Q_PROPERTY(int startCueOverEngineCount READ startCueOverEngineCount NOTIFY listChanged)
    // #516, counted over every plan of the scan, the quiet ones too:
    // tracks whose rekordbox copy has a hot cue and a loop on one pad
    // (SyncPlan::padPairs), and tracks with a loop of Engine's that found
    // no free pad in rekordbox (SyncPlan::engineLoopsLeftOut). The page's
    // two counted lines above the list.
    Q_PROPERTY(int padPairTrackCount READ padPairTrackCount NOTIFY listChanged)
    Q_PROPERTY(int loopsLeftOutTrackCount READ loopsLeftOutTrackCount NOTIFY listChanged)
    // With an analysis switch on: "Beat grids and waveforms could not be
    // checked for N tracks." when the preview failed for some tracks, or
    // "... could not be checked." when it failed as a whole; empty when
    // every track was checked. Never shown as "nothing to sync".
    Q_PROPERTY(QString analysisUncheckedText READ analysisUncheckedText NOTIFY analysisChanged)
    // The last read took ticks out, because their rows no longer say what was
    // ticked; until the next tick or read.
    Q_PROPERTY(QString untickedText READ untickedText NOTIFY untickedTextChanged)
    // The tracks left alone because their cues could not be read, or "".
    Q_PROPERTY(QString unreadCuesText READ unreadCuesText NOTIFY analysisChanged)
    // "Cues a few milliseconds off" (#121): matched tracks whose
    // cues sit a few tens of milliseconds off on one side, a section of
    // their own below the list. A row whose side is known is moved by
    // "Move All Known" or its own button; one nothing explains is listed
    // with both positions and moved only by the DJ's pick of a side.
    Q_PROPERTY(seabass::gui::CueOffsetListModel *cueOffsets READ cueOffsetsModel CONSTANT)
    Q_PROPERTY(int cueOffsetKnownCount READ cueOffsetKnownCount NOTIFY cueOffsetsChanged)
    Q_PROPERTY(int cueOffsetStagedCount READ cueOffsetStagedCount NOTIFY cueOffsetsChanged)

public:
    explicit SyncController(QObject *parent = nullptr);

    // What a unit of each stretch of the scan costs: its one bar is
    // planned and moved with these, so it keeps the pace of the work.
    static const application::StretchWeights &scanWeights();

    SyncPlanListModel *plansModel() { return &m_model; }
    int rekordboxTrackCount() const { return m_rekordboxTrackCount; }
    int engineTrackCount() const { return m_engineTrackCount; }
    int oneLibraryTrackCount() const { return m_oneLibraryTrackCount; }
    QStringList playlistNames() const { return m_playlistNames; }
    bool playlistRefused() const { return !m_playlistRefusal.isEmpty() && errorMessage() == m_playlistRefusal; }
    QVariantMap playlistTrackCounts() const { return m_playlistTrackCounts; }
    int planCount() const { return m_model.planCount(); }
    int conflictCount() const { return m_model.conflictCount(); }
    int visiblePlanCount() const { return m_model.visiblePlanCount(); }
    int visibleConflictCount() const { return m_model.visibleConflictCount(); }
    int selectedCount() const { return m_model.selectedCount(); }
    int selectedVisibleCount() const { return m_model.selectedVisibleCount(); }
    int selectedElsewhereCount() const { return stagedCount() - selectedVisibleCount(); }
    int syncedCueCount() const { return m_syncedCueCount; }
    bool playerWillOfferImport() const { return m_importState.playerWillOfferImport(); }
    bool importMarkStaged() const { return m_importMarkStaged; }
    int analysisOnlyCount() const { return m_model.analysisOnlyCount(); }
    int startCueOverEngineCount() const;
    int padPairTrackCount() const { return m_padPairTracks; }
    int loopsLeftOutTrackCount() const { return m_loopsLeftOutTracks; }
    // The two counts from every plan a scan made (actionable or not).
    void notePadCounts(const std::vector<domain::SyncPlan> &everyPlan);
    QString analysisUncheckedText() const;
    QString untickedText() const { return m_untickedText; }
    QString unreadCuesText() const { return m_unreadCuesText; }
    CueOffsetListModel *cueOffsetsModel() { return &m_cueOffsets; }
    int cueOffsetKnownCount() const { return m_cueOffsets.knownUnstagedCount(); }
    int cueOffsetStagedCount() const { return m_cueOffsets.stagedCount(); }

    // Stages moving the off cues of cueOffsets' row `row` on `side`
    // ("engine" or "rekordbox"); an empty side takes the row's own, and a
    // row whose side is unknown is then left alone (unsure: the DJ picks).
    // Staging the other side replaces what was staged. Save writes it,
    // backed up first.
    Q_INVOKABLE bool stageCueOffset(int row, const QString &side = QString());
    Q_INVOKABLE void unstageCueOffset(int row);
    // Every row whose side is known and is not staged yet; never an
    // unknown one. Returns how many were staged.
    Q_INVOKABLE int stageKnownCueOffsets();

    // Phase 1: read-only. rekordboxPath/enginePath are the stick's
    // DetectedStick.rekordboxPath / .enginePath (either may be empty if
    // that catalog isn't present); OneLibrary is picked up automatically
    // whenever exportLibrary.db exists under rekordboxPath, same
    // convention as every other feature in this app. playlistName empty
    // (the default) analyzes the whole library; a real name scopes
    // matching, the list, and the three track counts to just that
    // playlist's tracks -- playlistNames/playlistTrackCounts themselves
    // stay unfiltered so the picker never shrinks its own choices.
    Q_INVOKABLE void analyze(const QString &rekordboxPath, const QString &enginePath,
                              const QString &playlistName = QString());

    // Narrows the list by title/artist without rescanning, and without
    // touching a tick. It used to be a parameter of analyze(), so every
    // keystroke (debounced) started a background scan and every result
    // threw away whatever had been ticked or decided. Survives
    // re-analyses: it belongs to the page, not to a scan.
    Q_INVOKABLE void search(const QString &query);

    // planIndex is the row's planIndex role, not its row.
    // Ticked, the row's change is staged; refused, the row stays unticked
    // and errorMessage says why.
    Q_INVOKABLE void setIncluded(int planIndex, bool included);
    // Every ready track the search shows, never a decision. Ticking all
    // passes by the tracks a save left alone because the stick had changed
    // (#425: each is looked at and ticked on its own) and those whose cues
    // are being moved.
    Q_INVOKABLE void setAllIncluded(bool included);
    // A move of cues a few milliseconds off is staged for the row's track,
    // so it cannot be ticked. Changes with cueOffsetsChanged.
    Q_INVOKABLE bool cuesBeingMoved(int planIndex) const;

    // After a tick: the tracks whose sync onto Engine leaves cues off it,
    // because Engine's eight pads were full (SyncPlan::cuesLeftOut). The
    // page shows them once a visit, unless the notice is suppressed for
    // those tracks or for good. Each entry is {title, artist, count}.
    Q_INVOKABLE void suppressCuesLeftOutNotice(bool forTheseTracks, bool ever);
    // Test seam: forgets both suppressions, and that it was shown.
    Q_INVOKABLE void resetCuesLeftOutNotice();

    // Stages the one-row Engine write that tells the player the rekordbox
    // library beside it is the one it knows (MarkRekordboxImportedChange);
    // Save writes it. The same change Library Health stages.
    Q_INVOKABLE void markRekordboxImported();
    Q_INVOKABLE void unstageRekordboxImportMark();
    // Test seam: the state as if read from a stick.
    Q_INVOKABLE void setImportStateForTesting(bool playerWillOfferImport);
    // Test seam: the list as it is, plus `tracks` rows of tracks needing
    // only rekordbox's analysis ("Analysis Only 1", ... by "Seabass Test"),
    // `grids` of them a beat grid, `waveforms` a waveform and `completed`
    // completed.
    Q_INVOKABLE void setAnalysisOnlyForTesting(int tracks, int grids, int waveforms, int completed);
    // Test seam: as if the analysis' preview had failed for `tracks`
    // tracks, or as a whole.
    Q_INVOKABLE void setAnalysisUncheckedForTesting(int tracks, bool wholeCheckFailed);

    // Picks one side of conflicts()[conflictIndex] (the row's
    // conflictIndex role): it becomes an ordinary plan, appended and
    // staged right away -- the decision is the edit -- and the decision
    // leaves the list. useSourceA selects CrossSourceSyncConflict::
    // sourceA/cuesFromA when true, sourceB/cuesFromB when false.
    Q_INVOKABLE void resolveConflict(int conflictIndex, bool useSourceA);
    // #516: the decision's third way out (CrossSourceSyncConflict::
    // keepBothLabel), staged like a side picked: cuesKeepBoth written the
    // way keepBothDirection says.
    Q_INVOKABLE void keepBoth(int conflictIndex);
    Q_INVOKABLE void setPadCountsForTesting(int pairTracks, int loopsLeftOutTracks);

signals:
    void untickedTextChanged();
    void analysisChanged();
    void listChanged();
    void cuesLeftOutNoticed(const QVariantList &tracks);
    void importStateChanged();
    void syncedChanged();
    void cueOffsetsChanged();

protected:
    StagedPlanModel *stagedPlanModel() override { return &m_model; }
    // After an undo what a running analysis read is out of date: restart.
    int otherStagedCount() const override { return static_cast<int>(m_cueOffsetChangeIds.size()); }
    void reanalyzeAfterUndo() override { startAnalysis(m_rekordboxPath, m_enginePath, m_currentPlaylistName, true); }
    void startAnalysis(const QString &rekordboxPath, const QString &enginePath, const QString &playlistName,
                       bool restart);

private:
    void onAnalyzeFinished(SyncTaskResult &&result);
    void attachSession();
    // The tick (#548): stages the rows' changes, all of them or none. False
    // where it was refused, and says why. `answered`: a decision's plan.
    bool stageRows(const std::vector<int> &indices, bool answered = false);
    // The row's change, with rekordbox's analysis for the Engine row where
    // the row says so (Preferences, see SyncPlanChange::setAnalysisRider()).
    std::unique_ptr<PendingChange> syncChangeFor(int index, const SyncAnalysisStaging &staging, int itemCountHint);
    // The same for an analysis-only row (SyncPlanListModel::isAnalysisOnly):
    // a SyncAnalysisChange of its own, counted as one track of the save;
    // null, saying why, where there is nothing to copy.
    std::unique_ptr<PendingChange> analysisChangeFor(int index, const SyncAnalysisStaging &staging, int itemCountHint);
    // What a row said when it was ticked, which is what its change writes.
    struct TickedRow
    {
        domain::SyncPlan plan;
        SyncRowAnalysis analysis;
        std::string analysisDigest;
        bool analysisOnly = false;
        QString playlist;  // the one listed then; empty for all tracks
    };
    bool saysWhatWasTicked(int index, const TickedRow &ticked) const;
    // The list read again: ticks the rows that still say what they said when
    // they were ticked. A change whose row says something else is taken out,
    // and that is said; `alreadyUnticked` are counted with it.
    void markStagedRows(int alreadyUnticked = 0);
    void setUntickedText(const QString &text);
    // The list read again asks what was answered and is still to be saved:
    // the answer stays, where the cues it chose between are the same. Returns
    // how many are asked again.
    int keepAnswersGiven();
    // A decision's plan, appended and staged; the decision leaves the list
    // once it is staged (resolveConflict, keepBoth).
    void stageDecision(int conflictIndex, domain::SyncPlan plan);
    // A first stage after everything staged before has landed or gone
    // starts a new count for "N cues synced".
    void startNewSyncedCount();
    // Preferences' analysis switches (or Experimental) are not what the
    // last analysis previewed with, where that preview applies.
    bool analysisSwitchesMoved(const SyncAnalysisStaging &staging) const;
    static QString analysisSwitchesMovedMessage();
    // Preferences' options narrowed to the parts a row's preview showed.
    static application::AnalysisCopyOptions previewedParts(const SyncAnalysisStaging &staging,
                                                           const SyncRowAnalysis &parts);
    void noticeCuesLeftOut(const std::vector<int> &stagedIndices);
    static QString leftOutKeyFor(const domain::SyncPlan &plan);
    void onImportSessionChangeApplied(const QString &changeId);
    void onImportSessionChangesDiscarded();
    void rereadImportState();
    void onCueOffsetChangeApplied(const QString &changeId);
    void onSaveFinished(const QVariantMap &summary);
    // The tracks with a move of cues a few milliseconds off staged.
    QSet<QString> tracksBeingMoved() const;
    // Whether either track of the pair is one of them.
    static bool touches(const QSet<QString> &tracks, const domain::SyncMatch &pair);
    // A sync is staged whose pair shares a track with the finding's.
    bool syncStagedFor(const domain::CueOffsetFinding &finding);

    SyncPlanListModel m_model;
    CueOffsetListModel m_cueOffsets;
    // Row key (CueOffsetListModel::keyOf) -> the ids of its staged
    // changes, one a side it moves.
    std::map<QString, std::vector<QString>> m_cueOffsetChangeIds;
    // Row key -> what its staged changes move: "known", or the pick.
    std::map<QString, QString> m_cueOffsetStagedSides;
    QString m_rekordboxPath;
    QString m_enginePath;
    // The playlistName analyze() was last called with -- so the automatic
    // re-analyze after an undo stays scoped to whatever playlist was
    // selected, instead of silently reverting to "All tracks".
    QString m_currentPlaylistName;
    int m_rekordboxTrackCount = 0;
    int m_engineTrackCount = 0;
    int m_oneLibraryTrackCount = 0;
    QStringList m_playlistNames;
    QString m_playlistRefusal;
    QVariantMap m_playlistTrackCounts;
    // The tracks of the last cuesLeftOutNoticed(), for "not again for these".
    QStringList m_lastLeftOutKeys;
    bool m_leftOutNoticed = false;
    // By the key the row's change is staged under. One whose change is gone
    // stays until the next read.
    std::map<QString, TickedRow> m_ticked;
    // The tracks of those staged, for syncStagedFor(); empty: to be made.
    std::optional<QSet<QString>> m_tickedTracks;
    QString m_untickedText;
    // The decisions answered, by the key their change is staged under.
    std::map<QString, domain::SyncPlan> m_answers;
    // Gained cues per staged change id, moved into m_syncedCueCount when
    // the change lands.
    std::map<QString, int> m_gainedByChangeId;
    int m_syncedCueCount = 0;
    // The last analysis' preview: whether it applied, the switches it ran
    // with, and what it could not check (SyncTaskResult).
    bool m_analysisApplies = false;
    bool m_analysedGrids = false;
    bool m_analysedWaveforms = false;
    int m_analysisUnchecked = 0;
    int m_padPairTracks = 0;
    int m_loopsLeftOutTracks = 0;
    QStringList m_gridsLeftOut;
    QStringList m_gridsNotCompared;
    bool m_analysisCheckFailed = false;
    QString m_unreadCuesText;
    infrastructure::engine::RekordboxImportState m_importState;
    bool m_importMarkStaged = false;
    // The session the import connections in attachSession() are made on,
    // so a repeat attach to the same session does not double them. A
    // QPointer (#181): a session freed reads as null, so a new one put at
    // its address is not taken for it and is connected.
    QPointer<LibraryEditSession> m_importSession;
};

}  // namespace seabass::gui
