// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QFuture>
#include <QFutureWatcher>
#include <QObject>
#include <QPointer>
#include <QQmlEngine>
#include <QString>
#include <QStringList>
#include <QUrl>
#include <QVariantMap>

#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <vector>

#include "application/ports/cancellation_token.hpp"
#include "gui/edit/playlist_import_look.hpp"
#include "gui/edit/track_import_prepare.hpp"
#include "gui/edit/track_reanalysis_prepare.hpp"
#include "infrastructure/backup/stick_write_lock.hpp"
#include "infrastructure/track_import/stick_import_marks.hpp"
#include "infrastructure/track_import/copy_ahead.hpp"
#include "gui/playlist_import_model.hpp"

namespace seabass::gui
{

class LibraryEditSession;

// Browse's track import (experimental): audio files and folders from the
// computer, dropped on a playlist or picked from its menu, staged into
// the stick's edit session as one batch. The page's Save copies each
// file to the stick and gives it a row in every library the stick has,
// and its place in the playlist.
//
// What is offered is read, planned and rehearsed off the GUI thread
// (prepareTrackImport); `busy` meanwhile. Then `lastResult` says what is
// staged and what was left out and why, and resultReady() is emitted.
//
// A second offer for the playlist of a batch that waits joins it: both
// are prepared again as one batch, which takes the place of the one
// that waits when it is ready (a cancel leaves that one as it was). An
// offer for another playlist waits for the save.
//
// One batch at a time, into a session with nothing else staged: the
// batch is checked against the stick as it is (which playlist exists,
// what export.pdb still has room for), and edits staged before it would
// make that another stick by the time the save reaches the imports.
//
// An offer made while a save of the stick writes, or while another offer
// is prepared, waits in `queue` instead of being refused: each is
// prepared, in order, once nothing is prepared or written and nothing
// waits for Save, so there is still one writer and one batch. The person
// may take one out (dropQueued()). A copy that fails or is cancelled, or
// an offer of the queue that cannot be staged, stops the queue
// (`queuePaused`), and errorMessage names what still waits; resumeQueue()
// starts it again.
//
// An offer that waits in the queue stays as it was offered: a later
// offer for the same playlist does not join it (each is its own turn,
// started with nothing staged, so what the person dropped is what they
// see go in, in order, and taking one out takes no other). The next offer
// starts only once the last one's result is closed (resultClosed()) if
// that result still asks something or says something was left out
// (possible duplicates, files not imported, nothing staged): otherwise
// the next result would replace it. An offer whose stick read met a
// save goes back to the front of the queue without a word. A pulled
// stick, a switched session or Experimental switched off drops the
// queue, and errorMessage names what was not imported.
//
// Analyse again (analyseAgain()): the tracks of a playlist, or of the
// whole library ("All tracks", an empty playlist), or one track from its
// row's menu (analyseTrackAgain()), analysed by Seabass
// from their audio on the stick, one ReanalyseTrackChange staged
// per track that took it. It runs where the import does (`busy`, the same
// progress, the same cancel; never both at once) and stages beside what
// waits, since it plans nothing against the stick's rows: a track staged
// again replaces its earlier change.
class TrackImportController : public QObject
{
    Q_OBJECT
    QML_ELEMENT
    Q_PROPERTY(bool busy READ busy NOTIFY busyChanged)
    // The playlist files of an offer, before it is imported (#461):
    // lookForPlaylists() fills the model, off the GUI thread.
    Q_PROPERTY(seabass::gui::PlaylistImportModel *playlistImport READ playlistImport CONSTANT)
    Q_PROPERTY(bool lookingForPlaylists READ lookingForPlaylists NOTIFY lookingForPlaylistsChanged)
    // While busy: the step in hand ("stick", "files", "check", "analysis"; "" when
    // idle), how many of its files are done of how many (total 0: the
    // step cannot count ahead), and the file in hand by its name.
    Q_PROPERTY(QString progressStep READ progressStep NOTIFY progressChanged)
    Q_PROPERTY(int progressDone READ progressDone NOTIFY progressChanged)
    Q_PROPERTY(int progressTotal READ progressTotal NOTIFY progressChanged)
    Q_PROPERTY(QString progressFile READ progressFile NOTIFY progressChanged)
    // Every file in hand now, by name: several while tracks are analysed.
    Q_PROPERTY(QStringList progressFiles READ progressFiles NOTIFY progressChanged)
    // The whole run on one bar, 0 to 1, from the offer (or Analyse again)
    // to what is staged: each step a stretch of it as long as its work
    // (ImportBar), never going back while busy, 1 when the work is done.
    Q_PROPERTY(double progressFraction READ progressFraction NOTIFY progressChanged)
    // The run's work is counted and the bar has its plan: until then (the
    // stick being read, the offered folders walked) how far it is cannot
    // be told, and progressFraction stays 0. Once true it stays so until
    // the run ends.
    Q_PROPERTY(bool progressPlanned READ progressPlanned NOTIFY progressChanged)
    Q_PROPERTY(QString errorMessage READ errorMessage NOTIFY errorMessageChanged)
    // What errorMessage is of: "import" (importFiles(), the possible
    // duplicates, "Don't import") or "reanalysis" (Analyse again), so the
    // page heads it as what did not happen.
    Q_PROPERTY(QString errorSource READ errorSource NOTIFY errorMessageChanged)
    // Bumps whenever what is staged changes, so QML re-reads the queries.
    Q_PROPERTY(int pendingRevision READ pendingRevision NOTIFY pendingChanged)
    // How many tracks are staged to be imported.
    Q_PROPERTY(int stagedCount READ stagedCount NOTIFY pendingChanged)
    // An import waits for Save, new tracks or only the stick's own ones
    // put into playlists (#461): the next offer joins it.
    Q_PROPERTY(bool importWaiting READ importWaiting NOTIFY pendingChanged)
    // The playlist the staged batch goes into ("" for none), and whether
    // the save makes it.
    Q_PROPERTY(QString stagedPlaylist READ stagedPlaylist NOTIFY pendingChanged)
    Q_PROPERTY(bool stagedPlaylistIsNew READ stagedPlaylistIsNew NOTIFY pendingChanged)
    // The staged batch as the track list shows it until Save, read from
    // the changes the save will apply, in their order: {revision (another
    // number each time it changes, in this run never the same twice),
    // playlist ("" for none), isNew, atIndex (where the save moves the
    // run in the playlist, -1 for its end), rows: [{changeId, existing,
    // filePath, title, artist, album, durationSeconds, bpm, key,
    // artworkPath, bitrate}], landed: [the same]}. A row is one track: a
    // new one (existing false: its import's change id, the file where
    // the save puts it on the stick, what its tags and its analysis say,
    // its cover as the path of a small JPEG in the app's cache folder, or
    // "") or one the stick has, which the batch puts into the playlist
    // (existing true: its playlist entry's change id and its file on the
    // stick). `landed`: the rows the last save wrote, until the page has
    // read the stick again (releaseLanded()), the next batch is staged
    // or the session discarded.
    Q_PROPERTY(QVariantMap stagedImport READ stagedImport NOTIFY stagedImportChanged)
    // What the last import asked for came to, as {staged, addedToPlaylist
    // (tracks the stick already has, staged to go into the playlist),
    // analysed and withGrid (of the staged tracks: how many Seabass
    // analysed, and how many of those got a beat grid), followedGrids
    // (the names of those whose grid follows a moving tempo), megabytes,
    // playlist, playlistIsNew, note, notImported: [{name, why, onStick,
    // noRoom, needBytes}], noRoom (as the property below, when some files
    // did not fit and the person said to import what fits),
    // possibleDuplicates, damagedTracks: [{name, why}], damagedNote,
    // unanalysedTracks: [{name, why, againMayHelp, againCannotHelp}] (the
    // staged tracks that go on without a beat grid from the analysis,
    // ImportTrackChange::notAnalysed, whether analysing again may help, and
    // where it cannot, why not: NotAnalysedWhy)}:
    // `staged` tracks are in the session, the `notImported` ones are not,
    // `possibleDuplicates` of those may be asked for all the same
    // (importPossibleDuplicates), `unanalysedTracks` analysed again
    // (analyseUnanalysedAgain).
    Q_PROPERTY(QVariantMap lastResult READ lastResult NOTIFY resultReady)
    // Asked before an import onto a stick that has no room for every file
    // (noRoomAsked()): {fit, left (tracks to copy that fit and that do
    // not, of what was just offered, not of a batch it joins), onStick
    // (tracks of the stick it adds to the playlist), needBytes (what the
    // ones left out need), roomLeftBytes (the room once the ones that fit
    // are on the stick, the reserve for saving the libraries not counted
    // as room), reserveBytes, anythingFits (importWhatFits() would stage
    // something)}. Empty when
    // nothing is asked. Nothing of that offer is staged or copied until
    // the answer.
    Q_PROPERTY(QVariantMap noRoom READ noRoom NOTIFY noRoomChanged)
    // While Analyse again runs: the playlist it analyses; "" otherwise,
    // and while an import is prepared. For the whole library (All tracks)
    // it is "" while it runs too; reanalysingAllTracks tells that apart.
    // For one track it is "" as well; reanalysingTrack names it.
    Q_PROPERTY(QString reanalysingPlaylist READ reanalysingPlaylist NOTIFY busyChanged)
    // While Analyse again runs for the whole library (All tracks, an empty
    // playlist): true then, false for a playlist's or a track's run and
    // when idle.
    Q_PROPERTY(bool reanalysingAllTracks READ reanalysingAllTracks NOTIFY busyChanged)
    // While Analyse again runs for one track (analyseTrackAgain()): its
    // file's name; "" otherwise.
    Q_PROPERTY(QString reanalysingTrack READ reanalysingTrack NOTIFY busyChanged)
    // What the last Analyse again came to: {playlist (what
    // dropReanalysis() takes back the run by, on its own: a key, never
    // shown; playlistReanalysisKey() for a playlist, "" for the whole
    // library, trackReanalysisKey() for one track), track (for one
    // track its file's name, "" otherwise), analysed (tracks
    // staged with a new analysis), leftAlone (tracks left as they are),
    // leftAloneTracks ([{name, why}], the same tracks with the reason),
    // cueTracks (tracks with cues on the old grid that would move),
    // cuesToMove (how many), of those autoCueTracks and autoCues (the
    // tracks whose cues follow the new grid on their own, all moves under
    // cueFollowThresholdMs, and their cues) and askedCueTracks and
    // askedCues (the rest, waiting for the person's choice),
    // cueFollowThresholdMs (the threshold the run used), gridChangedTooMuch
    // (tracks whose grid changed too much to carry cues), all of that run
    // only}.
    Q_PROPERTY(QVariantMap lastReanalysis READ lastReanalysis NOTIFY reanalysisReady)
    // Cue moves all under this many ms need no asking: the track's switch
    // starts on. From the settings (CueFollowThresholdKey); 0 to 100, 0
    // asks about every track. Set by applyCueThreshold().
    Q_PROPERTY(int cueFollowThresholdMs READ cueFollowThresholdMs NOTIFY cueFollowThresholdChanged)
    // A save is writing to the stick: the review's switches cannot change
    // until it has finished (setMoveCues() and the others refuse).
    Q_PROPERTY(bool saveWriting READ saveWriting NOTIFY saveWritingChanged)
    // Everything the session has staged is this controller's: an import
    // (with its playlist) or new analyses, nothing else. Its Save copies
    // in the background (LibraryEditSession::saveInBackground), with the
    // progress in the page's import panel rather than the modal dialog.
    Q_PROPERTY(bool savesInBackground READ savesInBackground NOTIFY copyChanged)
    // Such a save is running now.
    Q_PROPERTY(bool copying READ copying NOTIFY copyChanged)
    // What it does now, in one line for the panel: "Copying track 3 of
    // 12 to USB Stick X", the undo copy before, the commit after, or what
    // the save waits for (a pulled stick).
    Q_PROPERTY(QString copyText READ copyText NOTIFY copyChanged)
    // How many tracks that save copies (or writes a new analysis for): the
    // page's "Imported 12 tracks" once it has landed.
    Q_PROPERTY(int copyTrackCount READ copyTrackCount NOTIFY copyChanged)
    // Of copyTrackCount, the tracks whose new analysis is written (the
    // rest are imported).
    Q_PROPERTY(int copyAnalysisCount READ copyAnalysisCount NOTIFY copyChanged)
    // Why an edit is not taken while it runs, for the greyed out items:
    // empty when nothing is copied.
    Q_PROPERTY(QString copyRefusal READ copyRefusal NOTIFY copyChanged)
    // The review of the cues on the old grid: one entry per track whose
    // Analyse again change still waits and whose cues would move, of this
    // run and earlier ones: {id, title (with the artist),
    // oldBpm, newBpm, moveCues (as the list was made: movesCues() says it
    // now), largestMoveMs (the largest move of its cues, a loop's end
    // too, as an amount and as stored in whole ms, the larger: what the
    // threshold is compared with, application::largestCueMoveMs()),
    // offBeat, rows: [{label, name, color, isLoop, oldText, newText,
    // diffMs (the start's move the same way, cut to whole ms, with its
    // sign: never more than largestMoveMs, never less than the stored move),
    // oldEndText, newEndText, strip: {spanMs, columns: [{low, mid, high}],
    // oldBeats, newBeats, oldCueMs, newCueMs, oldEndMs, newEndMs}}]}, the
    // strip's times in ms from its start, all on one timeline.
    Q_PROPERTY(QVariantList cueReview READ cueReview NOTIFY cueReviewChanged)
    // The titles of the tracks whose grid changed too much to carry cues.
    Q_PROPERTY(QStringList cueReviewTooDifferent READ cueReviewTooDifferent NOTIFY cueReviewChanged)
    // Experimental features are switched on (Preferences): Browse binds
    // it. Off, nothing new is staged: importFiles(),
    // importPossibleDuplicates() and analyseAgain() refuse, and what was
    // being prepared when it went off is not staged. What waits already
    // stays staged, for the person to save or take back.
    // The offers waiting their turn, first first: {id (for dropQueued()),
    // name (the offered file or folder, "X and 2 more" for several),
    // playlist ("" for none)}.
    Q_PROPERTY(QVariantList queue READ queue NOTIFY queueChanged)
    // The queue stopped at a failed or cancelled copy or offer: nothing of
    // it starts until resumeQueue().
    Q_PROPERTY(bool queuePaused READ queuePaused NOTIFY queueChanged)
    // The last offer's result has something to answer or to read
    // (possible duplicates, files not imported, nothing staged): the
    // queue waits until the page has closed it (resultClosed()).
    Q_PROPERTY(bool queueWaitsForResult READ queueWaitsForResult NOTIFY queueChanged)
    Q_PROPERTY(bool experimentalEnabled READ experimentalEnabled WRITE setExperimentalEnabled NOTIFY
                   experimentalEnabledChanged)
    // Import now: the files of the offer being prepared can be copied to
    // the stick while their analysis runs (importNow()), and saved with
    // it in one save as soon as it is done, without a Save to press.
    // True once the offer has its plan, while nothing else waits for Save
    // or writes to the stick.
    Q_PROPERTY(bool canImportNow READ canImportNow NOTIFY aheadChanged)
    // How many files importNow() copies: the tracks the plan imports.
    Q_PROPERTY(int importNowCount READ importNowCount NOTIFY aheadChanged)
    // importNow() was pressed and its files are being copied, or wait on
    // the stick for the save that takes them.
    Q_PROPERTY(bool copyingAhead READ copyingAhead NOTIFY aheadChanged)
    // Of those, how many are on the stick, copied whole and checked.
    Q_PROPERTY(int aheadOnStick READ aheadOnStick NOTIFY aheadChanged)
    Q_PROPERTY(int aheadTotal READ aheadTotal NOTIFY aheadChanged)
    // The tracks copied ahead are written out, or wait on the stick, with
    // its write lock held, until the result's possible duplicates are
    // answered: the result says so.
    Q_PROPERTY(bool aheadAwaitingAnswer READ aheadAwaitingAnswer NOTIFY aheadChanged)
    // Of that, the part where they are still written out: the result opens
    // before it ends, and until then nothing waits on the stick yet.
    Q_PROPERTY(bool aheadFlushing READ aheadFlushing NOTIFY aheadChanged)
    // Save was pressed while the tracks are copied ahead: it runs as soon
    // as the analysis is done, and the progress says so.
    Q_PROPERTY(bool aheadSaveAsked READ aheadSaveAsked NOTIFY aheadChanged)
    // The save that takes the tracks copied ahead is writing: nothing is
    // left for Save to do with them, and the result says so.
    Q_PROPERTY(bool aheadSaving READ aheadSaving NOTIFY aheadChanged)

public:
    explicit TrackImportController(QObject *parent = nullptr);
    ~TrackImportController() override;

