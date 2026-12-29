// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QCache>
#include <QAbstractItemModel>
#include <QLoggingCategory>
#include <QObject>
#include <QPointer>
#include <QQmlEngine>
#include <QSet>
#include <QStringList>
#include <QTimer>
#include <QVariantList>
#include <QtGlobal>

#include <cstdint>
#include <filesystem>
#include <functional>
#include <list>
#include <map>
#include <atomic>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "domain/audio_levels.hpp"
#include "domain/beat_grid.hpp"
#include "domain/track_analysis.hpp"
#include "domain/waveform.hpp"
#include "gui/async_request.hpp"

namespace seabass::infrastructure::rekordbox
{
class AnlzPathIndex;
}

namespace seabass::infrastructure::audio
{
class PlayerStartGuard;
}

namespace seabass::infrastructure::local
{
struct BrowsedBackupEntry;
struct BrowsedBackupExtract;
struct BrowsedBackupExtractFlight;
}

class QAudioBuffer;
class QAudioBufferOutput;
class QAudioOutput;
class QMediaPlayer;

namespace seabass::gui
{

// The player's trace (#397), see playback_controller.cpp.
Q_DECLARE_LOGGING_CATEGORY(lcPlayback)

// What the decode check of a browsed backup's extract found in a damaged
// one (#226): audio decodes, nothing decodes, or the check could not run
// (an error in the decoder, the stall timeout among them). A build with
// no decoder to check with counts "could not check" as "decodes".
enum class ExtractDecode { Decodes, NothingDecodes, CouldNotCheck };

// Plays a single track's audio file (via QMediaPlayer) and exposes its
// best-effort waveform preview for display, read on demand from whichever
// format the track came from -- never during a bulk library scan, since
// waveform decoding needs its own file I/O per track.
struct PlaybackTestAccess;

class PlaybackController : public QObject
{
    Q_OBJECT
    QML_ELEMENT
    Q_PROPERTY(bool hasTrack READ hasTrack NOTIFY trackChanged)
    Q_PROPERTY(QString currentFormat READ currentFormat NOTIFY trackChanged)
    Q_PROPERTY(QString currentSourceId READ currentSourceId NOTIFY trackChanged)
    // The library the loaded track came from. An id names a track only
    // within one: two sticks of one format both have a track 42.
    Q_PROPERTY(QString currentLibraryPath READ currentLibraryPath NOTIFY trackChanged)
    // The loaded track's file on its stick, empty for none (a streaming
    // source, a track that failed to load): what a view that shows the
    // track asks of the stick's analysis ledger (DamagedAudioMarks), for
    // the damage marks on its waveform.
    Q_PROPERTY(QString currentFilePath READ currentFilePath NOTIFY trackChanged)
    Q_PROPERTY(QString title READ title NOTIFY trackChanged)
    Q_PROPERTY(QString artist READ artist NOTIFY trackChanged)
    // The loaded track's tempo and key as its library has them: those
    // load() or switchSide() was given, else its queue row's (#391). 0 and
    // "" where neither has one. After a write on its library, what its row
    // says then (#394): their own signal, that is not a new track.
    Q_PROPERTY(double bpm READ bpm NOTIFY tempoAndKeyChanged)
    Q_PROPERTY(QString musicKey READ musicKey NOTIFY tempoAndKeyChanged)
    Q_PROPERTY(QString artworkPath READ artworkPath NOTIFY trackChanged)
    // Art to show when artworkPath names a file that is not there: an
    // Engine row's rekordbox sibling's cover (see TrackListModel's
    // fallbackArtworkPath role). Empty when there is none.
    Q_PROPERTY(QString fallbackArtworkPath READ fallbackArtworkPath NOTIFY trackChanged)
    // waveform, beatTimesMs and beatNumbers come with the track, or after
    // it when it was loaded during a write (see analysisPending) or a
    // write on its library changed them.
    Q_PROPERTY(QVariantList waveform READ waveform NOTIFY loadedAnalysisChanged)
    // How `waveform` is drawn: "rekordbox-3band", "rekordbox-blue",
    // "engine", or "" (domain::WaveformLook, WaveformView.look).
    Q_PROPERTY(QString waveformLook READ waveformLook NOTIFY loadedAnalysisChanged)
    // Its own signal, not trackChanged: the cues of the loaded track can
    // arrive after it (see takeCues()), and that is not a new track.
    // With the staged pads laid over them (setStagedPads()): a cue from
    // those has `unsaved` true.
    Q_PROPERTY(QVariantList cues READ cues NOTIFY cuesChanged)
    // The same without the staged pads: what the stick has, for a view
    // that is not to show them (the original analysis).
    Q_PROPERTY(QVariantList stickCues READ stickCues NOTIFY cuesChanged)
    // The loaded track's beat grid as rekordbox or Engine analysed it:
    // when each beat falls, in milliseconds, and its place in the bar (1
    // to 4, 1 the downbeat, 0 unknown), index for index. Empty for a
    // track with no grid. This is what a display keeps time by -- it is
    // what the DJ's own decks keep time by. The live levels below say how
    // loud the music is, not when the beat is.
    Q_PROPERTY(QList<qreal> beatTimesMs READ beatTimesMs NOTIFY loadedAnalysisChanged)
    Q_PROPERTY(QList<int> beatNumbers READ beatNumbers NOTIFY loadedAnalysisChanged)
    // Whether the side shown has a grid nearestBeat() can snap to: one that
    // beatTicksAt() draws, which beatTimesMs need not be. It is the grid of
    // the library `currentFormat` names.
    Q_PROPERTY(bool hasDrawnBeats READ hasDrawnBeats NOTIFY loadedAnalysisChanged)
    // True while the loaded track's analysis (waveform, beats, the grid
    // beatTicksAt() draws) waits for a write to end: load() while its
    // library is being written (libraryBusy, writePlaces) plays the audio
    // but opens no library, and the analysis is read when that write
    // ends. A binding on beatTicksAt() reads this too, so the grid is laid
    // out again then.
    Q_PROPERTY(bool analysisPending READ analysisPending NOTIFY loadedAnalysisChanged)
    // Goes up by one whenever the loaded track changes (load, loadFile,
    // switchSide, stop): what a binding on beatTicksAt() depends on to lay
    // out the new track's grid, without reading a list of every beat to
    // notice.
    Q_PROPERTY(int trackSerial READ trackSerial NOTIFY trackChanged)
    Q_PROPERTY(qint64 duration READ duration NOTIFY durationChanged)
    // The trackSerial whose length has been reported: equal to
    // trackSerial once the loaded track's duration is known, or known
    // never to come (a missing file, one that does not decode, stop()).
    // Until then `duration` may still be the old track's: a display that
    // waits for the new length waits for this, not for duration > 0.
    Q_PROPERTY(int durationSerial READ durationSerial NOTIFY durationSerialChanged)
    Q_PROPERTY(qint64 position READ position NOTIFY positionChanged)
    Q_PROPERTY(bool playing READ playing NOTIFY playingChanged)
    Q_PROPERTY(qreal volume READ volume WRITE setVolume NOTIFY volumeChanged)
    Q_PROPERTY(QString errorMessage READ errorMessage NOTIFY errorMessageChanged)
    // How loud the playing audio is right now, in three bands of 0..1,
    // and a count that goes up by one on every beat -- a count rather
    // than a signal so that QML can simply bind to it. Measured from the
    // decoded audio as it plays (see AudioLevelMeter), so it is there for
    // every format, waveform or no waveform. All zero while nothing
    // plays. liveLevels says whether audio has actually been delivered --
    // not whether it could be: Qt has the means from 6.8 on, but only its
    // FFmpeg backend uses them, and on GStreamer not one buffer arrives.
    // Until one has, a display has the stored waveform to fall back on.
    // Whether there is a track before or after the loaded one in the
    // queue -- see setQueue().
    // Set on the app's one player, and only there: Seabass then appears
    // on the desktop as a media player, which is how the keyboard's media
    // keys, the desktop's media applet and the lock screen reach it (see
    // MprisService; Linux only, a no-op elsewhere). Off by default so
    // that the many controllers tests and previews make stay invisible.
    Q_PROPERTY(bool desktopMediaControls READ desktopMediaControls WRITE setDesktopMediaControls NOTIFY desktopMediaControlsChanged)
    Q_PROPERTY(bool hasNext READ hasNext NOTIFY queueChanged)
    Q_PROPERTY(bool hasPrevious READ hasPrevious NOTIFY queueChanged)
    // Where a library is being written now: Main.qml binds it to
    // EditSessionRegistry.writePlaces, the roots of the sticks (or
    // computer libraries) being written, an empty entry for a write that
    // names none. Moving through the queue opens the library -- Engine's
    // through libdjinterop, which opens it for writing -- and with a queue
    // that happens with nobody at the keyboard: a track ends in the middle
    // of a save. So while the queue's library is under one of these,
    // next(), previous() and the end of a track load nothing, and a track
    // that ended meanwhile is followed by the next one when that write
    // ends. Rows' waveforms and the loaded track's analysis wait the same
    // way, each for its own library only: a restore onto one stick keeps
    // every other stick playing and drawn (#342).
    Q_PROPERTY(QStringList writePlaces READ writePlaces WRITE setWritePlaces NOTIFY writePlacesChanged)
    // The roots of the sticks a restore is replacing (#342): Main.qml
    // binds it to EditSessionRegistry.readRefusedPlaces. A track loaded
    // from one, its audio or its library on it, stops when the restore
    // starts, and stoppedByRestore() says so: its file is about to be
    // overwritten under the decoder. A copy onto the stick is the same (#623).
    Q_PROPERTY(QStringList readRefusedPlaces READ readRefusedPlaces WRITE setReadRefusedPlaces NOTIFY
                   readRefusedPlacesChanged)
    // As if every library were being written (tests, a stand-in): the
    // same holds as writePlaces, for every library at once.
    Q_PROPERTY(bool libraryBusy READ libraryBusy WRITE setLibraryBusy NOTIFY libraryBusyChanged)
    // Goes up each time forgetAnalyses() drops what waveformFor(),
    // beatGridFor() and beatTicksFor() kept: when a write ends and when
    // the sticks change. A binding that calls one of those reads this
    // too, so it asks again then. Without it a row keeps what it was
    // given: an empty answer from during a write (see writePlaces), or
    // the analysis the write has just replaced.
    // Never -1: a binding reads it as `analysisRevision !== -1`, true
    // for a stand-in player (tests) that has no such property too.
    Q_PROPERTY(int analysisRevision READ analysisRevision NOTIFY analysisRevisionChanged)
    Q_PROPERTY(bool liveLevels READ liveLevels NOTIFY liveLevelsChanged)
    Q_PROPERTY(qreal levelLow READ levelLow NOTIFY levelsChanged)
    Q_PROPERTY(qreal levelMid READ levelMid NOTIFY levelsChanged)
    Q_PROPERTY(qreal levelHigh READ levelHigh NOTIFY levelsChanged)
    Q_PROPERTY(int beatCount READ beatCount NOTIFY beatCountChanged)
    // The loaded track's waveform at the finest resolution its library
    // holds and Seabass reads (domain::DetailWaveform), for the zoomed
    // waveform popup (#104): {columns, msPerColumn, startMs}. `columns`
    // is an ArrayBuffer in QML, three bytes a column (low, mid, high, 0
    // to 255): a list of maps would be some forty thousand of them.
    // msPerColumn 0 spreads the columns over the track's length; startMs
    // is where the first column falls on the timeline the player plays
    // on, moved as the beats are. Empty columns until requestDetailWaveform()
    // has an answer, and where there is nothing finer (a view then draws
    // `waveform`).
    Q_PROPERTY(QVariantMap detailWaveform READ detailWaveform NOTIFY detailWaveformChanged)
    // True while the loaded track's audio is being extracted from a
    // browsed backup's archive, off the GUI thread (#226): the track is
    // loaded and everything but the sound is there, and the source is
    // set when the extract lands.
    Q_PROPERTY(bool extractingAudio READ extractingAudio NOTIFY extractingAudioChanged)
    // True while that extract is to play, until it does: a play key
    // shows Pause then, which is what a press on it does. Also while a
    // folder's file is looked at in the background (#458).
    Q_PROPERTY(bool playWhenExtracted READ playWhenExtracted NOTIFY playWhenExtractedChanged)
    // True while the loaded track's audio came out of a browsed backup's
    // archive damaged (its data failed the archive's CRC check, but
    // unpacked): the track plays, with a warning in the player bar (#226).
    Q_PROPERTY(bool damagedInBackup READ damagedInBackup NOTIFY damagedInBackupChanged)

public:
    explicit PlaybackController(QObject *parent = nullptr);
    ~PlaybackController() override;

