// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QAbstractListModel>
#include <QHash>
#include <QObject>
#include <QPointer>
#include <QQmlEngine>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QVariantMap>

#include <map>
#include <memory>
#include <vector>

#include "application/ports/progress_reporter.hpp"
#include "domain/cue_beat_alignment.hpp"
#include "domain/track.hpp"
#include "gui/async_request.hpp"
#include "gui/edit/changed_since_chosen.hpp"

namespace seabass::gui
{

class LibraryEditSession;
class QtProgressReporter;

// One track with a cue point off its beat, as the scan measured it: the
// library's row with its cues as read, the cues on the timeline of that
// library's own grid, and every one of them measured against it
// (domain::measureCuesAgainstBeats). What is listed of it depends on the
// tolerance, which is applied afterwards.
struct MeasuredTrack
{
    QString key;   // format + row id (junkKeyFor)
    QString path;  // the catalog folder the row is written under
    domain::Track track;
    // What the reader added to the row's cues to put them on rekordbox's
    // timeline (an Engine row of an MP3); the grid is on the library's
    // own, so the cues were measured with this taken off.
    double gridShiftMs = 0.0;
    domain::CueBeatAlignment alignment;
    // For each of alignment's points, the beats of the grid a cue may be
    // placed on by hand (#203): its own beat and up to
    // CueAlignmentController::MaximumPlacementBeats either side, in order.
    std::vector<std::vector<double>> beatsAround;
    // An Engine row of an MP3 whose cue starts that are off their beat are
    // all off by what the file's audio sits apart in rekordbox and in
    // Engine (its lead-in, read from the file whatever the correction in
    // Preferences says, to 2.5 ms): the row holds the other library's
    // number, or its grid does. Which side is wrong is Sync Cue Points'
    // question (its cue offset repair), not a matter of the nearest beat.
    // Also set where the file's lead-in cannot be read: such a row cannot
    // be told from one of those.
    bool offByLibraryOffset = false;
    // Listed, never ticked or staged.
    bool held() const { return alignment.sameOffset || offByLibraryOffset; }
};

struct CueAlignmentScan
{
    std::vector<MeasuredTrack> tracks;
    // Tracks with cue points, and those of them with a grid to measure
    // against, over every library read.
    int tracksWithCues = 0;
    int tracksMeasured = 0;
    QStringList formats;
};

// The tracks listed at the tolerance set: those with a cue point more
// than a millisecond and at most the tolerance from its beat.
class CueAlignmentListModel : public QAbstractListModel
{
    Q_OBJECT
    Q_PROPERTY(int count READ count NOTIFY countChanged)

public:
    enum Roles {
        KeyRole = Qt::UserRole + 1,
        FormatRole,
        TitleRole,
        ArtistRole,
        // How many of its cue points are listed, and the furthest of them
        // from its beat, in whole milliseconds.
        OffCountRole,
        LargestOffMsRole,
        // "Hot cue C 8 ms late, memory cue 12 ms early", for the row.
        DetailRole,
        // Every cue off by one amount: the grid is more likely shifted
        // than the cues misplaced. Or off by the file's own offset
        // between rekordbox and Engine (MeasuredTrack::
        // offByLibraryOffset, said by LibraryOffsetRole). Listed, never
        // ticked or staged.
        SameOffsetRole,
        LibraryOffsetRole,
        TickedRole,
        StagedRole,
        // What a page needs to draw the track (#203): its id in its
        // library, that library's folder, and its length.
        SourceIdRole,
        LibraryPathRole,
        DurationMsRole,
        // The listed cue points, one map each: point (its index among the
        // alignment's points), name, hot, hotCueNumber, color, loopEnd,
        // positionMs, beatMs and offMs (on the grid's timeline), beats
        // (beatsAround) and nearest (its own beat's index in them),
        // placed and placedBeats (put on a beat by hand, so many from its
        // own), and targetMs, where the staged change puts it (-1 when
        // nothing staged moves it).
        CuePointsRole,
        // Left alone by a save, changed on the stick since it was chosen
        // (#425): Select All leaves it out until it is ticked on its own.
        ChangedSinceChosenRole,
    };
    struct Row
    {
        std::size_t track = 0;  // into the scan's tracks
        int offCount = 0;
        int largestOffMs = 0;
        QString detail;
        bool staged = false;  // and so ticked (#225)
        // Indexes into the alignment's points, listed at the tolerance.
        std::vector<int> listed;
        // Points put on a beat by hand: point -> beats from its own.
        std::map<int, int> placed;
        // Staged by its tick: every listed point onto its own beat unless
        // placed.
        bool alignAll = false;
        // See ChangedSinceChosenRole.
        bool changedSinceChosen = false;
    };