    bool busy() const { return m_busy; }
    QString progressStep() const { return m_progressStep; }
    int progressDone() const { return m_progressDone; }
    int progressTotal() const { return m_progressTotal; }
    QString progressFile() const { return m_progressFile; }
    QStringList progressFiles() const { return m_progressFiles; }
    double progressFraction() const { return m_progressFraction; }
    bool progressPlanned() const { return m_progressPlanned; }
    QString errorMessage() const { return m_errorMessage; }
    QString errorSource() const { return m_errorSource; }
    QVariantMap stagedImport() const { return m_stagedImport; }
    int pendingRevision() const { return m_pendingRevision; }
    int stagedCount() const { return m_stagedTracks; }
    bool importWaiting() const { return !m_staged.empty(); }
    QString stagedPlaylist() const { return !m_staged.empty() ? m_stagedPlaylist : QString(); }
    bool stagedPlaylistIsNew() const { return !m_staged.empty() && m_stagedPlaylistIsNew; }
    QVariantMap lastResult() const { return m_lastResult; }
    QString reanalysingPlaylist() const { return m_reanalysingPlaylist; }
    bool reanalysingAllTracks() const
    {
        return m_reanalysisRunning && m_reanalysingPlaylist.isEmpty() && m_reanalysingTrack.isEmpty();
    }
    QString reanalysingTrack() const;
    QVariantMap lastReanalysis() const { return m_lastReanalysis; }
    int cueFollowThresholdMs() const;
    bool saveWriting() const;
    bool savesInBackground() const;
    bool copying() const;
    QString copyText() const;
    int copyTrackCount() const;
    // Every staged import is a file taken where it is on the stick, so the
    // save copies nothing (#494).
    bool copiesNothing() const;
    int copyAnalysisCount() const;
    QString copyRefusal() const;
    // The panel's Cancel while a background save copies: the save stops at
    // its next consistent point, as the dialog's Cancel does.
    Q_INVOKABLE void cancelCopy();
    QVariantList cueReview() const;
    QStringList cueReviewTooDifferent() const;
    bool experimentalEnabled() const { return m_experimentalEnabled; }
    void setExperimentalEnabled(bool enabled);
    QVariantList queue() const;
    bool queuePaused() const { return m_queuePaused; }
    bool queueWaitsForResult() const { return m_resultOpen && !m_queue.empty(); }
    // The page has closed the last offer's result (resultReady()): the
    // queue goes on.
    Q_INVOKABLE void resultClosed();
    QVariantMap noRoom() const { return m_noRoom; }
    // The answers to noRoom: the offer prepared again, importing what
    // fits (false, with errorMessage, when it cannot start), or nothing
    // of it imported, the session as it was. Either lets the queue go on.
    Q_INVOKABLE bool importWhatFits();
    Q_INVOKABLE void importNothing();
    // Takes the offer `id` out of the queue; false for one it does not hold
    // (started already, or taken out).
    Q_INVOKABLE bool dropQueued(int id);
    // Starts a stopped queue again.
    Q_INVOKABLE void resumeQueue();

