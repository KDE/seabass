// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QObject>
#include <QPointer>
#include <QQmlEngine>
#include <QString>
#include <QStringList>
#include <QTimer>
#include <QVariantMap>

#include <memory>
#include <optional>
#include <vector>

#include "gui/rekordbox_export_sync_list_model.hpp"
#include "gui/staged_cue_edit_controller.hpp"

namespace seabass::gui
{

class LibraryEditSession;
struct RekordboxExportSyncAnalysis;

// Sync after Rekordbox Export's page (docs/sync-after-rekordbox-export-
// plan.md, "The page" and "GUI"): a proposal first, then one save, as Sync
// Cue Points is.
//
// analyze() reads, on a worker and through LibraryCatalogCache at
// Detail::Full, both catalogs of one stick (Engine's cues at each file's
// own sample rate), what only the stick can say
// (readEngineUpdateStickFacts: the playlist trees, pdbImportKey, the
// baseline, export.pdb's sequence), and runs EngineUpdatePlanner. A
// baseline that is on the stick and cannot be read fails the analysis
// with the reason and an empty list: the plan falls back only for a stick
// that has none.
//
// Ticks are the model's (RekordboxExportSyncListModel: rows sharing a key
// together, dependsOn both ways), and a tick is the staging (#570): every
// choice first asks the session whether this page may edit the stick
// (refused, the rows stay as they are), then moves the rows, and the whole
// selection is staged anew once the event loop comes round, however many
// rows moved. stageSelected() does that at once. It stages the ticked rows
// as one batch in the plan's staging order, every change owned by
// "rekordbox-export-sync" (borrowed ones through OwnedChange), and
// RecordRekordboxBaselineChange last, built with domain::nextBaseline
// from what the page offered, what it stages and what was left out.
// Each batch replaces the one before: the record is computed from the
// whole selection, so it cannot be added to.
//
// After every save of the stick's session (an undo included) the page is
// analysed again, so it shows what is left. What a save did not reach
// (cancelled, failed) is still staged, and stays ticked.
class RekordboxExportSyncController : public StagedCueEditController
{
    Q_OBJECT
    QML_ELEMENT
    Q_PROPERTY(seabass::gui::RekordboxExportSyncListModel *rows READ rows CONSTANT)
    // Whether the stick has a record from an earlier save of this page,
    // and its export.pdb sequence; currentSequence is export.pdb's now.
    Q_PROPERTY(bool hasBaseline READ hasBaseline NOTIFY analysisChanged)
    Q_PROPERTY(qint64 baselineSequence READ baselineSequence NOTIFY analysisChanged)
    Q_PROPERTY(qint64 currentSequence READ currentSequence NOTIFY analysisChanged)
    // What the proposal was compared against, and with no earlier record
    // the first run's rule, in full sentences over the sections.
    Q_PROPERTY(QString introText READ introText NOTIFY analysisChanged)
    // Something to write or decide, and all of it cues.
    Q_PROPERTY(bool onlyCues READ onlyCues NOTIFY analysisChanged)
    // Cues differ and nothing in the library does, also where there is
    // nothing to write (cues Engine alone has, which stay) or something
    // else is open beside them: the page says so and links to Sync Cue
    // Points (#451).
    Q_PROPERTY(bool cuesDiffer READ cuesDiffer NOTIFY analysisChanged)
    // Whether the last analysis has landed (false before the first one,
    // and after one that failed).
    Q_PROPERTY(bool analyzed READ analyzed NOTIFY analysisChanged)
    // Rows per section name (RekordboxExportSyncListModel::sectionName),
    // every section present.
    Q_PROPERTY(QVariantMap sectionCounts READ sectionCounts NOTIFY listChanged)
    // Ticked rows per section name, for the section-wide checkboxes.
    Q_PROPERTY(QVariantMap sectionCheckedCounts READ sectionCheckedCounts NOTIFY listChanged)
    // Unticked rows per section name that a section-wide checkbox leaves
    // out (RekordboxExportSyncListModel::sectionLeftOutCounts).
    Q_PROPERTY(QVariantMap sectionLeftOutCounts READ sectionLeftOutCounts NOTIFY listChanged)
    // Rows per category for the overview bar
    // (RekordboxExportSyncListModel::categoryCounts).
    Q_PROPERTY(QVariantMap categoryCounts READ categoryCounts NOTIFY listChanged)
    // What the proposal does, counted plainly, and said per category in
    // the overview bar's legend (RekordboxExportSyncListModel::
    // summaryCounts, legendTexts).
    Q_PROPERTY(QVariantMap summaryCounts READ summaryCounts NOTIFY listChanged)
    Q_PROPERTY(QVariantMap legendTexts READ legendTexts NOTIFY listChanged)
    // Analysed, and nothing to write or decide
    // (domain::EngineUpdateProposal::empty).
    Q_PROPERTY(bool proposalEmpty READ proposalEmpty NOTIFY analysisChanged)
    // Analysed, nothing to write or decide, the stick has no record, and
    // no track entry was left out of export.pdb's read (#508):
    // rememberExport() is offered.
    Q_PROPERTY(bool canRememberExport READ canRememberExport NOTIFY analysisChanged)
    // Writable rows ticked.
    Q_PROPERTY(int checkedCount READ checkedCount NOTIFY listChanged)
    // Conflicts not answered yet.
    Q_PROPERTY(int conflictCount READ conflictCount NOTIFY listChanged)
    // Those of them keepEngineForTheRest() answers: not a refusal.
    Q_PROPERTY(int openAnswerCount READ openAnswerCount NOTIFY listChanged)
    // Tracks whose row puts Engine's cue back over a 0:00 cue on rekordbox
    // (CueEdit::startCueOverEngine, "Ignore cues at 0:00" on): the page's
    // inline note above the list counts them and links to Cues at 0:00.
    // Straight from the rows, so it moves with them (a rescan, a save).
    // 0 with the preference off. The count is what the plan does, not what
    // will be saved: an unticked row still counts, and a track that needs
    // a decision is left out.
    Q_PROPERTY(int startCueOverEngineCount READ startCueOverEngineCount NOTIFY listChanged)
    // The rows earlier saves left out and rekordbox has not changed since
    // (#570), and whether they are in the list again (showKeptOut()).
    Q_PROPERTY(int keptOutCount READ keptOutCount NOTIFY analysisChanged)
    Q_PROPERTY(bool keptOutShown READ keptOutShown NOTIFY analysisChanged)
    // The rows "All the safe ones" ticks, and what it leaves to a tick of its
    // own (RekordboxExportSyncListModel::safeCounts).
    Q_PROPERTY(QVariantMap safeCounts READ safeCounts NOTIFY listChanged)
    // Whether anything is chosen: a ticked row, one left out or offered
    // again, a question decided; or a first record for libraries that match.
    // False with none of these, where there is nothing to stage (#97).
    Q_PROPERTY(bool canStage READ canStage NOTIFY canStageChanged)
    // Once staged, with copying rekordbox's analysis switched off in
    // Preferences (application::SyncAnalysisPolicy, Experimental on): one
    // sentence on how many of the tracks still staged to be written to
    // Engine get no beat grid or waveform from rekordbox though rekordbox
    // analysed them, and where the switch is (#178). Read against the
    // switches as they are when asked (the page reads it again when they
    // change); a part switched on since is staged as the save starts. Empty
    // when copying was on, Experimental is off,
    // or no such track is staged. The save's summary says the same of
    // what landed, by the switches at the save.
    Q_PROPERTY(QString analysisOffNote READ analysisOffNote NOTIFY analysisOffNoteChanged)
    // #508: the track entries of a damaged export.pdb this analysis left
    // out, with what that means for the Sync and what to do. Empty when
    // every entry read.
    Q_PROPERTY(QString tracksLeftOutNote READ tracksLeftOutNote NOTIFY analysisChanged)

public:
    explicit RekordboxExportSyncController(QObject *parent = nullptr);
    ~RekordboxExportSyncController() override;

