// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QFutureWatcher>
#include <QObject>
#include <QQmlEngine>
#include <QVariantList>
#include <QVariantMap>

#include <functional>
#include <memory>

#include "application/ports/cancellation_token.hpp"
#include "gui/async_request.hpp"
#include "gui/edit/direct_write_hold.hpp"
#include "gui/edit/pulled_task_rerun.hpp"

namespace seabass::gui
{

class QtProgressReporter;

// Result of the background measurement, built entirely on a worker
// thread with no access to the controller.
struct StickPerformanceResult
{
    QVariantMap filesystemInfo;  // same keys as StickStatisticsController's filesystemInfo
    QVariantMap measurement;     // streamingBytesPerSecond, randomReadMedianMs, ... see the .cpp
    QVariantMap score;           // score, speedClass, setWaitText, sub-scores, verdicts
    QVariantList advisories;     // [{group, players, verdict, summary}]
    QVariantMap facts;           // clusterBytes, analysisFiles, analysisFolders, audioFiles, sampleKind
    QVariantMap trend;           // state, summary, earlierCount, bestEarlierScore; from the local history
    QString recordedAtUtc;       // the history line this run appended, if it appended one
    // Filled only when the measurement had to write its own files first
    // (measureWithScratchFiles): the write probe ran as part of it.
    QVariantMap writeMeasurement;
    QVariantMap writeEstimate;
    // The stick has nothing to read: no library, and no other file of any
    // size. Not an error; the page offers the throwaway-file measurement.
    bool needsScratchFiles = false;
    QString errorMessage;
    bool cancelled = false;
};

struct StickWriteResult
{
    QVariantMap measurement;  // streamingWriteBytesPerSecond, smallFileWritesPerSecond, ... see the .cpp
    QVariantMap estimate;     // cueSaveSeconds, exportTrackSeconds, exportHundredTracksSeconds, verdicts
    QString errorMessage;
    bool cancelled = false;
};

struct StickWearResult
{
    QVariantMap check;       // filesRead, bytesRead, medianBytesPerSecond, seconds, unreadable[], slow[{path, bytesPerSecond}]
    QVariantMap assessment;  // state, label, summary
    QVariantMap trend;       // the trend recomputed with this wear state; empty when the history is unavailable
    QString errorMessage;
    bool cancelled = false;
};

// USB Stick Performance: reads real files on the stick the way a player
// does and says what that means per player generation. Every measurement
// is appended to a small local history (StickPerformanceHistory, this
// computer only, never the stick) so the page can say whether the stick
// is getting slower; that is the one thing a single run cannot tell.
// measure() is
// read-only, like Library Statistics: no write lock, no backup, nothing
// written to the stick. It reads the library's own files when there is a
// library, any other files on the stick otherwise, and reports
// needsScratchFiles when there is nothing at all; then
// measureWithScratchFiles() writes the write test's throwaway files,
// reads them back, and removes them, which is the only way to measure a
// blank stick. Nothing is persisted; the result goes into
// the local history file (the trend, and Full Stick Backup's time
// estimate).
class StickPerformanceController : public QObject
{
    Q_OBJECT
    QML_ELEMENT
    Q_PROPERTY(bool busy READ busy NOTIFY busyChanged)
    Q_PROPERTY(QString errorMessage READ errorMessage NOTIFY errorMessageChanged)
    Q_PROPERTY(QVariantMap filesystemInfo READ filesystemInfo NOTIFY resultsChanged)
    Q_PROPERTY(QVariantMap measurement READ measurement NOTIFY resultsChanged)
    Q_PROPERTY(QVariantMap score READ score NOTIFY resultsChanged)
    Q_PROPERTY(QVariantList advisories READ advisories NOTIFY resultsChanged)
    Q_PROPERTY(QVariantMap facts READ facts NOTIFY resultsChanged)
    Q_PROPERTY(QString measuredAt READ measuredAt NOTIFY resultsChanged)
    Q_PROPERTY(bool needsScratchFiles READ needsScratchFiles NOTIFY resultsChanged)
    Q_PROPERTY(QVariantMap trend READ trend NOTIFY resultsChanged)
    // The graph of the stick's speeds over time (#352), from the two local
    // histories: {lines: [{port, write, points: [{atUtc, mbps}]}], ports,
    // portChoiceAvailable, scope ("this"/"port"/"all"), scopePort,
    // usualWriteMbps and bandBelowMbps (-1 when none), slowSinceUtc, sentence,
    // enoughForTrend}. Empty until showSpeeds() has answered.
    Q_PROPERTY(QVariantMap speedSeries READ speedSeries NOTIFY speedSeriesChanged)
    // The measurement's one bar (#58), the throwaway-file one included:
    // the total is counted before the first read and announced once,
    // the count only goes up, and measureLabel names the step under way
    // ("Finding analysis files", "Reading audio files at random places").
    // measureTotal stays 0 only for the moment the plan is being counted,
    // or when a catalog could not be counted at all.
    Q_PROPERTY(int measureCurrent READ measureCurrent NOTIFY measureProgressChanged)
    Q_PROPERTY(int measureTotal READ measureTotal NOTIFY measureProgressChanged)
    Q_PROPERTY(QString measureLabel READ measureLabel NOTIFY measureProgressChanged)
    Q_PROPERTY(bool writeBusy READ writeBusy NOTIFY writeBusyChanged)
    Q_PROPERTY(QString writeErrorMessage READ writeErrorMessage NOTIFY writeErrorMessageChanged)
    Q_PROPERTY(QVariantMap writeMeasurement READ writeMeasurement NOTIFY writeResultsChanged)
    Q_PROPERTY(QVariantMap writeEstimate READ writeEstimate NOTIFY writeResultsChanged)
    Q_PROPERTY(bool wearBusy READ wearBusy NOTIFY wearBusyChanged)
    // Any of the three: the page disables every other start button
    // while one runs, and each running one turns into its own Cancel.
    Q_PROPERTY(bool anyBusy READ anyBusy NOTIFY anyBusyChanged)
    Q_PROPERTY(QString wearErrorMessage READ wearErrorMessage NOTIFY wearErrorMessageChanged)
    Q_PROPERTY(qlonglong wearBytesDone READ wearBytesDone NOTIFY wearProgressChanged)
    Q_PROPERTY(qlonglong wearBytesTotal READ wearBytesTotal NOTIFY wearProgressChanged)
    Q_PROPERTY(qlonglong wearFilesDone READ wearFilesDone NOTIFY wearProgressChanged)
    Q_PROPERTY(qlonglong wearFilesTotal READ wearFilesTotal NOTIFY wearProgressChanged)
    Q_PROPERTY(QVariantMap wearCheck READ wearCheck NOTIFY wearResultsChanged)
    Q_PROPERTY(QVariantMap wearAssessment READ wearAssessment NOTIFY wearResultsChanged)

public:
    explicit StickPerformanceController(QObject *parent = nullptr);
    // Cancels whatever runs. The read measurement is let go of (see
    // docs/async-requests.md); the rest is waited for: the wear task posts
    // progress to this object from its thread, and the scratch-file
    // measurement and the write test write to the stick.
    ~StickPerformanceController() override;
    // Tests: what the write test runs in place of the write probe, on its
    // thread. Unset, the probe.
    using WriteTask = std::function<StickWriteResult(const std::string &stickRoot, application::CancellationToken cancel)>;
    static void setWriteTaskForTesting(WriteTask task);
    PulledTaskRerun &writeRerunForTesting() { return m_writeRerun; }