    bool canImportNow() const;
    // Why the copy ahead may not run now: a full stick backup or a restore
    // has the stick (#342). Empty otherwise.
    QString stickJobRefusal() const;
    int importNowCount() const
    {
        return static_cast<int>(m_aheadPlan.size());
    }
    // From Import now until its files are flushed, before their save.
    bool copyingAhead() const
    {
        return m_ahead != nullptr && (m_keep || m_aheadFlushing);
    }
    int aheadOnStick() const
    {
        return m_aheadOnStick;
    }
    bool aheadAwaitingAnswer() const
    {
        return m_ahead != nullptr && (m_aheadAwaiting || m_aheadFlushing);
    }
    bool aheadFlushing() const
    {
        return m_ahead != nullptr && m_aheadFlushing;
    }
    bool aheadSaveAsked() const
    {
        return m_ahead != nullptr && m_aheadSaveAsked;
    }
    bool aheadSaving() const
    {
        return m_aheadSaving;
    }
    int aheadTotal() const
    {
        return m_ahead ? static_cast<int>(m_aheadFiles.size()) : 0;
    }
    // Starts copying the offer's files to the stick while the analysis
    // runs, the stick's write lock held from now until the save that
    // takes them has ended, or they are taken off again: the import is
    // then saved as soon as it is prepared. False, with errorMessage,
    // when it cannot start.
    Q_INVOKABLE bool importNow();