    RekordboxExportSyncListModel *rows() { return &m_model; }
    bool hasBaseline() const;
    qint64 baselineSequence() const;
    qint64 currentSequence() const;
    QString introText() const;
    bool onlyCues() const;
    bool cuesDiffer() const;
    bool analyzed() const { return m_analysis != nullptr; }
    QVariantMap sectionCounts() const { return m_model.sectionCounts(); }
    QVariantMap sectionCheckedCounts() const { return m_model.sectionCheckedCounts(); }
    QVariantMap sectionLeftOutCounts() const { return m_model.sectionLeftOutCounts(); }
    QVariantMap categoryCounts() const { return m_model.categoryCounts(); }
    QVariantMap summaryCounts() const { return m_model.summaryCounts(); }
    QVariantMap legendTexts() const { return RekordboxExportSyncListModel::legendTexts(m_model.summaryCounts()); }
    bool proposalEmpty() const;
    bool canRememberExport() const;
    int checkedCount() const { return m_model.checkedCount(); }
    int conflictCount() const { return m_model.unresolvedConflictCount(); }
    int openAnswerCount() const { return m_model.openAnswerCount(); }
    int startCueOverEngineCount() const { return m_model.startCueOverEngineCount(); }
    int keptOutCount() const;
    bool keptOutShown() const;
    QVariantMap safeCounts() const { return m_model.safeCounts(); }
    bool canStage() const;
    QString analysisOffNote() const;
    QString tracksLeftOutNote() const;

