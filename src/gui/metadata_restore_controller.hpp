// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QAbstractListModel>
#include <QFutureWatcher>
#include <QObject>
#include <QPointer>
#include <QSet>
#include <QQmlEngine>
#include <QVariantList>
#include <QVariantMap>

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "application/ports/cancellation_token.hpp"
#include "domain/metadata_restore.hpp"
#include "infrastructure/local/metadata_store.hpp"
#include "gui/async_request.hpp"
#include "gui/metadata_restore_proposal_model.hpp"
#include "gui/qt_progress_reporter.hpp"

namespace seabass::gui
{

class LibraryEditSession;
class PendingChange;

// What choosing beat grids and waveforms finds: every matched track whose
// backed-up analysis the stick has not, offered or refused.
struct MetadataRestoreAnalysisResult
{
    std::vector<domain::MetadataRestoreProposal> proposals;
    // The sticks with a beat grid in the backup, to pick one of.
    std::vector<infrastructure::local::MetadataStore::AnalysisStick> sticks;
    // As MetadataRestoreTaskResult has it, of the comparison's own read.
    QStringList catalogsUnreadable;
    // The stick's tracks it was compared with, and from which backup: for
    // measuring a grid again (MetadataRestoreGridMeasure).
    std::shared_ptr<const std::vector<domain::Track>> stickTracks;
    infrastructure::local::MetadataStore::AnalysisFrom from;
    QString errorMessage;
    bool cancelled = false;
    // Cancelled because a save waited for the stick (not the page's own
    // cancel): the page says so.
    bool stoppedForSave = false;
};

// What the page says when a save stopped the comparison.
inline constexpr const char *ComparingStoppedForSave =
    "Comparing stopped because a save needed the stick. Tick it again to compare.";

// A grid measured again under the cue points the save leaves (#453): the
// rows whose pads were answered since the comparison, which leaves the
// cues where the answer puts them (MetadataRestoreProposal::cuesGoTo()
// gives no row while a pad is in question).
struct MetadataRestoreGridMeasure
{
    struct Row
    {
        std::string storedId;
        std::string filePath;
        // The answer it was measured with.
        domain::MetadataRestoreProposal::PadAnswer answer = domain::MetadataRestoreProposal::PadAnswer::Open;
        domain::RestoreAnalysisOffer::OverCues withCues = domain::RestoreAnalysisOffer::OverCues::GoesIn;
        int cuesOffBeatWithCues = 0;
    };
    // The list of offers it was measured for (applyAnalysisResult()).
    std::uint64_t offers = 0;
    std::vector<Row> rows;
};
// The measure, on the thread pool: what a test puts in its place.
using MetadataRestoreGridMeasurer = std::function<MetadataRestoreGridMeasure(
    std::vector<domain::MetadataRestoreProposal> proposals, application::CancellationToken cancel)>;

struct MetadataRestoreTaskResult
{
    std::vector<domain::MetadataRestoreProposal> proposals;
    // Every library id the store recorded under each stick label, over
    // all its rows (see domain::resolveRestoreSources).
    domain::RecordedIdsByLabel recordedIdsByLabel;
    // The catalog path the scan read, which staging and waveform reads
    // derive every format's own path from.
    QString libraryPath;
    int stickTrackCount = 0;
    int storedTrackCount = 0;
    int conflictCount = 0;  // tracks whose cues differ, whichever side the merge rule then chose
    // Catalogs on the stick whose database is present but could not be
    // read, by format key ("onelibrary", ...). Their rows are missing
    // from the proposals, and the page names them rather than looking
    // complete (#158).
    QStringList catalogsUnreadable;
    QString errorMessage;
    bool cancelled = false;
};

// Puts the local metadata store's cues back on a stick that has lost
// them. See docs/metadata-backup-plan.md.
//
// The counterpart to MetadataBackupController, and deliberately not the
// same page: reading a stick into the store risks nothing and needs no
// confirmation, while writing to the stick is a save like every other
// one in Seabass. So nothing here writes directly. Each accepted
// proposal is staged into the library's LibraryEditSession as a
// RestoreMetadataChange, the page's Save writes them through
// runSaveLoop, and that backs up before it touches a file.
class MetadataRestoreController : public QObject
{
    Q_OBJECT
    QML_ELEMENT
    Q_PROPERTY(bool busy READ busy NOTIFY busyChanged)
    Q_PROPERTY(bool writing READ writing NOTIFY writingChanged)
    Q_PROPERTY(int progressCurrent READ progressCurrent NOTIFY progressChanged)
    Q_PROPERTY(int progressTotal READ progressTotal NOTIFY progressChanged)
    Q_PROPERTY(QString currentPhase READ currentPhase NOTIFY currentPhaseChanged)
    Q_PROPERTY(QString errorMessage READ errorMessage NOTIFY errorMessageChanged)
    // Catalogs present on the stick but unreadable, by format key: the
    // rows only they listed are missing from the proposals, and the page
    // says which before the save rather than the log saying so after it.
    Q_PROPERTY(QStringList catalogsUnreadable READ catalogsUnreadable NOTIFY analysisChanged)
    // And those of them that failed only when the beat grids and waveforms were
    // compared, which reads the stick again (#661).
    Q_PROPERTY(QStringList analysisCatalogsUnreadable READ analysisCatalogsUnreadable NOTIFY analysisChanged)
    Q_PROPERTY(RestoreProposalListModel *proposals READ proposals CONSTANT)
    Q_PROPERTY(bool hasScanned READ hasScanned NOTIFY analysisChanged)
    Q_PROPERTY(int stickTrackCount READ stickTrackCount NOTIFY analysisChanged)
    Q_PROPERTY(int storedTrackCount READ storedTrackCount NOTIFY analysisChanged)
    Q_PROPERTY(int conflictCount READ conflictCount NOTIFY analysisChanged)
    Q_PROPERTY(int conflictsLeftAlone READ conflictsLeftAlone NOTIFY analysisChanged)
    // Tracks in scope whose cues wait for answerPads().
    Q_PROPERTY(int padQuestions READ padQuestions NOTIFY analysisChanged)
    Q_PROPERTY(int stagedCount READ stagedCount NOTIFY analysisChanged)
    // What a save will actually write: one change per catalog that
    // lists the file, so this is >= stagedCount whenever a stick
    // carries the same tracks in more than one catalog.
    Q_PROPERTY(int stagedChangeCount READ stagedChangeCount NOTIFY analysisChanged)
    // Proposals offering a comment that DeviceLibrary alone cannot
    // store. Not a failure and not hidden: the page says so before the
    // save rather than the log saying so after it.
    Q_PROPERTY(int commentsRekordboxCannotTake READ commentsRekordboxCannotTake NOTIFY analysisChanged)
    Q_PROPERTY(int proposalCount READ proposalCount NOTIFY analysisChanged)
    // ---- the scope: which stick's backup, which playlist ---------------
    // The same two narrowings the backup page offers, and they narrow the
    // restore itself, not only the list: Select All stages what is in
    // scope, and changing the scope unstages what falls outside it. So the
    // save writes exactly the in-scope tracks that are ticked, and every
    // count below is a count of that set.
    //
    // One entry per stick the proposals were backed up from:
    // {key, label, count, idNotRecorded}; label is the stick's name as
    // the store recorded it, possibly empty, and idNotRecorded marks rows
    // that share a label with several recorded sticks and belong to none
    // of them (domain::resolveRestoreSources). The page puts "every
    // stick" in front of it and words each entry itself.
    Q_PROPERTY(QVariantList sourceSticks READ sourceSticks NOTIFY analysisChanged)
    Q_PROPERTY(QString selectedSourceKey READ selectedSourceKey NOTIFY analysisChanged)
    Q_PROPERTY(QStringList playlistNames READ playlistNames NOTIFY analysisChanged)
    Q_PROPERTY(QVariantMap playlistTrackCounts READ playlistTrackCounts NOTIFY analysisChanged)
    Q_PROPERTY(QString selectedPlaylist READ selectedPlaylist NOTIFY analysisChanged)
    // Proposals from the picked stick, whichever playlist: the count
    // beside the playlist picker's "All tracks".
    Q_PROPERTY(int sourceProposalCount READ sourceProposalCount NOTIFY analysisChanged)
    // Proposals inside the scope, whatever the search is hiding.
    Q_PROPERTY(int scopedProposalCount READ scopedProposalCount NOTIFY analysisChanged)
    // Rows on the list: the scope, narrowed further by the search.
    Q_PROPERTY(int visibleProposalCount READ visibleProposalCount NOTIFY analysisChanged)
    Q_PROPERTY(bool allStaged READ allStaged NOTIFY analysisChanged)
    // ---- beat grids and waveforms (#149) -------------------------------
    // A choice beside cues, ratings and comments, off until it is made:
    // turned on, the stick is compared with the backup, the tracks that
    // lost theirs are ticked, and the ones that have another grid are
    // listed unticked. Turned off, they leave the save and the list.
    Q_PROPERTY(bool analysesChosen READ analysesChosen WRITE setAnalysesChosen NOTIFY analysisChanged)
    // Why the rest cannot be put back, a line a reason, its count first;
    // empty when there is none. And how many tracks that is.
    Q_PROPERTY(QStringList analysesRefused READ analysesRefused NOTIFY analysisChanged)
    // Whose they are: 0 this stick's and, where it has none, the newest of
    // any stick's; then one stick each, its and no other's, a lost one's
    // too. Choosing one compares again.
    Q_PROPERTY(QStringList analysisSticks READ analysisSticks NOTIFY analysisChanged)
    Q_PROPERTY(int analysisStickIndex READ analysisStickIndex WRITE setAnalysisStickIndex NOTIFY analysisChanged)
    Q_PROPERTY(int analysesRefusedCount READ analysesRefusedCount NOTIFY analysisChanged)
    // The merge rule as prose, from the domain function that implements
    // it, so this page's help and the backup page's say the same thing
    // because they are the same string.
    Q_PROPERTY(QString mergeRuleHelp READ mergeRuleHelp CONSTANT)

public:
    explicit MetadataRestoreController(QObject *parent = nullptr);
    ~MetadataRestoreController() override;