    // The analysis an import and Analyse again run on each file, in place
    // of the app's own (analyseForImport): for a test that needs one that
    // takes its time. Null puts the app's back.
    void setAnalyserForTesting(ImportAnalyser analyser) { m_analyserForTesting = std::move(analyser); }
    // Runs on the flush's thread once the copy ahead has ended, before
    // the stick is flushed: for a test that holds the flush, or (a
    // non-empty answer) has it fail with those words. Null: none.
    void setAheadFlushForTesting(std::function<std::string()> hook) { m_aheadFlushForTesting = std::move(hook); }
    // Runs on the thread that takes a copy ahead off the stick, before it
    // does, the stick's write lock still held: for a test that holds it
    // there. Null: none.
    void setAheadRemoveForTesting(std::function<void()> hook) { m_aheadRemoveForTesting = std::move(hook); }
    // The stick's room for tracks (its free bytes less the reserve) the
    // next offers are planned with, in place of what the filesystem
    // says: for a test. Unset: the filesystem's.
    void setRoomForTracksForTesting(std::optional<std::uint64_t> bytes) { m_roomForTracksForTesting = bytes; }
    // Changes the options of the next copy ahead (its free room asked of
    // a stick that fills up, or stops answering): for a test. Null: none.
    void setCopyAheadOptionsForTesting(std::function<void(infrastructure::track_import::CopyAhead::Options &)> hook)
    {
        m_aheadOptionsForTesting = std::move(hook);
    }