    explicit CueAlignmentListModel(QObject *parent = nullptr);
    int rowCount(const QModelIndex &parent = QModelIndex()) const override;
    QVariant data(const QModelIndex &index, int role) const override;
    QHash<int, QByteArray> roleNames() const override;
    int count() const { return static_cast<int>(m_rows.size()); }
    // A row by its role names; empty past the end.
    Q_INVOKABLE QVariantMap get(int row) const;

    void reset(const std::shared_ptr<const CueAlignmentScan> &scan, std::vector<Row> rows);
    const std::vector<Row> &rows() const { return m_rows; }
    const MeasuredTrack &trackOf(const Row &row) const { return m_scan->tracks[row.track]; }
    void setStaged(int row, bool staged);
    void setPlacement(int row, std::map<int, int> placed, bool alignAll, bool staged);

signals:
    void countChanged();

private:
    std::shared_ptr<const CueAlignmentScan> m_scan;
    std::vector<Row> m_rows;
};

// Maintain's "Align Cue Points": every library on the stick read, each
// track's cue points measured against the beat grid of the SAME library
// (never across libraries: an MP3 sits 26 or 52 ms apart in rekordbox and
// in Engine), and the tracks listed that have a cue point a little off its
// beat. "A little" is the tolerance, set with the page's slider: a cue
// further off than that was put there on purpose and is neither listed nor
// moved. Ticked tracks are staged as AlignCuesChange, one a track; nothing
// is written before the page's Save.
class CueAlignmentController : public QObject
{
    Q_OBJECT
    QML_ELEMENT