    bool busy() const { return m_scan.busy() || m_analyses.busy(); }
    bool writing() const;
    int progressCurrent() const { return m_progressCurrent; }
    int progressTotal() const { return m_progressTotal; }
    QString currentPhase() const { return m_currentPhase; }
    QString errorMessage() const { return m_errorMessage; }
    QStringList catalogsUnreadable() const { return m_catalogsUnreadable; }
    QStringList analysisCatalogsUnreadable() const { return m_analysisCatalogsUnreadable; }
    RestoreProposalListModel *proposals() { return &m_model; }
    bool hasScanned() const { return m_hasScanned; }
    int stickTrackCount() const { return m_stickTrackCount; }
    int storedTrackCount() const { return m_storedTrackCount; }
    int conflictCount() const { return m_conflictCount; }
    int conflictsLeftAlone() const { return m_conflictsLeftAlone; }
    int padQuestions() const { return m_padQuestions; }
    int stagedCount() const { return m_model.stagedCount(); }
    int stagedChangeCount() const { return m_model.stagedChangeCount(); }
    int commentsRekordboxCannotTake() const { return m_commentsRekordboxCannotTake; }
    int proposalCount() const { return static_cast<int>(m_model.proposals().size()); }
    QVariantList sourceSticks() const { return m_sourceSticks; }
    QString selectedSourceKey() const { return QString::fromStdString(m_model.scope().sourceKey); }
    QStringList playlistNames() const { return m_playlistNames; }
    QVariantMap playlistTrackCounts() const { return m_playlistTrackCounts; }
    QString selectedPlaylist() const { return QString::fromStdString(m_model.scope().playlist); }
    int scopedProposalCount() const { return m_model.scopedCount(); }
    int sourceProposalCount() const { return m_sourceProposalCount; }
    int visibleProposalCount() const { return m_model.rowCount(); }
    bool allStaged() const { return stagedCount() > 0 && stagedCount() == m_model.tickableInScope(); }
    QString mergeRuleHelp() const;
    bool analysesChosen() const { return m_analysesChosen || m_chooseAnalysesAfterScan; }
    void setAnalysesChosen(bool chosen);
    QStringList analysesRefused() const { return m_analysesRefused; }
    QStringList analysisSticks() const;
    int analysisStickIndex() const { return m_analysisStickIndex; }
    void setAnalysisStickIndex(int index);
    int analysesRefusedCount() const { return m_analysesRefusedCount; }