    // Offers `files` (local files and folders, as urls or paths) for
    // import onto the stick whose PIONEER folder is rekordboxPath and
    // Engine Library folder enginePath (either may be empty). `playlist`:
    // the playlist they go into, "" for none; `create`: the save makes it
    // (a name, at the top level); `atIndex`: where the first goes in it,
    // from 0, below 0 for the end. `titles`: the playlist's from the top
    // level down, where the page knows them: which one it is when two read
    // the same (#324). False, with errorMessage, for an offer refused at
    // once.
    Q_INVOKABLE bool importFiles(const QString &rekordboxPath, const QString &enginePath, const QVariantList &files,
                                 const QString &playlist = QString(), bool create = false, int atIndex = -1,
                                 const QStringList &titles = {});
    // As importFiles(), into `playlist` made by the save in every library
    // that lacks it (ImportPlaylist::createWhereMissing), for Browse's
    // Own Recordings: a playlist the person did not name, which a library
    // may be without. While an import into it waits, these files join it
    // before the waiting ones, which follow them (the files added last come
    // first), at the batch's place: one of their own is refused, as the
    // run has one place and the batch's rows stay where they are shown.
    Q_INVOKABLE bool importMakingPlaylistWhereMissing(const QString &rekordboxPath, const QString &enginePath,
                                                      const QVariantList &files, const QString &playlist,
                                                      int atIndex = -1);
    // The last offer again, its possible duplicates imported too. The
    // batch staged from it waits until the new one is ready and takes its
    // place then; an offer refused or cancelled leaves it as it was.
    Q_INVOKABLE bool importPossibleDuplicates();
    // Analyse again, for the staged tracks that would go onto the stick
    // without a beat grid and that analysing again may help (lastResult's
    // unanalysedTracks with againMayHelp): the last offer prepared again,
    // every other track keeping the analysis or the reason it has, and
    // the result told again. Before the save, so the analysis goes into
    // every library with the track, as the import writes it. False, with
    // errorMessage, where no such track waits.
    Q_INVOKABLE bool analyseUnanalysedAgain();
    // Stops the preparing of an offer; nothing of it is staged.
    Q_INVOKABLE void cancel();
    // Looks for playlist files in what is offered (lookForPlaylists() in
    // playlist_import_look.hpp) and fills playlistImport; reads only.
    // False, with errorMessage, when nothing offered is a file here or
    // importing is not allowed now; playlistLookFinished() when done.
    Q_INVOKABLE bool lookForPlaylists(const QString &rekordboxPath, const QString &enginePath,
                                      const QVariantList &files);
    // The look stops, and the model is left empty.
    Q_INVOKABLE void cancelPlaylistLook();
    // "Import with Playlists" (#461): imports what the look in the model
    // was of, with the ticked members from outside its folders, and makes
    // or adds to each ticked playlist as answered (importRequestWithPlaylists()).
    // False, with errorMessage, without a look, while a clash is not
    // answered, or on another stick; otherwise as importFiles(). "Tracks
    // Only" is importFiles() with the same files.
    Q_INVOKABLE bool importWithPlaylists();
    PlaylistImportModel *playlistImport() { return &m_playlistImport; }
    // For tests: called on the look's worker, with its token, before it
    // reads anything (a case holds it there); and the identity of the stick
    // a library path is on (EditSessionRegistry::libraryIdForPath unset).
    void setPlaylistLookHookForTesting(std::function<void(const application::CancellationToken &)> hook)
    {
        m_lookHookForTesting = std::move(hook);
    }
    void setStickIdForTesting(std::function<QString(const QString &)> idOf) { m_stickIdForTesting = std::move(idOf); }
    bool lookingForPlaylists() const { return m_lookingForPlaylists; }
    // Takes the staged batch back.
    Q_INVOKABLE void dropStaged();
    // "Don't import" for one row of stagedImport, by its changeId: a new
    // track's import goes with its playlist entry (one unit), a track of
    // the stick's loses its entry, and the rest of the batch stays as it
    // will be saved: the move of the run to its place without it, the
    // playlist the save makes tied to the next import. The last row of a
    // batch takes the batch back whole (dropStaged()), the playlist it
    // would make included. The file is not offered again when the batch
    // is prepared again (ImportRequest::leftOutByPerson). False, nothing
    // changed, for an id the batch does not have, and while a save is
    // writing.
    Q_INVOKABLE bool dropStagedTrack(const QString &changeId);
    // The same for several rows, in one step: what the batch has of them
    // goes, false when that is none.
    Q_INVOKABLE bool dropStagedTracks(const QStringList &changeIds);
    // The page has read the stick again since the last save (or could
    // not): the rows that save wrote are the stick's own now, or gone,
    // and stagedImport's `landed` is emptied, their covers deleted.
    Q_INVOKABLE void releaseLanded();
    // By how many tracks `playlist` grows at Save; "" for the library
    // ("All tracks"): by the new tracks.
    Q_INVOKABLE int trackCountChange(const QString &playlist) const;
    // A name to propose for a new playlist made of `files`: the folder's
    // own when one folder was offered, "" otherwise.
    Q_INVOKABLE QString suggestedPlaylistName(const QVariantList &files) const;
    // Analyse again: every track of `playlist` (its path, as the libraries
    // name it) analysed from its audio file on the stick, and a new
    // analysis staged for each that took one. `playlist` "" analyses the
    // whole library (Browse's "All tracks"), each track once however many
    // playlists hold it. False, with errorMessage, for a request refused
    // at once. `titles`, here and below: the playlist's from the top level
    // down, which tell it from another of the same path (#324).
    Q_INVOKABLE bool analyseAgain(const QString &rekordboxPath, const QString &enginePath, const QString &playlist,
                                  const QStringList &titles = {});
    // Analyse again for one track, from its row's menu: `filePath` is its
    // audio file as the rows name it, and every row of that file in every
    // library is the track. The same run, refusals, result and change as
    // a playlist's; its changes are kept, for reanalysisCount() and
    // dropReanalysis(), under trackReanalysisKey(filePath). False, with
    // errorMessage, for a request refused at once (a row with no file).
    Q_INVOKABLE bool analyseTrackAgain(const QString &rekordboxPath, const QString &enginePath, const QString &filePath);
    // What one track's Analyse again is kept under, in place of a
    // playlist: no playlist's name starts with a control character.
    static QString trackReanalysisKey(const QString &filePath);
    // And a playlist's: its titles, also behind a control character, or its
    // path where they are not given.
    static QString playlistReanalysisKey(const QString &playlist, const QStringList &titles);
    // Analyses the tracks the last run left out only because an analysis
    // file of theirs cannot be read (lastReanalysis.unreadableTracks), and
    // makes those files new: to be called once the person has agreed. The
    // changes are kept under the last run's key. False when there are none
    // or it cannot start, with errorMessage as analyseAgain().
    Q_INVOKABLE bool replaceUnreadableAnalyses();
    // Analyses these audio files again, wherever they are listed, as Library
    // Health's check found their analysis files broken (#363). One with a
    // file that cannot be read is left out until replaceUnreadableAnalyses().
    Q_INVOKABLE bool repairAnalyses(const QString &rekordboxPath, const QString &enginePath, const QStringList &files);
    // Takes back the new analyses staged from `playlist` ("" for the whole
    // library's).
    Q_INVOKABLE void dropReanalysis(const QString &playlist, const QStringList &titles = {});
    // How many tracks of `playlist` wait for Save with a new analysis (""
    // for the whole library's).
    Q_INVOKABLE int reanalysisCount(const QString &playlist, const QStringList &titles = {}) const;
    // Whether the save moves the cues of the track whose change is
    // `changeId` onto its new grid; all of the review's at once. Each is
    // the person's choice for the track (or for every track), which the
    // threshold leaves alone from then on. Refused (false, nothing
    // changed) while a save is writing: the save reads each switch at its
    // own change.
    Q_INVOKABLE bool setMoveCues(const QString &changeId, bool move);
    Q_INVOKABLE bool setMoveCuesForAll(bool move);
    // Whether the save moves the cues of the track whose change is
    // `changeId`, as it is now.
    Q_INVOKABLE bool movesCues(const QString &changeId) const;
    // `ms` (0 to 100) as the threshold from now on, kept in the settings,
    // and applied to every track of the review whose switch the person
    // has not set (setMoveCues(), setMoveCuesForAll()): those whose
    // largest move is under it switched on, the rest off. Like
    // setMoveCuesForAll(), each switch that turns is told by
    // moveCuesChanged(), and the list is not made again. Returns how many
    // tracks kept a choice made by hand that the threshold would have
    // turned; -1, with nothing changed, while a save is writing.
    Q_INVOKABLE int applyCueThreshold(int ms);
    // The audio file extensions a file dialog should offer, as
    // "*.mp3 *.flac ...".
    Q_INVOKABLE QString fileDialogFilter() const;

signals:
    void busyChanged();
    void lookingForPlaylistsChanged();
    void playlistLookFinished();
    void progressChanged();
    void errorMessageChanged();
    void pendingChanged();
    void stagedImportChanged();
    void resultReady();
    // Tracks taken out of the waiting import (dropStagedTrack()) left the
    // folder's playlists `playlists` with none of theirs: not made, said in
    // `note`. The import's result is not opened again for it.
    void playlistsTakenBack(const QStringList &playlists, const QString &note);
    // An offer stopped to ask: not every file fits (noRoom).
    void noRoomAsked();
    void noRoomChanged();
    // Analyse again has staged what it could (lastReanalysis).
    void reanalysisReady();
    void cueReviewChanged();
    // One track's choice changed (setMoveCues(), setMoveCuesForAll()): the
    // review updates that switch alone, not the whole list.
    void moveCuesChanged(const QString &changeId, bool move);
    void cueFollowThresholdChanged();
    void saveWritingChanged();
    void copyChanged();
    // A save wrote at least one imported track: the page should rescan.
    void tracksImported();
    void experimentalEnabledChanged();
    void queueChanged();
    void aheadChanged();

private:
    bool attachSession(const QString &rekordboxPath, const QString &enginePath);
    // Analyse again for `playlist`, or for the one track `filePath` when
    // it is not empty.
    bool startReanalysis(const QString &rekordboxPath, const QString &enginePath, const QString &playlist,
                         const std::vector<std::string> &titles,
                         const QString &filePath,
                         const std::set<std::string> &onlyFiles = {}, bool replaceUnreadable = false);
    // `replacesStaged`: the request is the staged batch's own offer, to
    // be prepared again as it is (importPossibleDuplicates()).
    // `joinsFirst`: joining the batch that waits, the request's files go
    // before its files, at its place; a request naming another is refused.
    // `fromQueue`: the queue's head, which does not wait behind the rest.
    bool start(ImportRequest request, bool replacesStaged = false, bool joinsFirst = false, bool fromQueue = false);
    // The offer waits in the queue rather than starting now: a save of
    // its stick writes, another offer is prepared, the last one's result
    // is still open with nothing waiting for Save, or others wait.
    bool shouldQueue(const ImportRequest &request) const;
    // Starts the queue's head when nothing is prepared or written and
    // nothing waits for Save; pumpSoon() does it from the event loop, once
    // the session has settled.
    void pumpQueue();
    void pumpSoon();
    // Stops the queue, `why` and what still waits in errorMessage.
    void stopQueue(const QString &why);
    // Drops the queue, `why` and what was dropped in errorMessage.
    void clearQueue(const QString &why, const QString &next = {});
    // Says `names` were waiting and are not imported, `why` first.
    void sayNotImported(const QString &why, const QStringList &names, const QString &next);
    // onPrepared()'s staging, without what the queue makes of it. True
    // when the offer was staged and its result told (resultReady()),
    // false when it was cancelled or failed. `quiet`: a failure is not
    // said (the offer goes back into the queue).
    bool stagePrepared(bool quiet);
    // The request importFiles() and importMakingPlaylistWhereMissing()
    // make of what was offered; false, with errorMessage, for nothing.
    bool requestFor(const QVariantList &files, ImportRequest &request);
    // The analysis to run on each file.
    ImportAnalyser analyser() const;
    // False, with errorMessage, while experimental features are off.
    bool allowedToStage();
    // Why an import that needs the stick as it is cannot start while
    // something waits for Save: what waits, and what to do.
    QString waitingRefusal(bool forPlaylists) const;
    void onPrepared();
    void onReanalysed();
    // Passes progress from the worker to the properties, for this run only.
    ImportProgressSink progressSink();
    void setBusy(bool busy);
    void setProgress(const QString &step, int done, int total, const QString &file, const QStringList &inHand = {},
                     double fraction = 0.0, bool planned = false);
    void setErrorMessage(const QString &message);
    // Sets what the next errorMessage is of.
    void setErrorSource(const QString &source) { m_errorSource = source; }
    // stagedImport from the session's changes of the batch, as they are
    // now; a row each save change applied moves to `landed`.
    void refreshStagedImport();
    // A staged track's cover as a file of m_coverFolder, named by its
    // bytes; "" when it cannot be written.
    QString keepCover(const std::string &jpeg);
    // Drops the covers no row shows any more, their files too.
    void pruneCovers();
    void forgetStaged();
    void forgetReanalysis();
    // Drops from the cue review the changes no longer staged.
    void pruneCueReview();
    // The end of a copy ahead once its offer is prepared (onPrepared()):
    // its files saved with the batch when `staged`, taken off otherwise.
    void finishAhead(bool staged);
    // After the flush: hands the files and the lock to the save, and
    // starts it.
    void saveAhead();
    // Ends the copy ahead: takes off the stick what it copied and no save
    // took, on a thread, then lets go of its lock; `why`, when not empty,
    // is said.
    // The answer to the possible duplicates came without taking them in
    // (the result closed, or Save pressed): the copy ahead is saved.
    void saveAwaited();
    // What a stick pulled while the copy waited for the answer to its
    // possible duplicates means (saveAwaited()).
    QString aheadGoneWhileAwaiting() const;
    QString freeUpSavedWhileAwaiting() const;
    void dropAhead(const QString &why = {});
    // What is asked during the flush, done once it has ended (m_aheadLater).
    enum class AheadLater { Nothing, TakeIn, AnalyseAgain };
    // dropAhead() at the end of a flush during which the possible
    // duplicates were taken in, or Analyse again pressed: that answer
    // still holds for the batch, which is prepared again (no copy ahead),
    // or, where it cannot be, the words say it was not done.
    void dropAheadThen(const QString &why, AheadLater later);
    // What was asked during the flush and not done: why it was not, and
    // what to do (savedFirst: a Save pressed first saves the batch as it
    // was analysed).
    QString aheadLaterNotDone(AheadLater later, bool savedFirst) const;
    // While the copy ahead holds the stick's write lock, a Save pressed
    // is answered by the save it starts (saveAhead()), which saves every
    // edit waiting, or, when its files are taken off without one, by a
    // save once the lock is let go: a second save could not take the
    // lock. `on` false lets save() be the session's own again.
    void holdSaves(bool on);
    // The Save owed (m_aheadSaveOwed), once nothing is taken off any more
    // and no other save writes; otherwise left for when that has ended.
    void runOwedSave();
    // `work` on the write pool, `then` here with what it returned.
    QFuture<QString> runAhead(std::function<QString()> work, std::function<void(const QString &)> then);