    bool busy() const { return m_busy || m_measure.busy(); }
    QString errorMessage() const { return m_errorMessage; }
    QVariantMap filesystemInfo() const { return m_filesystemInfo; }
    QVariantMap measurement() const { return m_measurement; }
    QVariantMap score() const { return m_score; }
    QVariantList advisories() const { return m_advisories; }
    QVariantMap facts() const { return m_facts; }
    QString measuredAt() const { return m_measuredAt; }
    bool needsScratchFiles() const { return m_needsScratchFiles; }
    QVariantMap trend() const { return m_trend; }
    QVariantMap speedSeries() const { return m_speedSeries; }
    // Asks for the graph of the stick last measured: scope "this" (the port it is in),
    // "port" (the one named) or "all". Read off the GUI thread; the newest ask wins.
    Q_INVOKABLE void showSpeeds(const QString &scope, const QString &port = QString());
    // Tests: a measurement's result applied as the page would.
    void applyResultForTesting(StickPerformanceResult &&result) { applyResult(std::move(result)); }
    // Tests: the stick a measurement would have read (filesystemInfo's keys).
    void setMeasuredStickForTesting(const QVariantMap &filesystemInfo)
    {
        m_filesystemInfo = filesystemInfo;
        m_usbSpeedMbps = filesystemInfo.value(QStringLiteral("usbSpeedMbps")).toDouble();
        m_usbPort = filesystemInfo.value(QStringLiteral("usbPort")).toString();
    }
    int measureCurrent() const { return m_measureCurrent; }
    int measureTotal() const { return m_measureTotal; }
    QString measureLabel() const { return m_measureLabel; }
    bool writeBusy() const { return m_writeBusy; }
    QString writeErrorMessage() const { return m_writeErrorMessage; }
    QVariantMap writeMeasurement() const { return m_writeMeasurement; }
    QVariantMap writeEstimate() const { return m_writeEstimate; }
    bool wearBusy() const { return m_wearBusy; }
    bool anyBusy() const { return busy() || m_writeBusy || m_wearBusy; }
    QString wearErrorMessage() const { return m_wearErrorMessage; }
    qlonglong wearBytesDone() const { return m_wearBytesDone; }
    qlonglong wearBytesTotal() const { return m_wearBytesTotal; }
    qlonglong wearFilesDone() const { return m_wearFilesDone; }
    qlonglong wearFilesTotal() const { return m_wearFilesTotal; }
    QVariantMap wearCheck() const { return m_wearCheck; }
    QVariantMap wearAssessment() const { return m_wearAssessment; }

