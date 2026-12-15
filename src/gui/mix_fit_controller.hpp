// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QFutureWatcher>
#include <QObject>
#include <QQmlEngine>
#include <QString>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

#include "application/ports/cancellation_token.hpp"
#include "domain/beat_grid.hpp"
#include "gui/analysis_resources.hpp"
#include "gui/async_request.hpp"
#include "gui/edit/direct_write_hold.hpp"
#include "musicanalyze/experimental/mix.hpp"

namespace seabass::infrastructure::local
{
class MixCache;
}

namespace seabass::gui
{

// Matching's listen pass (Experimental): decodes the tracks Matching
// could offer and takes each one's mix measures (kick lag, groove
// picture; musicanalyze/experimental/mix.hpp) on the grid its library gives it, so the
// panel can filter on kicks alike and order by groove fit
// (domain/mix_fit.hpp).
//
// A stick operation like a restore or a clone. It does not start while
// any write to a stick runs in this process (anyWriting), nor on a stick
// known to be another than the one scanned (both strong ids known and
// different; where either has none, the check gives way). For its whole
// run it holds the stick's direct-write hold (EditSessionRegistry), and
// with it the edit lock, which is advisory: a second Seabass or the
// command line's writers are refused it unless they force it, and only
// where both sides agree on the stick's id. Inside this process the hold
// keeps every other write of the stick out, and a Save (#170); a
// recording being kept from the stick goes on beside it
// (HoldKind::ExclusiveOfWrites). It reads audio and
// analysis files and writes one file, the stick's mix cache
// (infrastructure/local/mix_cache.hpp): at most once every SaveInterval
// and at its end, under a lock of this process for the file and the
// stick write lock for that write alone. A save that fails ends the pass
// and says so. A pulled stick ends it with no save after; what it could
// not read then is not counted against the files.
//
// busy stays true until the pass has returned (Cancel makes it stopping
// meanwhile); nothing is written after busy goes false. Run like the
// app's other writes, on the writes' pool: a controller that goes away
// cancels its pass and hands its hold to the pass, which ends on its own
// with no final save (gui/detached_write.hpp); the process waits for it
// at its end as for any write.
//
// The tracks are those of the last scan that are no streaming link and
// name a file. Nothing is read of the cache until the panel asks
// (activate()); every library change reads it again from the start, so
// what Matching sees is always what the cache holds for the files as they
// are. Grids are read in batches (GridBatch tracks at once), each batch's
// before its tracks are decoded; a grid that cannot be read at all (a
// library that will not open) ends the pass with a sentence.
//
// Owned by ScanController, which hands it each scan's tracks.
class MixFitController : public QObject
{
    Q_OBJECT
    QML_ELEMENT
    QML_UNCREATABLE("Owned by ScanController")
    Q_PROPERTY(bool busy READ busy NOTIFY busyChanged)
    // Cancel was asked; the tracks in hand are finishing.
    Q_PROPERTY(bool stopping READ stopping NOTIFY busyChanged)
    // The pass is reading a batch of beat grids, not decoding.
    Q_PROPERTY(bool readingGrids READ readingGrids NOTIFY progressChanged)
    // The stick's cache has been read: what was measured is counted.
    Q_PROPERTY(bool ready READ ready NOTIFY readyChanged)
    // Whether this library can be listened to at all, and why not.
    Q_PROPERTY(bool available READ available NOTIFY readyChanged)
    Q_PROPERTY(QString unavailableReason READ unavailableReason NOTIFY readyChanged)
    Q_PROPERTY(int progressDone READ progressDone NOTIFY progressChanged)
    Q_PROPERTY(int progressTotal READ progressTotal NOTIFY progressChanged)
    // The file name of the track listened to last; empty before the first.
    Q_PROPERTY(QString currentTrack READ currentTrack NOTIFY progressChanged)
    // Listened to (measured, or found too short and so on), not yet, and
    // the two kinds that cannot be: no beat grid, a file that could not
    // be read. Together they are every track.
    Q_PROPERTY(int measuredCount READ measuredCount NOTIFY countsChanged)
    Q_PROPERTY(int unmeasuredCount READ unmeasuredCount NOTIFY countsChanged)
    Q_PROPERTY(int noGridCount READ noGridCount NOTIFY countsChanged)
    Q_PROPERTY(int unreadableCount READ unreadableCount NOTIFY countsChanged)
    // About how long listening to the rest takes, in whole minutes, from
    // the count and the jobs (see ListenSecondsPerTrackAlone).
    Q_PROPERTY(int minutesToListen READ minutesToListen NOTIFY countsChanged)
    // Why the last pass ended early or did not start, in a sentence;
    // empty otherwise.
    Q_PROPERTY(QString problem READ problem NOTIFY problemChanged)
    // Goes up when measures arrive: the cache read, a pass ended. Not with
    // every track, so a list ordered by them does not move while a pass
    // runs.
    Q_PROPERTY(int measuresRevision READ measuresRevision NOTIFY measuresChanged)

public:
    struct Candidate
    {
        std::string filePath;
        std::string sourceId;
        // The ANLZ .DAT a rekordbox or OneLibrary row names.
        std::string analysisFile;
        // As the library says; 0 where it does not.
        double durationSeconds = 0.0;
    };
    struct Library
    {
        // "rekordbox", "onelibrary" or "engine", and the path scanned.
        std::string format;
        std::string libraryPath;
        std::string stickRoot;
        // The edit-lock id of the stick's library (EditSessionRegistry::
        // libraryIdForPath), and the stick's identity: a different stick
        // at the same mount is another stick.
        QString libraryId;
        QString stickIdentity;
        // The strong id of the stick when it was scanned
        // (EditSessionRegistry::strongStickIdentityAt, asked by
        // setLibrary() where the scan gave none; empty where it had none):
        // a pass refuses to start on a stick known to be another, mounted
        // there since, whose tracks the scan's ids and grids would not be.
        QString scannedStrongId;
        // A stick backup being browsed: its audio is not there to listen
        // to, and nothing is written into it.
        bool browsedBackup = false;
    };
    // Grids by file path; a track without one is left out, one whose grid
    // could not be read is there with no beats. Throws when the library
    // cannot be read at all.
    using Grids = std::map<std::string, std::vector<domain::Beat>>;
    using GridReader =
        std::function<Grids(const Library &, const std::vector<Candidate> &, const application::CancellationToken &)>;
    // The measures of a file on a grid, nullopt where it cannot be decoded
    // now (gui/mix_fit_listen.hpp).
    using Listener = std::function<std::optional<musicanalyze::experimental::MixMeasures>(
        const Candidate &, const std::vector<domain::Beat> &, const application::CancellationToken &)>;
    enum class SaveOutcome { Saved, Failed, StickBusy };
    using Saver = std::function<SaveOutcome(infrastructure::local::MixCache &, const std::string &stickRoot)>;