    QPointer<LibraryEditSession> m_session;
    QFutureWatcher<PreparedImport> m_watcher;
    QFutureWatcher<PreparedReanalysis> m_reanalysisWatcher;
    void onPlaylistsLooked();
    // dropStaged() without ending a look: for the import's own steps.
    void dropStagedBatch();
    void startPlaylistLook(ImportRequest request);
    QString stickIdOf(const QString &libraryPath) const;
    // The stick the look in hand reads (stickIdOf), and the drop that
    // waits for it to stop.
    QString m_lookStick;
    std::optional<ImportRequest> m_lookQueued;
    // What the look in the model was of.
    ImportRequest m_lookRequest;
    PlaylistImportModel m_playlistImport;
    QFutureWatcher<PlaylistImportLook> m_lookWatcher;
    application::CancellationToken m_lookCancel;
    bool m_lookingForPlaylists = false;
    std::function<void(const application::CancellationToken &)> m_lookHookForTesting;
    std::function<QString(const QString &)> m_stickIdForTesting;
    application::CancellationToken m_cancel;
    // The offer being prepared, and the last one that was prepared: the
    // one the staged batch is of.
    ImportRequest m_preparing;
    ImportRequest m_request;
    // The offer being prepared takes the place of the batch that waits.
    bool m_joining = false;
    // It is the batch's own Analyse again (analyseUnanalysedAgain()).
    bool m_analysingAgain = false;
    // That batch's changes when the preparing started.
    std::set<QString> m_joined;
    std::set<QString> m_stagedExistingIds;
    std::vector<std::string> m_possibleDuplicates;
    bool m_busy = false;
    // A save of the stick began while the run in hand still read it: what
    // it read may be half of that save, so nothing is staged from it.
    bool m_saveMetRead = false;
    // Counts the offers, so progress of an earlier one is told apart.
    int m_offer = 0;
    QString m_progressStep;
    int m_progressDone = 0;
    int m_progressTotal = 0;
    QString m_progressFile;
    QStringList m_progressFiles;
    double m_progressFraction = 0.0;
    bool m_progressPlanned = false;
    QString m_errorMessage;
    QString m_errorSource = QStringLiteral("import");
    // The source errorMessage was last told with.
    QString m_shownErrorSource = m_errorSource;
    QVariantMap m_stagedImport;
    QVariantList m_landed;
    // This controller's folder for the rows' covers, in the app's cache
    // folder beside the cover cache's file, removed with it; the files
    // written there.
    QString m_coverFolder;
    std::set<QString> m_coverFiles;
    // Each staged track's cover for its row (a file of m_coverFolder),
    // and each row's source file on the computer, by change id.
    std::map<QString, QString> m_covers;
    std::map<QString, std::string> m_sourceOf;
    // Of the batch: each source's copies offered (PreparedImport::copiesOf),
    // and its playlists' creates by change id, to their path.
    std::map<std::string, std::vector<std::string>> m_copiesOf;
    std::map<QString, std::string> m_foundCreates;
    int m_pendingRevision = 0;
    std::set<QString> m_staged;  // change ids
    std::set<QString> m_stagedImports;  // those of them that are a track
    int m_stagedTracks = 0;
    // Tracks the stick already has, staged to go into the playlist.
    int m_stagedExisting = 0;
    int m_appliedTracks = 0;
    QString m_stagedPlaylist;
    bool m_stagedPlaylistIsNew = false;
    QVariantMap m_lastResult;
    // Analyse again: the request in hand, and the changes staged by it,
    // by id, with the playlist they were asked for from
    // (playlistReanalysisKey(); "" for the whole library's,
    // trackReanalysisKey() for one track's).
    ReanalysisRequest m_reanalysing;
    QString m_reanalysingPlaylist;
    // The one track's file while its own run is in hand; "" otherwise.
    QString m_reanalysingTrack;
    bool m_reanalysisRunning = false;
    std::map<QString, QString> m_reanalysed;
    // The last run's changes, for the cue review, in playlist order.
    std::vector<std::shared_ptr<ReanalyseTrackChange>> m_reviewed;
    QVariantMap m_lastReanalysis;
    std::set<std::string> m_unreadable;
    // Off until the page says the switch is on: nothing is staged by a
    // controller that has not been told.
    bool m_experimentalEnabled = false;
    ImportAnalyser m_analyserForTesting;
    struct QueuedImport {
        ImportRequest request;
        bool joinsFirst = false;
        QString name;
        int id = 0;
    };
    std::deque<QueuedImport> m_queue;
    bool m_queuePaused = false;
    // Why the queue stopped, and all that stopQueue() said of it.
    QString m_queueStopWhy;
    QString m_queueStopText;
    // See queueWaitsForResult.
    bool m_resultOpen = false;
    // The offer asked about (noRoom), to prepare again if the answer is
    // to import what fits; and set by stagePrepared() when it asked.
    std::optional<ImportRequest> m_noRoomRequest;
    QVariantMap m_noRoom;
    bool m_noRoomAskedNow = false;
    std::optional<std::uint64_t> m_roomForTracksForTesting;
    // stagePrepared(quiet): errors are not said.
    bool m_keepUnsaid = false;
    int m_nextQueueId = 1;
    // The offer being prepared came from the queue: put back at its front
    // when a save met its read.
    std::optional<QueuedImport> m_runningFromQueue;
    // The queue stopped while only its head ran: it stops when the head
    // goes back into it.
    bool m_stopOnRequeue = false;
    // What clearQueue() dropped since the queue's head started: a head
    // that would go back goes with it (onPrepared()).
    struct ClearedQueue {
        QString why;
        QString next;
        QStringList names;
    };
    std::optional<ClearedQueue> m_clearedSinceHead;