    bool hasTrack() const { return m_hasTrack; }
    // Which track is loaded, for a page's own track list to compare
    // against its own rows (e.g. ScanPage.qml highlighting the currently
    // playing row) -- sourceId alone isn't unique across formats, so
    // both are exposed and a caller should compare both.
    QString currentFormat() const { return m_currentFormat; }
    QString currentSourceId() const { return m_currentSourceId; }
    QString currentLibraryPath() const { return m_currentLibraryPath; }
    QString currentFilePath() const { return m_currentFilePath; }
    QString title() const { return m_title; }
    QString artist() const { return m_artist; }
    double bpm() const { return m_bpm; }
    QString musicKey() const { return m_musicKey; }
    QString artworkPath() const { return m_artworkPath; }
    // False for artwork that is only in a browsed backup's archive (#226).
    bool artworkIsFile() const { return m_artworkIsFile; }
    // The cover as an image file, for the desktop's media applet; empty
    // where there is none.
    QString artworkFile() const { return m_artworkIsFile ? m_artworkPath : m_playerCoverFile; }
    QString fallbackArtworkPath() const { return m_fallbackArtworkPath; }
    QVariantList waveform() const { return m_waveform; }
    QString waveformLook() const { return m_waveformLook; }
    QVariantList cues() const { return m_shownCues; }
    QVariantList stickCues() const { return m_cues; }
    QList<qreal> beatTimesMs() const { return m_beatTimesMs; }
    QList<int> beatNumbers() const { return m_beatNumbers; }
    bool hasDrawnBeats() const { return m_drawnBeatsRateRecorded && m_drawnBeats.size() > 1; }
    int trackSerial() const { return m_trackSerial; }
    int durationSerial() const { return m_durationSerial; }
    qint64 duration() const;
    qint64 position() const;
    bool playing() const;
    bool liveLevels() const { return m_buffersArrive; }
    bool libraryBusy() const { return m_libraryBusy; }
    int analysisRevision() const { return m_analysisRevision; }
    bool analysisPending() const { return m_analysisPending; }
    void setLibraryBusy(bool busy);
    QStringList writePlaces() const { return m_writePlaces; }
    void setWritePlaces(const QStringList &places);
    QStringList readRefusedPlaces() const { return m_readRefusedPlaces; }
    void setReadRefusedPlaces(const QStringList &places);
    bool desktopMediaControls() const { return m_desktopMediaControls; }
    void setDesktopMediaControls(bool enabled);
    qreal levelLow() const { return m_levels.low; }
    qreal levelMid() const { return m_levels.mid; }
    qreal levelHigh() const { return m_levels.high; }
    int beatCount() const { return m_beatCount; }
    QVariantMap detailWaveform() const;
    bool extractingAudio() const { return m_extractRequest.busy(); }
    bool playWhenExtracted() const { return m_playWhenExtracted; }
    bool damagedInBackup() const { return m_damagedInBackup; }
    // Linear gain, 0.0 (silent) to 1.0 (unattenuated) -- matches
    // QAudioOutput::volume()'s own scale directly, no remapping.
    qreal volume() const { return m_volume; }
    void setVolume(qreal volume);
    // What answers whether a folder's file is there, on a worker thread.
    void setFolderFileCheckForTesting(std::function<bool(const std::string &filePath)> exists)
    {
        m_folderFileExists = std::move(exists);
    }
    using FolderWaveformDecoder =
        std::function<std::vector<domain::WaveformColumn>(const std::string &filePath, const std::function<bool()> &cancelled,
                                                                const std::function<bool()> &playerWaits)>;
    // Whether a player in this state is short of data: `moved`, whether its
    // position went on since it was last looked at. `status` is a
    // QMediaPlayer::MediaStatus, which this header does not know.
    static bool waitsForData(int status, bool playing, bool moved);
    void setFolderWaveformDecoderForTesting(FolderWaveformDecoder decoder) { m_folderWaveformDecoder = std::move(decoder); }
    // Whether reading a file would have it downloaded, on a worker thread.
    void setFolderFileOnlineOnlyForTesting(std::function<bool(const std::string &filePath)> onlineOnly)
    {
        m_folderFileOnlineOnly = std::move(onlineOnly);
    }
    // How many files of a folder were decoded for their waveform.
    int folderWaveformDecodes() const { return m_folderWaveformDecodes; }
    // As with the desktop's media controls on, without going on the bus.
    void wantArtworkFileForTesting() { wantArtworkFile(); }
    QString errorMessage() const { return m_errorMessage; }