    // Read-only. The stick's DetectedStick.label, .rekordboxPath and
    // .enginePath; both catalogs are needed.
    Q_INVOKABLE void analyze(const QString &stickLabel, const QString &rekordboxPath, const QString &enginePath);

    // For tests of what a selection stages, and the rig: the list opens with
    // all the planner offers ticked, and nothing is staged before
    // stageSelected() is called.
    static void setStageByHandForTesting(bool byHand);

    // `row` is the model's row. See RekordboxExportSyncListModel.
    Q_INVOKABLE void setIncluded(int row, bool included);
    // `section` by name: "playlists", "tracksToAdd", ... (sectionCounts'
    // keys). Conflicts can only be unticked here (every answer taken back).
    Q_INVOKABLE void setSectionIncluded(const QString &section, bool included);
    // Every row that takes nothing out of Engine and answers no question
    // (RekordboxExportSyncListModel::includeSafe), and nothing at all.
    Q_INVOKABLE void includeSafe();
    Q_INVOKABLE void selectNone();
    // Leaves the row out until rekordbox changes it, or offers it again:
    // recorded by the save, as a tick is.
    Q_INVOKABLE void setKeptOut(int row, bool keptOut);
    // Lists what earlier saves left out with the rest, each marked so, and
    // keeps what is chosen already. Until the next save or analysis.
    Q_INVOKABLE void showKeptOut();
    // Answers the conflict at `row`: rekordbox's side or Engine's. Its
    // edits become ticked rows of their sections under the conflict's key.
    Q_INVOKABLE void resolveConflict(int row, bool rekordboxSide);
    Q_INVOKABLE void clearConflictResolution(int row);
    // Every conflict of the list, answered ones included, answered the one
    // way (refusals stay open), or every answer taken back.
    Q_INVOKABLE void resolveAllConflicts(bool rekordboxSide);
    // Engine's side for every conflict still open; the answers given stay.
    Q_INVOKABLE void keepEngineForTheRest();
    Q_INVOKABLE void clearAllConflictResolutions();