    // Reads every file on the stick once (see StickSurfaceCheck) and
    // judges wear from what failed or read abnormally slowly. Read-only;
    // minutes on a big stick, hence its own progress and cancel.
    Q_INVOKABLE void checkWear(const QString &stickLabel, const QString &rekordboxPath, const QString &enginePath,
                               const QString &mountPoint);
    Q_INVOKABLE void cancelWearCheck();
    // Called from the wear task's worker thread through a queued call.
    Q_INVOKABLE void applyWearProgress(qlonglong bytesDone, qlonglong bytesTotal, qlonglong filesDone, qlonglong filesTotal);

    // rekordboxPath/enginePath: empty for a catalog not present on this
    // stick, same convention as every other controller in this app.
    // mountPoint: the stick root; may be empty when a catalog path is
    // given, in which case the root is the catalog's parent.
    // alwaysRecord: the button's measurement is always recorded in the
    // history; the page's opening measurement passes false and is recorded
    // only when the stick has no line from the last day, so twenty casual
    // page opens cannot evict the long-term baseline the trend keeps.
    Q_INVOKABLE void measure(const QString &stickLabel, const QString &rekordboxPath, const QString &enginePath,
                             const QString &mountPoint, bool alwaysRecord = true);
    // For a stick with nothing to read: runs the write test, keeps its
    // files long enough to read them back, removes them. Both the read
    // and the write results come out of it. Same refusals and the same
    // hold as measureWrites().
    Q_INVOKABLE void measureWithScratchFiles(const QString &stickLabel, const QString &mountPoint);
    Q_INVOKABLE void cancel();