    // format is "rekordbox" or "engine"; libraryPath is the corresponding
    // DetectedStick.rekordboxPath / .enginePath; sourceId/filePath/title/
    // artist come straight from the track row being played.
    // "folder" is a track of a folder of this computer (#458), with an empty
    // libraryPath and its path as its id: it has no library, and its file is
    // looked at in the background, before it plays and before next() or
    // previous() settle on it.
    // fallbackArtworkPath is the row's own; left out, it is looked up in
    // the queue when the track is in it (Browse offers its list as the
    // queue before it plays a row), and is empty otherwise.
    // startPlaying false loads the track paused at its start, the way
    // opening the waveform popup with nothing playing does (#104).
    // bpm and key are that library's own; left out, the queue row's.
    Q_INVOKABLE void load(const QString &format, const QString &libraryPath, const QString &sourceId,
                           const QString &filePath, const QString &title, const QString &artist,
                           const QString &artworkPath, const QVariantList &cues,
                           const QString &fallbackArtworkPath = QString(), bool startPlaying = true,
                           double bpm = 0.0, const QString &key = QString());
    // The first of a list of a folder's files that nobody picked by hand:
    // when it is not there or will not play, the next one that does is played.
    Q_INVOKABLE void loadOrNext(const QString &format, const QString &libraryPath, const QString &sourceId,
                                const QString &filePath, const QString &title, const QString &artist,
                                const QString &artworkPath);

    // Shows another library's side of the loaded track, which takes what
    // load() takes: where `filePath` is the audio the player has already,
    // only what belongs to the library changes (format, ids, title,
    // artwork, cues, grid, waveform). The player is not touched: it plays
    // on, a file still loading or extracting goes on doing so, and a seek
    // kept for it stays (#397). The queue goes on as well, from the row
    // the track was played from. A side without a tempo or key has none
    // shown: the queue row's are the other library's.
    // Returns false, with nothing changed, where it is other audio or
    // none that plays: load() it then.
    Q_INVOKABLE bool switchSide(const QString &format, const QString &libraryPath, const QString &sourceId,
                                const QString &filePath, const QString &title, const QString &artist,
                                const QString &artworkPath, const QVariantList &cues,
                                const QString &fallbackArtworkPath = QString(), double bpm = 0.0,
                                const QString &key = QString());
    // True during the trackChanged of switchSide(): for a listener that
    // starts something over for new audio.
    Q_INVOKABLE bool switchingSide() const { return m_switchingSide; }
    // The id the loaded track has in that library, "" where it was not
    // loaded or shown from it: for a row that stands for the track also
    // while another library's side is shown. Changes with trackChanged.
    Q_INVOKABLE QString loadedIdIn(const QString &format, const QString &libraryPath) const;

    // A plain audio file that no catalog lists: a set recording on the
    // stick (Clean Up Recordings). What load() does minus every catalog
    // part: no analysis is read (the sourceId is not a catalog's, and a
    // rekordbox lookup would parse it as a number), no waveform, beats,
    // cues or artwork, and no queue, so next and previous do nothing.
    // format ("engine" or "rekordbox") only picks the form the play key
    // takes. The sourceId becomes "recording:" + filePath.
    Q_INVOKABLE void loadFile(const QString &format, const QString &libraryPath, const QString &filePath,
                              const QString &title, const QString &artist);

    // The loaded track's cues, read after it was loaded: Browse lists a
    // rekordbox stick before its cue pass is done, and a track played in
    // that time was loaded with none. Taken only when format, library
    // and sourceId name the loaded track; playback, position and
    // everything else about it stay as they are. Returns whether they
    // were taken.
    Q_INVOKABLE bool takeCues(const QString &format, const QString &libraryPath, const QString &sourceId,
                              const QVariantList &cues);