    // Stages the ticked rows, and the record of this save, replacing what
    // was staged before; the page's Save ("Sync Engine") writes them. The
    // page never has to: every choice does.
    Q_INVOKABLE void stageSelected();
    // Takes back what was staged. The ticks stay.
    Q_INVOKABLE void unstageAll();
    // The libraries match and the stick has no record yet
    // (canRememberExport): records this
    // rekordbox export as the starting point of the next comparison, and
    // saves it at once through the session's save (backed up first, Undo
    // Last Save takes it away again). Nothing for the user to stage
    // (#97). recordSaved() says what was recorded once it landed.
    Q_INVOKABLE void rememberExport();

    // What the staged write of one track's rating and comment says it
    // does, from its edits (one track, one direction). Onto rekordbox it
    // is a restore of Seabass's own write only when every edit is one
    // (EngineUpdateReason::ExportDropped); otherwise Engine's value goes
    // over rekordbox's, and is said to be Engine's. Public for tests.
    static QString describeMetadataWrite(const std::vector<domain::MetadataEdit> &edits, bool toEngine);
    // The units the change staged for these rows belongs to, which a
    // cancel does not split (PendingChange::unitKeys()): each row's key and
    // the keys it depends on, so a playlist's members land with its create
    // or rename and those of the folders above it, and a track's
    // memberships with its add; and a track's cue writes are one unit.
    // Public for tests.
    static QStringList unitKeysOf(const std::vector<RekordboxExportSyncListModel::Row> &rows,
                                  const std::vector<std::size_t> &rowIndexes);

signals:
    void analysisChanged();
    void listChanged();
    void canStageChanged();
    void analysisOffNoteChanged();
    // A save of this page that wrote only the record landed whole, in
    // the words the page's toast says it in. A save of the page's
    // changes is said from the session's summary as on every page.
    void recordSaved(const QString &text);

protected:
    StagedPlanModel *stagedPlanModel() override { return &m_model; }
    void reanalyzeAfterUndo() override;
    void onStagedCleared() override;

private:
    // Whether the person may choose now, and says why not. Asked before a
    // row moves, so a refused tick springs back.
    bool mayChoose();
    // Stages the selection as it is then, soon and once.
    void stageSoon();
    void stageNow();
    void onAboutToSave();
    // What is chosen and still staged after a save.
    RekordboxExportSyncListModel::Choices stillStaged() const;
    void startAnalysis(bool restart);
    QString analysisKey() const;
    void onAnalyzeFinished(RekordboxExportSyncAnalysis &&result);
    void attachSession();
    void onSessionSaveFinished(const QVariantMap &summary);

    RekordboxExportSyncListModel m_model;
    QString m_stickLabel;
    QString m_rekordboxPath;
    QString m_enginePath;
    std::shared_ptr<const RekordboxExportSyncAnalysis> m_analysis;
    // Every change id the last stageSelected() put in the session, the
    // record's included.
    QStringList m_stagedIds;
    // For analysisOffNote: the tracks the last stageSelected() left without
    // rekordbox's analysis, each as the ids of the changes that write it,
    // and the parts that were off then. Cleared with what it staged.
    std::vector<QStringList> m_analysisLeftOut;
    bool m_analysisLeftOutGrids = false;
    bool m_analysisLeftOutWaveforms = false;
    QTimer m_stageSoon;
    // The session saveFinished and pendingChanged are connected on, so a
    // repeat attach does not connect them twice. A QPointer (#181): a
    // session freed reads as null, so a new one put at its address is not
    // taken for it and is connected.
    QPointer<LibraryEditSession> m_connectedSession;
    bool m_showKeptOut = false;
    // What was chosen before showKeptOut(), or is still staged after a save:
    // chosen again in the next list, where it is still about the same (#651).
    std::optional<RekordboxExportSyncListModel::Choices> m_choices;
    // What recordSaved() says once the save rememberExport() started lands.
    QString m_rememberedText;
};

}  // namespace seabass::gui