    // libraryPath is any catalog directory on the stick; every catalog
    // on it is read and folded into files first, so one proposal covers
    // a track however many formats list it.
    //
    // No policy argument: what a restore offers is decided per field by
    // the shared merge rule, the same one the backup direction uses.
    Q_INVOKABLE void scan(const QString &libraryPath);
    Q_INVOKABLE void cancelScan();
    // Every index a page passes is a ListView row, which is not a
    // proposal index whenever a search is narrowing the list. The
    // translation happens here, at the one boundary where QML and the
    // proposal list meet, rather than being something each call site has
    // to remember.
    // Ticking a row stages it, and that is the whole of the selection on
    // this page: no second selection, no per-row button doing the same
    // thing. The floating Save, labelled Restore, writes what is staged.
    Q_INVOKABLE void stage(int row);
    // Whose place the pads get that rekordbox and Engine have in different
    // ones, and ticks the row; the same answer again takes it back.
    Q_INVOKABLE void answerPads(int row, bool engine);
    // The row's "Restore the grid anyway" (#453): its backed-up grid goes
    // back although it would go over cue points set on today's grid, or
    // that could not be told. Never Select All.
    Q_INVOKABLE void restoreGridAnyway(int row, bool anyway);
    Q_INVOKABLE void unstage(int row);
    // The beat grid and waveforms of a row that has both halves to offer;
    // on a row with nothing else, its own tick is theirs.
    Q_INVOKABLE void stageAnalysis(int row);
    Q_INVOKABLE void unstageAnalysis(int row);
    Q_INVOKABLE void search(const QString &text);
    // Narrow the restore to one stick's backup (a key from sourceSticks,
    // empty for every stick) or one playlist (empty for every track).
    // Staged tracks the new scope leaves out are unstaged, and the page
    // is told how many: a tick that stays on a row you can no longer see
    // would be written by a save that claims to cover only what you
    // picked.
    Q_INVOKABLE void setSourceStick(const QString &key);
    Q_INVOKABLE void setPlaylist(const QString &name);
    // Every proposal in scope, not every visible one: the search narrows
    // what you are looking at within the scope, and must not silently
    // narrow what a button called "Select All" acts on, because the
    // difference is invisible the moment the search is cleared. The
    // stick and playlist pickers are the other way round on purpose:
    // they say what the restore is for, and they stay on screen.
    //
    // A track is left, and the page told how many, where something the stick
    // has now would be replaced (#463) or a cue list could not be read (#446),
    // nor with a library unread (#661).
    Q_INVOKABLE void stageAll();
    Q_INVOKABLE void unstageAll();
    // Where the waveform of the track on list row `row` can be read:
    // {format, libraryPath, sourceId} for PlaybackController::waveformFor,
    // or an empty map when no catalog on the stick has one to offer. A
    // metadata backup stores no waveforms, so the stick is the only
    // source there is. Called by a row when it is opened, never for the
    // whole list.
    Q_INVOKABLE QVariantMap waveformSourceAt(int row) const;