    // Hot cue pads of the loaded track edited and not saved yet (#102),
    // each {pad, kind, positionMs, name, color}, pad 1 to 8, kind:
    //
    //   "set"    a new cue, on a free pad or over the one there
    //   "move"   the pad's cue at another place; name and color where given
    //   "label"  the pad's cue where it is, with name and color where given
    //   "clear"  the pad free
    //
    // positionMs is on the timeline cues are held on (cuePositionAt()). A
    // move, a label and a clear do nothing on a side whose library has no cue
    // on that pad, and none touches a loop.
    //
    // They replace the pads given before, an empty list takes them off, and
    // they show in `cues` and jumpToHotCue(). Nothing is written, and
    // `stickCues` stays what the stick has. They belong to the file: another
    // track loaded or stop() drops them; another side of the track, or its
    // row read again after a write, keeps them. A browsed backup's side does
    // not show them.
    //
    // Returns false, with nothing changed, where `filePath` is not the loaded
    // track's or no library lists what plays.
    Q_INVOKABLE bool setStagedPads(const QString &filePath, const QVariantList &pads);
    // Such pads laid over the cues of a library of `format`: for a list that is
    // not the player's (the track details'). `shiftMs` takes the places of the
    // pads to the timeline `cues` are on.
    static QVariantList layPads(const QVariantList &cues, const QVariantList &pads, double shiftMs, const QString &format);

    // Reads a track's waveform preview without touching playback state --
    // for a read-only preview (e.g. the Library page's per-track info
    // popup, or a TrackWaveformCard delegate in a conflict/duplicate
    // list) that shouldn't interrupt whatever's currently loaded/playing.
    // Same on-demand, synchronous-on-the-UI-thread read as load() itself
    // uses; a single track's preview blob is small enough that this
    // hasn't needed backgrounding so far (see load()'s own doc comment).
    // Cached (see m_waveformCache) since list views re-decode the same
    // few tracks' waveforms repeatedly as delegates scroll in and out.
    // While its library is being written (writePlaces, libraryBusy), only
    // what is kept: nothing is read then, and a binding asks again
    // through analysisRevision.
    Q_INVOKABLE QVariantList waveformFor(const QString &format, const QString &libraryPath,
                                          const QString &sourceId) const;
    // How that waveform is drawn (waveformLook), from the same read.
    Q_INVOKABLE QString waveformLookFor(const QString &format, const QString &libraryPath,
                                        const QString &sourceId) const;
    // Drops every analysis waveformFor(), beatGridFor() and beatTicksFor()
    // have kept, so the next ask reads the library again. Called when a
    // write ends (see writePlaces) and, from Main.qml, when the
    // set of sticks changes: a kept entry is keyed on a path and a track
    // id, and another stick at the same path has other tracks under the
    // same small Engine ids. The loaded track's own grid is not touched
    // here: a write's end reads it again (readLoadedRowAgain()).
    Q_INVOKABLE void forgetAnalyses();
    // The same track's beat grid, as WaveformView.beatData takes it
    // (beat_grid_display.hpp), from the same read and the same cache
    // entry as waveformFor(): a
    // preview that shows both reads the analysis once. On the library's
    // own timeline, not the player's.
    Q_INVOKABLE QVariantList beatGridFor(const QString &format, const QString &libraryPath,
                                          const QString &sourceId) const;
    // What every view that draws a grid binds to: only the beats of that
    // grid a waveform `widthPx` wide showing `durationMs` will draw
    // (layoutBeatTicks()), a few dozen where the whole grid is some 1300,
    // so that no view turns every beat into a map and lays them all out
    // again, on load or at each width of a resize. Laid out by the view
    // at that width they give the same ticks. Empty without a length or a
    // width.
    Q_INVOKABLE QVariantList beatTicksFor(const QString &format, const QString &libraryPath,
                                           const QString &sourceId, double durationMs, double widthPx) const;
    // The same for the loaded track's grid, on the timeline the player
    // plays on; nothing for an Engine row that records no sample rate
    // (the player keeps time by that grid, but nothing draws it as fact).
    // Bind with trackSerial and analysisPending so a new track, and one
    // whose analysis came after a write, is laid out again.
    Q_INVOKABLE QVariantList beatTicksAt(double durationMs, double widthPx) const;
    // Asks for the loaded track's detailWaveform, read off the GUI thread
    // (AsyncRequest), never while a library is being written (asked again
    // once the write is over), and dropped if another track has been
    // loaded by the time it arrives. rekordbox's is its scrolling waveform
    // (PWV7, else PWV3). Engine stores nothing finer than an overview, so
    // an Engine track's is made from its audio file on Engine's timeline,
    // as a Denon player makes its own (qt_multimedia_detail_waveform.hpp),
    // and kept for the session for the last few files (m_audioDetails);
    // where the file cannot be decoded it is Engine's stored waveform, as
    // it always was. While a library is being written the stored one
    // load() read is handed over at once, and the audio's follows once
    // the write is over.
    Q_INVOKABLE void requestDetailWaveform();
    // The popup has closed: what it asked for is no longer wanted, and a
    // write ending does not read it again for nobody.
    Q_INVOKABLE void releaseDetailWaveform();
    // How many audio files this controller has decoded (or tried to) for
    // an Engine track's detail: for the tests of its cache.
    Q_INVOKABLE int audioDetailDecodes() const { return m_audioDetailDecodes; }
    // How many extract removals are waiting for a retry (a remove that
    // failed, on Windows the decoder still holding the file open): for
    // the tests of the retry.
    Q_INVOKABLE int extractRemovalsPending() const { return static_cast<int>(m_extractRemovalsPending.size()); }
    // For tests: force the extract worker's decode check of a damaged
    // extract to "could not check", as an error or the decoder stall
    // timeout in the decoder would, or clear the forcing.
    static void forceExtractCheckCouldNotCheckForTesting(bool force);

    // A track's cues as a page holds them (on rekordbox's timeline, see
    // playback_timeline.hpp) moved onto the timeline of the beat grid
    // beatTicksFor() draws for that track: for an Engine MP3 Engine's,
    // by the same shift the player moves them by; for a rekordbox track
    // they are on its grid's timeline already and come back as given.
    // What the details pane draws, so a cue sits on the beat it marks.
    Q_INVOKABLE QVariantList cuesOnGridTimeline(const QString &format, const QString &filePath,
                                                const QVariantList &cues) const;
    // The other way: a position picked on that view (a click on the
    // details pane's waveform) put on the timeline the cues are held on
    // and a cue writer takes, rekordbox's, so the cue written sits where
    // the click was (#123). Unchanged for anything but an Engine MP3.
    Q_INVOKABLE double positionOnCueTimeline(const QString &format, const QString &filePath,
                                             double positionMs) const;
    // Where a cue set at `playerMs` of the loaded track goes: that place on
    // rekordbox's timeline, where the write side holds every cue
    // (PadEdit::positionMs), whichever library the track plays from. A whole
    // millisecond, never below 0.
    //
    // Undefined when it is not known, and then no cue may be set: the start
    // of the MP3 could not be read, the track is still being loaded, no
    // library lists what plays (loadFile()), or nothing does. With the
    // correction of MP3s switched off in Preferences the place is the
    // player's own, and so always known.
    //
    // Not positionOnCueTimeline(), whose view has a rekordbox track's cues
    // unmoved: the player moves those too.
    Q_INVOKABLE QVariant cuePositionAt(double playerMs) const;
    // The beat nearest `playerMs` in the grid beatTicksAt() draws, on the
    // timeline the player plays on: any beat of the bar, drawn at this zoom
    // or not. Undefined without such a grid (hasDrawnBeats), and before its
    // first beat within the track or after its last.
    Q_INVOKABLE QVariant nearestBeat(double playerMs) const;