    // Import now (importNow()). The files the offer being prepared
    // imports, told by the preparing once it has planned them.
    std::vector<infrastructure::track_import::CopyAheadFile> m_aheadPlan;
    using HeldStickLocks = std::shared_ptr<std::vector<std::unique_ptr<infrastructure::backup::StickWriteLock>>>;
    // The copy, and the stick's write lock it holds: from importNow()
    // until the save that took its files has ended, or they are taken
    // off. Set while anything of it is still going on.
    std::shared_ptr<infrastructure::track_import::CopyAhead> m_ahead;
    HeldStickLocks m_aheadLocks;
    // The locks, shared, marked in StickImportMarks until the last owner
    // lets go of them: no backup or restore of that stick starts (#342).
    // `sourceReads` (EditSessionRegistry::holdSaveReadingFrom) is let go
    // with them: no restore onto a stick the files are read from starts.
    static HeldStickLocks heldWithImportMark(std::vector<std::unique_ptr<infrastructure::backup::StickWriteLock>> locks,
                                             const std::filesystem::path &stickRoot,
                                             std::shared_ptr<void> sourceReads = nullptr);
    // The same mark for the import's own save while it copies the tracks.
    void syncSaveImportMark();
    infrastructure::track_import::StickImportMarks::Scope m_saveImportMark;
    // Import now was pressed for the offer being prepared.
    bool m_keep = false;
    int m_aheadOnStick = 0;
    // Counts the copies, so a word of an earlier one is told apart.
    int m_aheadRun = 0;
    // The files are being flushed, before the save: a Cancel then takes
    // them off rather than saving them.
    bool m_aheadFlushing = false;
    // The flush task while m_aheadFlushing: it holds the copy ahead until
    // it ends, so the destructor keeps the lock until then.
    QFuture<QString> m_aheadFlush;
    // Save was pressed while the copy held the lock (holdSaves()).
    bool m_aheadSaveAsked = false;
    // Copied and flushed, held back from the save while the offer's
    // possible duplicates wait for an answer (saveAwaited()).
    bool m_aheadAwaiting = false;
    // Asked while the copy was flushed, done once the flush has ended
    // (finishAhead()), so that two runs never prepare over the same batch:
    // the possible duplicates taken in (the offer is prepared again with
    // them), or Analyse again (the copy is let go first).
    AheadLater m_aheadLater = AheadLater::Nothing;
    // What the copy ahead copies, in its order: the plan it was started
    // with, which an offer prepared again replaces in m_aheadPlan.
    std::vector<infrastructure::track_import::CopyAheadFile> m_aheadFiles;
    std::function<std::string()> m_aheadFlushForTesting;
    std::function<void()> m_aheadRemoveForTesting;
    std::function<void(infrastructure::track_import::CopyAhead::Options &)> m_aheadOptionsForTesting;
    bool m_aheadCancelled = false;
    // The save that takes them runs.
    bool m_aheadSaving = false;
    // saveAwaited() runs for a Save pressed while the answer waited, not
    // for the import's own reason (the result closed): which page's Save
    // it was decides the part saved (#471).
    bool m_aheadAnsweringPress = false;
    // The save running saves Free Up Space's part alone, pressed while the
    // import waited: its end takes the copies off and says why.
    bool m_aheadForFreeUpOnly = false;
    // Copies ahead still being taken off (dropAhead()): nothing else
    // writes to the stick until they are.
    int m_aheadEnding = 0;
    // A Save pressed while the copy held the lock, whose files were taken
    // off without a save: run once the last copy is off the stick, or,
    // when another save writes then, once that save has ended.
    bool m_aheadSaveOwed = false;
    // The save that writes now was pressed while a copy was taken off,
    // whose lock it may have met: that lock found held (stickBusy) does
    // not end the Save owed.
    bool m_saveMetAheadEnding = false;
};

}  // namespace seabass::gui