    // At most one save a minute while a pass runs, and one at its end.
    static constexpr std::chrono::milliseconds SaveInterval{60000};
    // Tracks whose grids are read and held at once.
    static constexpr std::size_t GridBatch = 200;
    // Measured on 20 tracks of 4.7 minutes on average, on an 8-thread
    // desktop of 2024: 52 s with one job, 21 s with four, 18.7 s with
    // eight. More than about three help little, and each holds a track's
    // memory, so a pass runs ListenJobsAtMost at most; the time is told
    // from 2.6 s a track alone and half a job more for each further job
    // (2.5 times as fast with four, as measured).
    static constexpr double ListenSecondsPerTrackAlone = 2.6;
    static constexpr int ListenJobsAtMost = 3;

    explicit MixFitController(QObject *parent = nullptr);
    // Cancels a running pass and hands its hold to it; never waits.
    ~MixFitController() override;

    // The tracks of a new scan. A pass of another stick is cancelled and
    // its answers dropped; what is known of the files is read again.
    void setLibrary(Library library, std::vector<Candidate> candidates);
    // The panel is shown: the stick's cache is read from here on.
    Q_INVOKABLE void activate();

    // The measures of a file, or null.
    const musicanalyze::experimental::MixMeasures *measuresFor(const std::string &filePath) const;

    bool busy() const { return m_running; }
    bool stopping() const { return m_stopping; }
    bool readingGrids() const { return m_readingGrids; }
    bool ready() const { return m_ready; }
    bool available() const { return unavailableReason().isEmpty(); }
    QString unavailableReason() const;
    int progressDone() const { return m_progressDone; }
    int progressTotal() const { return m_progressTotal; }
    QString currentTrack() const { return m_currentTrack; }
    int measuredCount() const { return m_measuredCount; }
    int unmeasuredCount() const { return m_unmeasuredCount; }
    int noGridCount() const { return m_noGridCount; }
    int unreadableCount() const { return m_unreadableCount; }
    int minutesToListen() const;
    QString problem() const { return m_problem; }
    int measuresRevision() const { return m_measuresRevision; }