    // What a finished scan hands over, and the one way proposals reach
    // the page. Public so a test can fill the page without a stick.
    void applyScanResult(MetadataRestoreTaskResult result);
    // And what choosing beat grids and waveforms found.
    void applyAnalysisResult(MetadataRestoreAnalysisResult result);
    // A grid measured again after a pad answer is under way.
    bool measuringGridsAgain() const { return m_gridMeasure.busy(); }
    // What measures them in place of the stick and the backup.
    void setGridMeasurerForTesting(MetadataRestoreGridMeasurer measurer) { m_gridMeasurer = std::move(measurer); }
    // A change this page staged, by its id; null where it is not staged.
    std::shared_ptr<PendingChange> stagedChangeForTesting(const QString &id) const;

signals:
    void busyChanged();
    void writingChanged();
    void progressChanged();
    void currentPhaseChanged();
    void errorMessageChanged();
    void analysisChanged();
    void canUndoChanged();
    void actionFeedback(const QString &message, bool isError);
    // Something that happened to the person's selection, not the outcome of
    // an action they took: always read in a dialog, never a toast (#316).
    void actionNotice(const QString &message);

private:
    void onScanFinished(MetadataRestoreTaskResult &&result);
    void attachSession();
    // attachSession() when there is none yet; false, with the page told
    // why, when this stick's library cannot be identified.
    bool ensureSession();
    // What one proposal should have staged. Every tick goes through
    // stageAs(), as one batch, so a bulk tick cannot drift from one row's.
    struct Wanted
    {
        int index = -1;
        bool metadata = false;
        bool analysis = false;
    };
    void stageAs(const std::vector<Wanted> &wanted, int itemCountHint);
    // The changes for it, the analysis first: one for the analysis and one
    // per catalog that lists the file; none for one out of scope.
    std::vector<std::unique_ptr<PendingChange>> changesFor(const Wanted &wanted, int itemCountHint) const;
    void clearAnalysisOffers();
    void compareAnalyses();
    // MetadataStore::stickKeyOf() of the stick on the page.
    std::string thisStick() const;
    void setProgress(int current, int total);
    void setCurrentPhase(const QString &phase);
    void setErrorMessage(const QString &message);
    std::shared_ptr<QtProgressReporter> makeReporter(std::function<bool()> speaks);
    void applyScope(domain::MetadataRestoreScope scope);
    // The picker entries and every scoped count, from the proposals and
    // the scope as they are now.
    void refreshScope();
    // Unstages proposals by index as one batch: one session call, one
    // analysisChanged.
    void unstageIndices(const std::vector<int> &indices);
    // What a save's changeApplied burst landed, taken off the list once
    // the burst is over rather than per change (see attachSession).
    void takeAppliedChanges();