    // The list the player walks: next(), previous(), and on to the next
    // track by itself when one ends. It is a track list model -- any
    // model with sourceId, filePath, title, artist, artworkPath, cues and
    // streamingSource roles -- looked at live, not copied: the queue IS
    // the list on screen, in the order and with the filter it has now.
    // The loaded track is found in it by its id each time, so re-sorting
    // the list under a playing track moves "next" with it; a track that
    // is no longer in the list has no next. Rows that cannot be played (a
    // streaming track, a missing file, a row whose `unreadable` role is
    // true: no track a library has read) are stepped over, and load()
    // refuses such a row of the queue outright.
    // A plain load() keeps the queue as long as it stays in the same
    // library.
    Q_INVOKABLE void setQueue(QAbstractItemModel *model, const QString &format, const QString &libraryPath);
    // `list` is the queue from now on and belongs to the player: a list of
    // its own, that goes on when the page the track was played from hides
    // it or is left (#458). It ends with the first track that is not of its
    // library; a queue set meanwhile for another library counts from then.
    Q_INVOKABLE void keepQueue(QAbstractItemModel *list, const QString &format, const QString &libraryPath);
    // The `playlistPath` of the list next and previous walk now: the one
    // kept, else the one set. Empty for a list that has none. For a page that
    // asks whether that is its own; not the list itself, as JavaScript would
    // own it from then on and delete it (#458).
    Q_INVOKABLE QString queuePlaylistPath() const;
    Q_INVOKABLE void next();
    Q_INVOKABLE void previous();
    // The queue row the loaded track is on, or -1. Looked up by its id in
    // the queue's library, whichever side is shown (switchSide()).
    Q_INVOKABLE int currentQueueRow() const;
    bool hasNext() const { return playableRowFrom(currentQueueRow(), +1) >= 0; }
    bool hasPrevious() const { return playableRowFrom(currentQueueRow(), -1) >= 0; }

    // Jumps by whole beats of the track's grid, forward or back, landing
    // on the same place in the beat it left -- a skip that stays in time.
    // Where there is no grid a beat is taken as 625 ms, which makes four
    // of them two and a half seconds.
    Q_INVOKABLE void skipBeats(int beats);
    // Seeks to hot cue `number` of the loaded track, numbered as the
    // players and every page here number them: 1 to 8, Engine's 0-based
    // slots already shifted by its reader. Playing or paused stays as it
    // was, like pressing a hot cue pad. Returns whether that cue exists;
    // a track without it, or no track, is left where it is.
    Q_INVOKABLE bool jumpToHotCue(int number);

    Q_INVOKABLE void togglePlay();
    Q_INVOKABLE void play();
    Q_INVOKABLE void pause();
    Q_INVOKABLE void seek(qint64 positionMs);
    Q_INVOKABLE void stop();

signals:
    // Emitted before load(), loadFile(), switchSide() or stop() changes
    // anything: what was shown of the old track can still be read (the
    // player bar keeps a picture of it to blend from, #104).
    void trackAboutToChange();
    void trackChanged();
    // With every trackChanged, and when a write changed either.
    void tempoAndKeyChanged();
    void cuesChanged();
    // The loaded track was read again after a write or an undo on its
    // library, changed or not: `cuesRead` false where its cues could not be
    // told, and `stickCues` are those from before. Comes ahead of the
    // cuesChanged for the new cues, so that pads replaced with
    // setStagedPads() here go in the same change: a saved pad does not flicker.
    void rowReadAgain(bool cuesRead);
    void durationChanged();
    void positionChanged();
    void playingChanged();
    void volumeChanged();
    void errorMessageChanged();
    void levelsChanged();
    void queueChanged();
    void libraryBusyChanged();
    void writePlacesChanged();
    void readRefusedPlacesChanged();
    // The loaded track was stopped: a restore onto the stick at `place`
    // began (readRefusedPlaces).
    void stoppedByRestore(const QString &place);
    // load(), loadFile() or a move through the queue was refused: the
    // track's file or library is on the stick at `place`, which a restore
    // is replacing (readRefusedPlaces). What played plays on.
    void loadRefusedByRestore(const QString &place);
    void analysisRevisionChanged();
    void loadedAnalysisChanged();
    void liveLevelsChanged();
    // Play was asked for, whichever way (a button, the space bar, a media
    // key), and the player is about to start from where it is. Not while a
    // seek waits for the track to load: that place counts. A seek made here
    // is where it starts (#544).
    void aboutToPlay();
    // The position jumped -- a seek, a skip -- rather than played on.
    void seeked(qint64 positionMs);
    void desktopMediaControlsChanged();
    // next(), previous() or the end of a track moved the player on from
    // `previousSourceId`: whoever was showing that track may want to follow.
    void advanced(const QString &previousSourceId);
    void beatCountChanged();
    void detailWaveformChanged();
    void durationSerialChanged();
    void extractingAudioChanged();
    void playWhenExtractedChanged();
    void damagedInBackupChanged();
    void artworkFileChanged();

private:
    friend struct PlaybackTestAccess;
    // Makes a row the current track without playing anything (format "" and
    // sourceId "" clear it), for tests of the rows' playing look: reached
    // only through the test runner's PlaybackTestAccess, not by the app.
    void setCurrentTrackForTest(const QString &format, const QString &sourceId);
    void setErrorMessage(const QString &message);
    void meterBuffer(const QAudioBuffer &buffer);
    // Levels back to zero and the meter's memory gone: nothing is
    // playing, or something else is about to.
    void clearLevels();
    int queueRowOf(const QString &sourceId) const;
    int playableRowFrom(int row, int step) const;
    struct Queue
    {
        QPointer<QAbstractItemModel> model;
        QString format;
        QString libraryPath;
        bool of(const QString &itsFormat, const QString &itsLibraryPath) const
        {
            return model && format == itsFormat && libraryPath == itsLibraryPath;
        }
    };
    // The list the loaded track is walked in: the one kept, else the one set.
    const Queue &followed() const;
    void listenTo(QAbstractItemModel *model);
    void dropQueue();
    void dropKeptQueue();
    void loadQueueRow(int row, bool startPlaying = true);
    QVariant queueValue(int row, const QByteArray &role) const;