    // Starts a pass over the tracks not listened to yet. Refused while one
    // runs, before the cache has been read, where the library is not
    // available, and while another write holds the stick (said in
    // `problem`).
    Q_INVOKABLE void listen();
    Q_INVOKABLE void cancel();

    // Every grid of `candidates` from the library: rekordbox's and
    // OneLibrary's from each track's .DAT, Engine's from its database
    // opened once. Throws std::runtime_error where the library cannot be
    // read at all.
    static Grids libraryGrids(const Library &library, const std::vector<Candidate> &candidates,
                              const application::CancellationToken &cancel);

    // For tests: the grids, the audio and the saves from somewhere else,
    // how many files at once, and how often a pass saves.
    void setSourcesForTesting(GridReader grids, Listener listener, int jobs);
    // The jobs a pass runs (ListenJobsAtMost at most, unless a test set
    // its own).
    int jobs() const { return m_jobs; }
    // The jobs a pass runs on a computer of these cores and `threads`
    // threads: the analysis's count (analysisJobsFor), ListenJobsAtMost at
    // most.
    static int listenJobsFor(CpuCores cores, int threads);
    void setSaverForTesting(Saver saver);
    void setSaveIntervalForTesting(std::chrono::milliseconds interval);
    // Tests: stands in for the hold's acquire() when set. Stages the
    // refusal the race between listen()'s anyWriting() check and the
    // acquire would produce: another stick operation taking the library's
    // hold in between, refused HeldInProcess.
    void setHoldAcquireForTesting(std::function<std::optional<DirectWriteHold::Refusal>()> acquire);

    // What a pass is told, and shares with this controller, from another
    // thread.
    struct Shared
    {
        application::CancellationToken cancel;
        std::atomic<bool> stickGone{false};
        // The controller went away: no final save.
        std::atomic<bool> abandoned{false};
    };
    enum class Landing { Measured, NoGrid, Unreadable };
    struct Ended
    {
        enum class How { Done, Cancelled, SaveFailed, NotKept, GridsUnreadable, Failed };
        How how = How::Done;
        std::string why;
    };

signals:
    void busyChanged();
    void readyChanged();
    void progressChanged();
    void countsChanged();
    void problemChanged();
    void measuresChanged();

private:
    struct Loaded
    {
        std::unordered_map<std::string, musicanalyze::experimental::MixMeasures> measures;
    };

    void reload(bool keepUntilRead = false);
    void recount();
    void landed(std::uint64_t generation, const std::string &filePath, Landing landing,
                const std::optional<musicanalyze::experimental::MixMeasures> &measures);
    void started(std::uint64_t generation, const std::string &filePath);
    void phase(std::uint64_t generation, bool readingGrids);
    void passEnded();
    void setProblem(const QString &problem);
    void onStickGone(const QString &mountPoint);
    void bumpMeasures();
    void identify(Library &library) const;

    Library m_library;
    std::vector<Candidate> m_candidates;
    std::unordered_map<std::string, musicanalyze::experimental::MixMeasures> m_measures;
    std::set<std::string> m_noGrid;
    std::set<std::string> m_unreadable;
    bool m_active = false;
    bool m_ready = false;
    int m_progressDone = 0;
    int m_progressTotal = 0;
    QString m_currentTrack;
    int m_measuredCount = 0;
    int m_unmeasuredCount = 0;
    int m_noGridCount = 0;
    int m_unreadableCount = 0;
    int m_measuresRevision = 0;
    QString m_problem;
    GridReader m_grids;
    Listener m_listener;
    Saver m_saver;
    std::chrono::milliseconds m_saveInterval = SaveInterval;
    int m_jobs = 0;
    AsyncRequest<Loaded> m_load;
    // The running pass: its future, its shared state, its hold, and the
    // number of the library it was started for. Answers of another
    // number are an older library's and dropped.
    QFutureWatcher<Ended> m_passWatcher;
    std::shared_ptr<Shared> m_shared;
    DirectWriteHold m_hold;
    std::function<std::optional<DirectWriteHold::Refusal>()> m_holdAcquireForTesting;
    std::uint64_t m_generation = 0;
    std::uint64_t m_passGeneration = 0;
    bool m_running = false;
    bool m_stopping = false;
    // The running pass's key in ListenPasses, 0 where none runs.
    int m_passKey = 0;
    bool m_readingGrids = false;
};

}  // namespace seabass::gui