    // analysisChanged, or, while an AnalysisBatch is alive, one emission
    // when the outermost batch ends. Every property the page shows hangs
    // off that one signal, and each emission has QML re-read all of them
    // and rebuild both pickers' models, so a bulk operation that emits
    // per track is quadratic on the UI thread.
    void noteAnalysisChanged();
    class AnalysisBatch;
    int m_analysisBatchDepth = 0;
    bool m_analysisPending = false;
    QSet<QString> m_appliedChanges;
    bool m_takeAppliedQueued = false;
    bool m_readAgainWhenSaved = false;
    // Beat grids and waveforms chosen while the stick is read: compared once
    // the read is done, as that read starts a new list without them.
    bool m_chooseAnalysesAfterScan = false;

    RestoreProposalListModel m_model;
    QPointer<LibraryEditSession> m_session;

    QString m_libraryPath;
    bool m_hasScanned = false;
    int m_progressCurrent = 0;
    int m_progressTotal = 0;
    int m_stickTrackCount = 0;
    int m_storedTrackCount = 0;
    int m_conflictCount = 0;
    int m_conflictsLeftAlone = 0;
    int m_padQuestions = 0;
    int m_commentsRekordboxCannotTake = 0;
    QVariantList m_sourceSticks;
    int m_sourceProposalCount = 0;
    QStringList m_playlistNames;
    QVariantMap m_playlistTrackCounts;
    QString m_currentPhase;
    QString m_errorMessage;
    QStringList m_catalogsUnreadable;
    QStringList m_analysisCatalogsUnreadable;
    bool m_analysesChosen = false;
    // The last scan's, for the rows the analyses add to its list.
    domain::RecordedIdsByLabel m_recordedIdsByLabel;
    QStringList m_analysesRefused;
    int m_analysesRefusedCount = 0;
    std::vector<infrastructure::local::MetadataStore::AnalysisStick> m_analysisSticks;
    int m_analysisStickIndex = 0;
    // stickKeyOf() of the stick compared last.
    std::string m_thisStick;
    // Measuring a grid again after a pad answer (#453).
    void measureGridAgain(int index);
    void applyGridMeasure(MetadataRestoreGridMeasure &&result);
    // The row's staging, where a finding that changed asks another question.
    void askGridAgain(int index);
    void stageIndex(int index);
    std::shared_ptr<const std::vector<domain::Track>> m_analysisTracks;
    infrastructure::local::MetadataStore::AnalysisFrom m_analysisFrom;
    MetadataRestoreGridMeasurer m_gridMeasurer;
    // Bumped wherever the list of offers is replaced.
    std::uint64_t m_offers = 0;
    // Rows to measure again, by stored id and file, with what the pad
    // answer staged (staged again with the new finding where nothing
    // changed it since) and whether the grid was ticked before it.
    struct MeasureAgain
    {
        QStringList stagedByAnswer;
        bool analysisTicked = false;
    };
    std::map<std::pair<std::string, std::string>, MeasureAgain> m_measureAgain;

    // Last, so it is destroyed first. See docs/async-requests.md.
    AsyncRequest<MetadataRestoreAnalysisResult> m_analyses{this, [this]() { emit busyChanged(); }};
    AsyncRequest<MetadataRestoreTaskResult> m_scan{this, [this]() { emit busyChanged(); }};
    AsyncRequest<MetadataRestoreGridMeasure> m_gridMeasure{this, [this]() { emit analysisChanged(); }};
};

}  // namespace seabass::gui