    // The player, made the first time a track is loaded (gh#96). Making
    // a QMediaPlayer loads Qt's media backend, and on Windows that is the
    // FFmpeg plugin with 19 DLLs and 69 MB behind it, every one of which
    // Defender scans the first time it is loaded after an install. Made
    // with the controller, that came before the first window. Until there
    // is a player nothing is loaded, so nothing plays: duration, position
    // and playing read 0, 0 and false, and the transport does nothing.
    QMediaPlayer *player();
    QMediaPlayer *m_player = nullptr;
    QAudioOutput *m_audioOutput = nullptr;
    // Made with the player: keeps it past an MP3's cut first frame, where
    // its timeline is the decoder's (#109).
    infrastructure::audio::PlayerStartGuard *m_startGuard = nullptr;
    // Kept here, so it can be set (MPRIS, a test) before there is an
    // output to hand it to. 1.0 is QAudioOutput's own default.
    qreal m_volume = 1.0;
    // Owned through QObject parentage; null where Qt cannot deliver the
    // decoded audio (before 6.8) and until there is a player.
    QAudioBufferOutput *m_bufferOutput = nullptr;
    domain::AudioLevelMeter m_meter;
    domain::AudioLevels m_levels;
    int m_beatCount = 0;
    bool m_hasTrack = false;
    QString m_currentFormat;
    QString m_currentSourceId;
    QString m_currentLibraryPath;
    // The loaded audio's track in each library it was loaded or shown
    // from, one a library, the one played first: what finds its row in a
    // queue of any of them.
    struct LibraryTrack
    {
        QString format;
        QString libraryPath;
        QString sourceId;
    };
    std::vector<LibraryTrack> m_loadedAs;
    QString m_title;
    QString m_artist;
    double m_bpm = 0.0;
    QString m_musicKey;
    QString m_artworkPath;
    bool m_artworkIsFile = false;
    void wantArtworkFile();
    QString m_playerCoverFile;  // a URL; see writePlayerCover()
    QString m_fallbackArtworkPath;
    QVariantList m_waveform;
    QString m_waveformLook;
    // On the playback timeline: the page's list moved by m_cueShiftMs
    // (infrastructure/audio/playback_timeline.hpp), as are the beat
    // times below. 0 for anything but an MP3 with a readable lead-in.
    // The stick's alone, never the staged pads.
    QVariantList m_cues;
    double m_cueShiftMs = 0.0;
    // As setStagedPads() was given them.
    QVariantList m_stagedPads;
    // m_cues with those laid over them.
    QVariantList m_shownCues;
    // Either differs from what the last cuesChanged told.
    bool m_cuesUntold = false;
    // `stick` with the staged pads over them (layPads()), where the track loaded
    // can have any.
    QVariantList withStagedPads(const QVariantList &stick) const;
    // Sets both lists; tellOfCues() says so, once, if there is news.
    void takeStickCues(const QVariantList &cues);
    void tellOfCues();
    // How placeOnTimeline() came to that shift; nothing until it has. For
    // cuePositionAt().
    struct CueShiftFrom
    {
        bool corrected;  // MatchingPolicy::correctMp3CueTiming() then
        bool known;      // PlaybackShift::known
    };
    std::optional<CueShiftFrom> m_cueShiftFrom;
    Queue m_queue;
    Queue m_kept;  // see keepQueue(); its model is a child of this
    bool m_desktopMediaControls = false;
    bool m_libraryBusy = false;
    QStringList m_writePlaces;
    QStringList m_readRefusedPlaces;
    // The first of `places` the file or the library is on, or empty.
    static QString readRefusedPlaceOf(const QStringList &places, const QString &filePath, const QString &libraryPath);
    // Whether the track is on a stick a restore is replacing; says so
    // (loadRefusedByRestore) when it is.
    bool refusedByRestore(const QString &filePath, const QString &libraryPath);
    // Whether the library at `libraryPath` is being written now: every
    // library while libraryBusy, else one under writePlaces.
    bool libraryBusyAt(const QString &libraryPath) const;
    // A write has ended: what it may have changed is read again (see
    // setLibraryBusy() and setWritePlaces()). `loadedTrackWritten`: the
    // write was on the loaded track's library, so its row and its detail
    // are read again; rows and a pending analysis are read either way.
    void readAgainAfterWrite(bool loadedTrackWritten = true);
    int m_analysisRevision = 0;
    // load() ran while its library was being written: the loaded track's
    // analysis is read when that write ends (readAgainAfterWrite()).
    bool m_analysisPending = false;
    bool m_advanceWhenLibraryFree = false;
    bool m_buffersArrive = false;
    QObject *m_mpris = nullptr;
    QList<qreal> m_beatTimesMs;
    QList<int> m_beatNumbers;
    // The loaded track's grid as beatTicksAt() draws it: shifted onto the
    // playback timeline, and whether its rate is the library's.
    std::vector<domain::Beat> m_drawnBeats;
    bool m_drawnBeatsRateRecorded = true;
    // What those came from, without the detail: what a read after a write
    // is compared with.
    domain::TrackAnalysis m_loadedAnalysis;
    // The analysis file a rekordbox track's row names, "" when not known.
    std::string m_loadedAnalysisFile;
    // How far the loaded track's grid was moved onto the playback
    // timeline; its detail waveform moves with it.
    double m_beatShiftMs = 0.0;
    // detailWaveform for the track of m_detailSerial; m_loadedDetail is
    // what load() read of an Engine track's waveform, handed over as it
    // is when asked for. m_detailWanted: asked for, for this track.
    // m_detailStale: delivered before a write, shown until it is read again.
    QVariantMap m_detailWaveform;
    int m_detailSerial = -1;
    bool m_detailWanted = false;
    bool m_detailStale = false;
    domain::DetailWaveform m_loadedDetail;
    bool m_loadedDetailKept = false;
    static constexpr size_t MaximumKeptDetailColumns = 4096;
    int m_durationSerial = -1;
    // Set by beginPlayback() when a load begins, cleared by
    // markDurationKnown(): the length-0 refusal for a check that could
    // not run acts only on the first LoadedMedia after the load, not on
    // one after stop() or the end of a track (#226).
    bool m_firstLoadedMediaPending = false;
    // A seek made while the file still loads: the player drops it, so it
    // is made again once the file has loaded (#397). -1 for none.
    qint64 m_seekWhenLoadedMs = -1;
    // play() and togglePlay(), once there is something to start.
    void startPlaying();
    void markDurationKnown();
    // Reads the loaded track's analysis (waveform, beats, the detail kept
    // for the popup) into the m_ members, on the playback timeline.
    void readLoadedAnalysis();
    // Puts `analysis` in those members, the only place that does.
    void takeAnalysis(domain::TrackAnalysis &&analysis);
    void clearLoadedAnalysis();
    // What load() and switchSide() share. The library's words for the
    // track, its artwork settled to one that is there.
    void takeTrackInfo(const QString &format, const QString &libraryPath, const QString &sourceId,
                       const QString &filePath, const QString &title, const QString &artist,
                       const QString &artworkPath, const QString &fallbackArtworkPath, double bpm,
                       const QString &key);
    // The cues moved onto the playback timeline, and the analysis read
    // onto it (or left for the end of a write).
    void placeOnTimeline(const QVariantList &cues);
    // Whether load() of `filePath` would give the player the audio it has.
    bool isLoadedAudio(const QString &filePath) const;
    bool m_switchingSide = false;
    // `columns` as detailWaveform hands them over: three bytes a column.
    void setDetailWaveform(const QByteArray &columns, double msPerColumn, const QString &look, int serial);
    void dropDetailWaveform();
    // An audio file's detail as made from it, or that it could not be
    // made, for the file as it was when it was decoded: its size and
    // modification time are read in the worker, before the decode, so
    // that a file rewritten during it is never kept under its new time.
    struct AudioDetailEntry
    {
        QString path;
        qint64 size = -1;
        qint64 modifiedMs = 0;
        bool failed = false;
        QByteArray columns;
        double msPerColumn = 0.0;
    };
    // What the worker hands back, the columns already as bytes.
    struct DetailRead
    {
        QByteArray columns;
        double msPerColumn = 0.0;
        // domain::waveformLookName() of the detail's look.
        QString look;
        // Set where the worker decoded the audio file (or tried to):
        // what to keep in m_audioDetails, success or failure. Not set for
        // a decode of a damaged extract: the track extracts whole when it
        // is loaded again, and that decode must happen again (#226).
        std::shared_ptr<const AudioDetailEntry> decoded;
        // Whether the worker decoded the audio file at all, kept or not.
        bool audioDecoded = false;
    };
    AsyncRequest<DetailRead> m_detailRequest{this, nullptr};
    // The loaded track's row, read from the stick again once a write or an
    // undo on its library is over (#394), whichever page it came from: its
    // cues, analysis, tempo and key, in one read off the GUI thread. The
    // audio hears nothing of it, and only what differs is announced. What
    // cannot be read for certain leaves what the player has.
    struct LoadedRow
    {
        // Each left out where it is in doubt; the analysis' parts say so
        // themselves (TrackAnalysis::complete).
        std::optional<QVariantList> cues;
        std::optional<domain::TrackAnalysis> analysis;
        std::optional<double> bpm;
        std::optional<QString> key;
        std::string analysisFile;
    };
    static std::optional<LoadedRow> readRow(const QString &format, const std::string &libraryPath,
                                            const std::string &sourceId, const std::string &audioPath,
                                            const application::CancellationToken &cancel);
    AsyncRequest<std::optional<LoadedRow>> m_rowRequest{this, nullptr};
    // False when the loaded track has no row to read.
    bool readLoadedRowAgain();
    void takeLoadedRow(LoadedRow &&row);
    // The loaded track's audio file, for an Engine track's detail.
    QString m_currentFilePath;
    // Where the loaded track's audio is actually read from: the file
    // itself, or -- when it is only in a browsed backup's archive -- the
    // extract of it in the app's extracts folder (m_extractedAudioFile),
    // which is removed when the track changes, stops, or the controller
    // goes away (#226).
    QString m_playableFilePath;
    std::optional<std::filesystem::path> m_extractedAudioFile;
    // Extract paths whose removal failed (on Windows the player's decoder
    // may still hold the file open when the track changes): tried again
    // at the next track change and at quit, so the file does not stay
    // until the next start.
    std::vector<std::filesystem::path> m_extractRemovalsPending;
    // What load() asked for or a key pressed during the extract: whether
    // the track plays when it lands. Cleared once it plays.
    bool m_playWhenExtracted = false;
    void setPlayWhenExtracted(bool play);
    // The loaded track's extract failed the archive's CRC check but
    // unpacked: it plays, and the player bar warns about it (#226). Goes
    // when another track is loaded.
    bool m_damagedInBackup = false;
    void setDamagedInBackup(bool damaged);
    // Whether the loaded extract itself came out damaged: a fact about
    // the file that is loaded, held until that extract is dropped
    // (dropExtractedAudioFile), apart from the warning above -- a refusal
    // clears only the warning, so a decode of the damaged extract is not
    // kept under the intact entry's key when the same track loads again
    // (#226).
    bool m_loadedExtractDamaged = false;
    // The loaded track was refused (refuseDamagedExtract): nothing plays
    // and the queue does not move on from it. Goes with the extract.
    bool m_extractRefused = false;
    // Refuses the loaded track: the message it had before a damaged entry
    // was played, not a warning, and the player stopped with its source
    // cleared (queued: it may be called from the player's own signal).
    // Clears only the warning; m_loadedExtractDamaged stays until the
    // extract is dropped, so the popup's decode of it is not kept.
    void refuseDamagedExtract();
    // The player's error or InvalidMedia on a damaged extract with no
    // length, or the first LoadedMedia of a load of one that ended with a
    // length of 0 while the extract's own check could not run: refuses it
    // (refuseDamagedExtract) and returns true, so the player's own words do
    // not replace the refusal. In every build, and where no decoder could
    // check the extract this is the only refusal. A damaged extract that
    // loads with a length of 0 and no error is not refused when its check
    // found audio: a FLAC without total_samples plays (#226).
    bool refuseDamagedExtractIfUnplayable();
    // The extract as it lands: what the worker's decode check found in a
    // damaged one (only checked for damaged ones). Goes with the extract.
    struct LandedExtract;
    // What the check of the loaded extract found, kept until the extract
    // is dropped: the player's backstop refuses a load that ended with a
    // length of 0 only where the check could not run.
    ExtractDecode m_loadedExtractDecode = ExtractDecode::Decodes;
    // The files the running archive extract owns, shared with its worker
    // (infrastructure::local::BrowsedBackupExtractFlight):
    // dropExtractedAudioFile() removes whatever a cancel leaves
    // registered, so no extract outlives the cancel.
    std::shared_ptr<infrastructure::local::BrowsedBackupExtractFlight> m_extractFlight;
    // The archive extract of the loaded track, made off the GUI thread:
    // a big WAV or AIFF costs seconds to pull out of the archive, and
    // load() must not freeze on it. The result is dropped when the track
    // has changed by the time it lands.
    AsyncRequest<LandedExtract> m_extractRequest{this, [this] { emit extractingAudioChanged(); }};
    void startAudioExtract(const infrastructure::local::BrowsedBackupEntry &entry, bool startPlaying);
    void audioExtractFailed(const QString &message);
    // Sets the player's source to `playablePath` and starts or pauses it:
    // the one place playback actually begins, called from load() for a
    // file on disk and from the extract's result for an archive-only one.
    // startMs: the file's start (PlayerStartGuard), where it was read
    // already; else it is read here.
    void beginPlayback(const QString &playablePath, bool startPlaying, std::optional<qint64> startMs = std::nullopt);