    Q_PROPERTY(seabass::gui::CueAlignmentListModel *tracks READ tracks CONSTANT)
    Q_PROPERTY(bool busy READ busy NOTIFY busyChanged)
    Q_PROPERTY(bool writing READ writing NOTIFY writingChanged)
    // A scan has finished since the page opened (or since the last save).
    Q_PROPERTY(bool checked READ checked NOTIFY scanChanged)
    Q_PROPERTY(QString errorMessage READ errorMessage NOTIFY errorMessageChanged)
    // The read of the stick as one counted bar (#58): its total announced
    // once, the count only going up, scanLabel the step under way. 0 of 0
    // while the plan is being counted, or when a catalog cannot be.
    Q_PROPERTY(int scanCurrent READ scanCurrent NOTIFY scanProgressChanged)
    Q_PROPERTY(int scanTotal READ scanTotal NOTIFY scanProgressChanged)
    Q_PROPERTY(QString scanLabel READ scanLabel NOTIFY scanProgressChanged)
    // How far from its beat a cue point may be and still be listed, in
    // milliseconds, 2 to maximumToleranceMs. Kept in the settings.
    Q_PROPERTY(int toleranceMs READ toleranceMs WRITE setToleranceMs NOTIFY toleranceChanged)
    Q_PROPERTY(int maximumToleranceMs READ maximumToleranceMs CONSTANT)
    // The playlist the list shows, "" for every track. Only a view:
    // Select All, Select None and the save take in every track off its
    // beat, shown or not, and a tick holds when another playlist is shown.
    Q_PROPERTY(QString playlistName READ playlistName WRITE setPlaylistName NOTIFY listChanged)
    // The playlists with a track listed at the tolerance set (and the one
    // chosen, whatever is left of it), and how many each has.
    Q_PROPERTY(QStringList playlistNames READ playlistNames NOTIFY playlistNamesChanged)
    Q_PROPERTY(QVariantMap playlistTrackCounts READ playlistTrackCounts NOTIFY playlistNamesChanged)
    // Over every library read: tracks with cue points, and those of them
    // with a beat grid to measure against.
    Q_PROPERTY(int tracksWithCues READ tracksWithCues NOTIFY scanChanged)
    Q_PROPERTY(int tracksMeasured READ tracksMeasured NOTIFY scanChanged)
    // The cue points listed. Over every track at the tolerance set, shown
    // or not: those Select All ticks (not the ones whose cues are all off
    // by one amount, nor the ones changed on the stick since they were
    // chosen, #425), the ticked and staged ones, and how many of the
    // ticked the playlist chosen leaves out of sight.
    Q_PROPERTY(int cuePointCount READ cuePointCount NOTIFY listChanged)
    Q_PROPERTY(int tickableCount READ tickableCount NOTIFY listChanged)
    Q_PROPERTY(int tickedCount READ tickedCount NOTIFY listChanged)
    Q_PROPERTY(int hiddenTickedCount READ hiddenTickedCount NOTIFY listChanged)
    Q_PROPERTY(int stagedCount READ stagedCount NOTIFY listChanged)
    // The same rows, shown or not, counted in audio files, for Library Health's
    // card: one song is a row in every library that holds it, and a count
    // of rows read as two or three times the problem there is. Songs that
    // can be aligned; songs whose every row is held back (a shifted grid,
    // the MP3 offset), which the page lists but will not move.
    Q_PROPERTY(int alignableSongCount READ alignableSongCount NOTIFY listChanged)
    Q_PROPERTY(int heldSongCount READ heldSongCount NOTIFY listChanged)
    // What the last Align save did, said on the page (#394) even when it
    // landed clean: the cue points and tracks it wrote (from the session's
    // applied changes, not the ticks), the ones it skipped, and what stays
    // listed and why. "" before a save, and again from the next tick,
    // placement, tolerance or playlist chosen.
    Q_PROPERTY(QString saveReport READ saveReport NOTIFY listChanged)

public:
    explicit CueAlignmentController(QObject *parent = nullptr);
    ~CueAlignmentController() override;

    static constexpr int DefaultToleranceMs = 20;
    static constexpr int MinimumToleranceMs = 2;
    static constexpr int MaximumToleranceMs = 250;
    // How many beats either side of its own a cue can be placed on by hand.
    static constexpr int MaximumPlacementBeats = 2;
    // What the page was last left at, or the default.
    static int savedToleranceMs();

    CueAlignmentListModel *tracks() { return &m_model; }
    bool busy() const { return m_scan.busy(); }
    bool writing() const;
    bool checked() const { return m_result != nullptr; }
    QString errorMessage() const { return m_errorMessage; }
    int scanCurrent() const { return m_scanCurrent; }
    int scanTotal() const { return m_scanTotal; }
    QString scanLabel() const { return m_scanLabel; }
    int toleranceMs() const { return m_toleranceMs; }
    void setToleranceMs(int ms);
    int maximumToleranceMs() const { return MaximumToleranceMs; }
    QString playlistName() const { return m_playlistName; }
    void setPlaylistName(const QString &name);
    QStringList playlistNames() const { return m_playlistNames; }
    QVariantMap playlistTrackCounts() const { return m_playlistTrackCounts; }
    int tracksWithCues() const { return m_result ? m_result->tracksWithCues : 0; }
    int tracksMeasured() const { return m_result ? m_result->tracksMeasured : 0; }
    int cuePointCount() const;
    int tickableCount() const;
    int tickedCount() const;
    int hiddenTickedCount() const;
    int stagedCount() const;
    int alignableSongCount() const;
    int heldSongCount() const;
    QString saveReport() const;