    // The optional write test (see StickWriteProbe): throwaway files in a
    // hidden folder under the stick root, removed afterwards. Refused
    // while rekordbox or Engine DJ is running, the same guard every write
    // path in this app applies, and never on a browsed backup. Holds the
    // stick exclusive while it runs (DirectWriteHold, #231), and is
    // refused while another task has it: in the window's dialog
    // (directWriteRefused) for one of this process, with lockRefused() for
    // another Seabass.
    Q_INVOKABLE void measureWrites(const QString &rekordboxPath, const QString &enginePath, const QString &mountPoint);
    // Stops after the current file; the scratch folder is removed either way.
    Q_INVOKABLE void cancelWrites();
    // Runs the write test lockRefused() was about, after "Remove Lock".
    Q_INVOKABLE void retryLockedAction() { m_stickHold.retryLockedAction(); }

signals:
    void lockRefused(const QVariantMap &holder, const QString &libraryId);
    void busyChanged();
    void errorMessageChanged();
    void resultsChanged();
    void speedSeriesChanged();
    void cancelled();
    void writeBusyChanged();
    void writeErrorMessageChanged();
    void writeResultsChanged();
    void wearBusyChanged();
    void wearErrorMessageChanged();
    void wearProgressChanged();
    void wearResultsChanged();
    void anyBusyChanged();
    void measureProgressChanged();

private:
    void onFinished();
    void onWriteFinished();
    void onWearFinished();
    void setWearBusy(bool busy);
    void setWearErrorMessage(const QString &message);
    void startMeasure(const QString &stickLabel, const QString &rekordboxPath, const QString &enginePath,
                      const QString &mountPoint, bool useScratchFiles, bool alwaysRecord);
    // Refuses a browsed backup (a folder on this computer), like every
    // other write path; empty when the root is fine.
    static QString refuseBrowsedBackup(const std::string &stickRoot, const QString &stickLabel);
    // Takes the stick exclusive for a write test. False when refused;
    // `problem` is then what the page itself has to say, "" when a dialog
    // says it.
    bool holdStick(const std::string &stickRoot, const QString &stickLabel, std::function<void()> retry,
                   QString *problem);
    void setBusy(bool busy);
    void applyResult(StickPerformanceResult &&result);
    void setErrorMessage(const QString &message);
    void setWriteBusy(bool busy);
    void setWriteErrorMessage(const QString &message);
    // A reporter for the measurement about to start, speaking only while
    // `speaks` says it is still the one the page shows.
    std::shared_ptr<QtProgressReporter> makeMeasureReporter(std::function<bool()> speaks);
    void setMeasureProgress(int current, int total, const QString &label);

    // The stick, while either write test runs.
    DirectWriteHold m_stickHold;
    // The write test stopped by a pulled stick runs again once that stick
    // is back (#232). It writes only its own scratch files, so it is never
    // past a point of no return.
    PulledTaskRerun m_writeRerun;
    QString m_writeRekordboxPath;
    QString m_writeEnginePath;
    QString m_writeMountPoint;
    // The root the last read measurement read, and the strong id there.
    std::string m_readRoot;
    QString m_strongIdAtRead;

    QFutureWatcher<StickPerformanceResult> m_watcher;
    application::CancellationToken m_cancel;  // fresh per measure()
    QFutureWatcher<StickWriteResult> m_writeWatcher;
    application::CancellationToken m_writeCancel;  // fresh per measureWrites()
    QFutureWatcher<StickWearResult> m_wearWatcher;
    application::CancellationToken m_wearCancel;  // fresh per checkWear()

    // The scratch-file measurement's own busy; the read one's is m_measure.
    bool m_busy = false;
    AsyncRequest<StickPerformanceResult> m_measure{this, [this]() {
                                                       emit busyChanged();
                                                       emit anyBusyChanged();
                                                   }};
    QString m_errorMessage;
    QVariantMap m_filesystemInfo;
    QVariantMap m_measurement;
    QVariantMap m_score;
    QVariantList m_advisories;
    QVariantMap m_facts;
    QString m_measuredAt;
    bool m_needsScratchFiles = false;
    QVariantMap m_trend;
    QVariantMap m_speedSeries;
    QFutureWatcher<QVariantMap> m_speedWatcher;
    std::uint64_t m_speedAsked = 0;
    QString m_lastRecordedAtUtc;  // the history line the last measurement appended, for the wear check to stamp
    double m_usbSpeedMbps = 0.0;
    QString m_usbPort;
    int m_measureCurrent = 0;
    int m_measureTotal = 0;
    QString m_measureLabel;
    // Which throwaway-file measurement the bar belongs to; the read one
    // has its voice from m_measure.
    std::uint64_t m_scratchRun = 0;

    bool m_writeBusy = false;
    QString m_writeErrorMessage;
    QVariantMap m_writeMeasurement;
    QVariantMap m_writeEstimate;

    bool m_wearBusy = false;
    QString m_wearErrorMessage;
    qlonglong m_wearBytesDone = 0;
    qlonglong m_wearBytesTotal = 0;
    qlonglong m_wearFilesDone = 0;
    qlonglong m_wearFilesTotal = 0;
    QVariantMap m_wearCheck;
    QVariantMap m_wearAssessment;
};

}  // namespace seabass::gui