    // ---- A track of a folder of this computer (#458) ----
    // What the look at a file, or for the next one that is there, found.
    struct FolderCheck
    {
        bool found = false;
        qint64 startMs = 0;
        QString sourceId;
    };
    // Apart from m_extractRequest: nothing is extracted, and the player bar
    // must not say so.
    AsyncRequest<FolderCheck> m_folderCheck{this, [] {}};
    std::function<bool(const std::string &filePath)> m_folderFileExists;
    // Set around loadQueueRow(): the way next() or previous() goes, and so
    // the way on from a file that is not there; 0 for a track picked by hand.
    int m_folderStep = 0;
    void startFolderCheck(const QString &filePath, bool startPlaying, int step);
    void stepOverMissingFiles(const QString &missingPath, int step);
    // What the file itself says of the track. The list may not have read it
    // yet, or never will (its page was left; the file was only online until
    // it was played), and the desktop's applet needs the cover as a file.
    struct FolderDetails
    {
        QString title;
        QString artist;
        bool hasArtwork = false;
        QString coverFile;
    };
    bool m_wantsArtworkFile = false;  // there is an applet to show it
    AsyncRequest<FolderDetails> m_folderDetails{this, [] {}};
    void readFolderDetails(const QString &filePath);
    // The loudness of a track from a folder, over its length: no library
    // has one, so it is made from the audio once the track is loaded, and
    // kept for the session for the last few files. Kept in memory only.
    // One file at a time: the loaded track's first, and then those of the
    // next two in the queue, to be there when their turn comes (#552).
    struct FolderWaveform
    {
        QString path;
        qint64 size = -1;
        qint64 modifiedMs = 0;
        std::vector<domain::WaveformColumn> columns;  // empty: not decoded, and not kept
        bool decoded = false;                         // just now, not found among those kept
    };
    static constexpr std::size_t MaximumFolderWaveforms = 50;
    FolderWaveformDecoder m_folderWaveformDecoder;
    std::list<FolderWaveform> m_folderWaveforms;  // the newest first
    int m_folderWaveformDecodes = 0;
    // Whether the player is short of data while that waveform is made:
    // looked at here twice a second, asked for in the worker.
    // One waveform is decoded at a time, the one given up included until it
    // has stopped.
    std::shared_ptr<std::timed_mutex> m_oneDecode = std::make_shared<std::timed_mutex>();
    std::shared_ptr<std::atomic<bool>> m_playerWaits = std::make_shared<std::atomic<bool>>(false);
    QTimer m_playerWatch;
    qint64 m_watchedPosition = -1;
    void watchPlayer();
    AsyncRequest<FolderWaveform> m_folderWaveform{this, [] {}};
    void makeFolderWaveform(const QString &filePath);
    void decodeFolderWaveform(const QString &filePath);
    // The loaded track goes, and with it what is being made for it.
    void endFolderWaveform();
    static constexpr qsizetype WaveformsAhead = 2;
    // Starts the first of those not made yet, and ends the one in hand when
    // the queue has other tracks next now.
    void prepareNextWaveforms();
    QTimer m_prepareSoon;
    QString m_waveformWantedFor;  // the loaded track's file, once it is with the player
    QString m_preparing;          // the file in hand, when it is one of the next
    QString m_loadingFile;        // while load() lets go of the last track
    QStringList m_notPrepared;    // since the track was loaded: these gave none
    std::function<bool(const std::string &filePath)> m_folderFileOnlineOnly;
    // The loaded track's own step, and whether it is to play once it can.
    int m_loadedFolderStep = 0;
    bool m_folderWantsPlay = false;
    // The files that would not play since the last one picked, or asked
    // for with next or previous: none of them is tried twice.
    QSet<QString> m_unplayable;
    // The track whose failure is being answered, by its serial.
    int m_folderFailureOf = -1;
    void folderFileFailed(const QString &message);
    void stepOverUnplayableFile();
    // The loaded track has no source yet; a play key pressed now counts
    // when it has.
    bool audioOnItsWay() const { return m_extractRequest.busy() || m_folderCheck.busy(); }
    // Removes a previous track's extract, if any: the player's source is
    // cleared first, so the file handle is released before the remove
    // (on Windows a remove of an open file fails). A path that still will
    // not go is kept in m_extractRemovalsPending and retried at the next
    // track change and at quit.
    void dropExtractedAudioFile();
    // Removes one extract file; a path that does not go is kept for the
    // next retry.
    void removeExtractFile(const std::filesystem::path &path);
    // Retries the removals kept in m_extractRemovalsPending.
    void retryPendingExtractRemovals();
    // Details made from audio files this session, most recently used
    // first, the last MaximumAudioDetails files: opening the popup on the
    // same track again does not decode it again, and a file that could
    // not be decoded is not tried (and waited for) again either. Three
    // bytes a column at 150 a second: about 160 KB for six minutes, 3.2
    // MB for a two-hour mix. The worker checks an entry against the file
    // (size and modification time) before using it; nothing is looked at
    // on the GUI thread.
    std::list<std::shared_ptr<const AudioDetailEntry>> m_audioDetails;
    static constexpr std::size_t MaximumAudioDetails = 4;
    std::shared_ptr<const AudioDetailEntry> audioDetailFor(const QString &filePath);
    void keepAudioDetail(std::shared_ptr<const AudioDetailEntry> entry);
    int m_audioDetailDecodes = 0;
    int m_trackSerial = 0;
    QString m_errorMessage;
    // One read of a track's analysis, for waveformFor() and
    // beatGridFor() alike. The beats are kept as they were read (16
    // bytes a beat) and made into a list only when asked for: a list of
    // maps is some 15 times that, and 300 tracks of 1300 beats each
    // would hold on to about 100 MB.
    struct CachedAnalysis
    {
        QVariantList waveform;
        std::vector<domain::Beat> beats;
        bool beatRateRecorded = true;
        // domain::waveformLookName() of the waveform's look.
        QString look;
    };
    CachedAnalysis cachedAnalysis(const QString &format, const QString &libraryPath, const QString &sourceId) const;
    // Keyed on format+libraryPath+sourceId (see waveformFor()'s own doc
    // comment) -- QCache owns the heap-allocated values it stores; 300
    // is comfortably more than a scrollable list ever has on screen or
    // recently scrolled past at once.
    mutable QCache<QString, CachedAnalysis> m_analysisCache{300};