    // rekordboxPath is the stick's PIONEER folder and enginePath its
    // Engine Library folder; either may be empty.
    Q_INVOKABLE void scan(const QString &rekordboxPath, const QString &enginePath);
    Q_INVOKABLE void cancelScan();
    // A row's tick is its staging (#225): ticked, its listed cue points
    // are staged onto their own beats (placed ones where they were
    // placed); unticked, nothing of it is staged, placements included.
    // A row with a cue placed by hand is ticked too.
    Q_INVOKABLE void setTicked(int row, bool ticked);
    // Select All and Select None: every track that can be ticked, shown
    // or not, or none. A cue point placed by hand stays where it was placed.
    Q_INVOKABLE void tickAll(bool ticked);
    // Takes back everything this page staged.
    Q_INVOKABLE void unstage();
    // One listed cue point (`point`, as cuePoints names it) of a row put
    // on a beat by hand (#203): its own beat, or up to
    // MaximumPlacementBeats either side. The track is staged at once,
    // with any other point placed or, if its tick staged it, on
    // its own beat. False, with nothing changed, for a held row, a point
    // not listed, a beat past the reach, or a session that will not take
    // it (errorMessage says why).
    Q_INVOKABLE bool placeCue(int row, int point, int beatsFromItsOwn);
    // Takes that placement back: the track is staged without it, or not
    // at all when nothing else of it is staged.
    Q_INVOKABLE void unplaceCue(int row, int point);

signals:
    void busyChanged();
    void writingChanged();
    void scanChanged();
    void listChanged();
    void playlistNamesChanged();
    void toleranceChanged();
    void errorMessageChanged();
    void scanProgressChanged();

private:
    void attachSession();
    void setErrorMessage(const QString &message);
    std::shared_ptr<QtProgressReporter> makeReporter();
    void setScanProgress(int current, int total, const QString &label);
    // The rows the scan gives at the tolerance set, of the playlist chosen,
    // ticks and staged marks kept for the tracks still listed.
    void relist();
    // Stages the track of a row, shown or not, as its placements and its tick say;
    // false when the session would not take it.
    bool stageTrack(const CueAlignmentListModel::Row &row);
    // That for a row shown, and the row with it.
    bool stageRow(int row);
    // Takes the row's staged change back, placements and all.
    void unstageRow(int row);
    // The session to stage in, attached; null (errorMessage says why)
    // when there is none or a save is running.
    LibraryEditSession *sessionToStageIn();
    // Takes the last save's report away, saying so when there was one.
    void clearSaveReport();

    QString m_rekordboxPath;
    QString m_enginePath;
    QString m_errorMessage;
    int m_scanCurrent = 0;
    int m_scanTotal = 0;
    QString m_scanLabel;
    int m_toleranceMs = DefaultToleranceMs;
    std::shared_ptr<const CueAlignmentScan> m_result;
    CueAlignmentListModel m_model;
    // The rows the playlist chosen leaves out of m_model.
    std::vector<CueAlignmentListModel::Row> m_hidden;
    QSet<QString> m_staged;  // keys
    // Keys a save left alone, changed on the stick since they were chosen.
    // Over every read of the stick, until ticked or placed again.
    ChangedSinceChosen m_changed;
    QHash<QString, std::map<int, int>> m_placed;  // key -> point -> beats from its own
    QSet<QString> m_alignAll;                     // keys staged by their tick
    // Keys a save wrote since the last read: off the list at once, until
    // the read after it says where their cues are.
    QSet<QString> m_written;
    QString m_playlistName;
    QStringList m_playlistNames;
    QVariantMap m_playlistTrackCounts;
    QPointer<LibraryEditSession> m_session;
    bool m_rescanAfterSave = false;
    // What the save under way has applied so far, and the last save's
    // report (-1 tracks: none to give).
    int m_savingTracks = 0;
    int m_savingCues = 0;
    int m_savedTracks = -1;
    int m_savedCues = 0;
    int m_savedSkipped = 0;
    AsyncRequest<std::shared_ptr<const CueAlignmentScan>> m_scan{this, [this] { emit busyChanged(); }};
};

// The scan itself, off the GUI thread: every library present, read at the
// catalog cache's cue stage, each track's grid read from its own library.
// Free, so a test can run it on a stick copy without a controller.
// `progress` gets one bar for all of it, counted before the first read.
std::shared_ptr<const CueAlignmentScan> scanCueAlignment(const QString &rekordboxPath, const QString &enginePath,
                                                         application::ProgressReporter &progress,
                                                         application::CancellationToken cancel);

}  // namespace seabass::gui