    // The read copy of an Engine Library's m.db made off the GUI thread
    // for the rows that wait on it (#110; see cachedAnalysis()), once per
    // library at a time. A library whose copy could not be made is not
    // tried again until the next write ends, so its rows do not ask in a
    // loop; they stay empty, as during a write.
    void prepareReadCopy(const QString &engineLibraryPath) const;
    mutable std::set<QString> m_readCopiesPreparing;
    mutable std::set<QString> m_readCopiesFailed;

    // Every track's analysis-file path on a stick, from one pass over its
    // export.pdb, for as long as that export.pdb is unchanged. Without it
    // each waveform parsed the whole database to find one path: about 20
    // ms a track on a 1,400-track stick, on the UI thread, so opening a
    // list of waveform cards (Library Health's Cues at 0:00) froze for as
    // long as it took to fill the screen, and scrolling stuttered row by
    // row. Keyed on the PIONEER folder; see anlzIndexFor() for when an
    // entry is rebuilt.
    struct AnlzIndexEntry
    {
        std::filesystem::file_time_type modified;
        std::uintmax_t size = 0;
        std::shared_ptr<const infrastructure::rekordbox::AnlzPathIndex> index;
    };
    std::shared_ptr<const infrastructure::rekordbox::AnlzPathIndex> anlzIndexFor(const QString &pioneerRoot) const;
    mutable std::map<QString, AnlzIndexEntry> m_anlzIndexes;
};

}  // namespace seabass::gui
