// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QFutureWatcher>
#include <QObject>
#include <QPointer>
#include <QQmlEngine>
#include <QString>
#include <QStringList>
#include <QVariantMap>

#include <map>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "gui/edit/changes/track_field_edit_change.hpp"

namespace seabass::gui
{

class LibraryEditSession;

// Browse's track details editing a track's rating, comment (#105) and
// genre (#370):
// each edit is staged into the stick's edit session as one
// TrackFieldEditChange, written by the page's Save into every catalog on
// the stick that lists the file, backed up first and undoable.
//
// Where each catalog lists a track, and how long a comment export.pdb's
// row can hold, come from one index of the stick (StickPathIndex): every
// catalog read once, off the GUI thread, and every track shown answered
// from it. The index is read again after any save of the stick's session
// (whoever staged it, Undo Last Save included), when the page reads the
// stick again (invalidate()), when the stick's paths change and when the
// stick goes or comes back; never while a save is writing, and a read
// that failed is not kept. Until it is there, nothing can be edited and
// the pane says the stick is being read. Nothing in this class reads the
// stick on the GUI thread.
//
// An edit a save left alone because the stick held something else than it
// was made on is staged again by itself (#425), as a new change from the
// index read after that save, with what the stick holds now to show beside
// it (stickRatingNow(), stickCommentNow()). Once: left alone again, it is
// only named, until the user sets that field. Not when leaving or quitting,
// and not when the stick could not be read again or no longer lists the
// track.
//
// Staging a field's original value again takes its staged change back
// rather than leaving one that writes what is already there.
class TrackEditController : public QObject
{
    Q_OBJECT
    QML_ELEMENT
    Q_PROPERTY(int pendingRevision READ pendingRevision NOTIFY pendingChanged)
    Q_PROPERTY(QString errorMessage READ errorMessage NOTIFY errorMessageChanged)
    // The track shown (lookUpTrack), as {filePath, known, reading, failed,
    // editable, refusal, limited, units, asciiOnly, reason, commentsDiffer}: `known` once
    // the index answers, `reading` while it is being built, `failed` when
    // the read failed (`refusal` says why), `editable` false when the
    // track cannot be edited (`refusal` says why), the rest its
    // CommentLimit.
    Q_PROPERTY(QVariantMap commentLimit READ commentLimit NOTIFY commentLimitChanged)
    // The stick's index is not read yet (not started, or being read): true
    // whichever track, if any, is shown. A failed read is an answer.
    Q_PROPERTY(bool indexReading READ indexReading NOTIFY commentLimitChanged)
    // The page is left once the running save is done: nothing is staged
    // again then, the save's summary names it.
    Q_PROPERTY(bool leavingAfterSave MEMBER m_leavingAfterSave NOTIFY leavingAfterSaveChanged)
    // Test seam: while true, a finished read of the stick is held back and
    // published only when this goes false again, so a test can look at
    // the pane in its "reading" state.
    Q_PROPERTY(bool holdIndexForTesting READ holdIndexForTesting WRITE setHoldIndexForTesting NOTIFY
                   holdIndexForTestingChanged)
    // Test seam: true once a read finished and is held back (see above).
    Q_PROPERTY(bool indexHeldForTesting READ indexHeldForTesting NOTIFY holdIndexForTestingChanged)
    // Test seam: how many reads of the stick this controller has started.
    Q_PROPERTY(int indexBuildsForTesting READ indexBuildsForTesting NOTIFY commentLimitChanged)

public:
    explicit TrackEditController(QObject *parent = nullptr);
    ~TrackEditController() override;

    int pendingRevision() const { return m_pendingRevision; }
    QString errorMessage() const { return m_errorMessage; }
    QVariantMap commentLimit() const { return m_commentLimit; }
    bool indexReading() const { return m_indexState == IndexState::None || m_indexState == IndexState::Building; }
    bool holdIndexForTesting() const { return m_hold; }
    bool indexHeldForTesting() const { return m_held.has_value(); }
    void setHoldIndexForTesting(bool hold);
    int indexBuildsForTesting() const { return m_builds; }
    // Test seam: run by every read of the stick, on its worker thread,
    // before it reads; a test blocks in it to keep a read running. Empty
    // for none.
    static void setIndexBuildGateForTesting(std::function<void()> gate);

    // The track the pane shows: answered from the stick's index, read
    // first when there is none. Clears errorMessage: it was about the
    // track shown before.
    Q_INVOKABLE void lookUpTrack(const QString &rekordboxPath, const QString &enginePath, const QString &filePath);
    // Starts the read of the stick's index when there is none, for a caller
    // that rates a track without showing it: the track shown, its
    // commentLimit and errorMessage stay as they are. indexReading and
    // commentLimitChanged say when it is read.
    Q_INVOKABLE void readIndex(const QString &rekordboxPath, const QString &enginePath);
    // The stick may have changed under the index: read it again. Called
    // on the session's own events (a save, the stick going and coming
    // back) and by the pane's "Read again" after a failed read; a track
    // shown does not retry a failed read by itself.
    Q_INVOKABLE void invalidate();
    // What the index says about `filePath`, in commentLimit's shape, with
    // `unlisted`: the stick is read and no library on it has the file.
    Q_INVOKABLE QVariantMap trackInfo(const QString &filePath) const;
    // A comment typed for `title` that could not be staged when the pane
    // turned to another track: errorMessage says so, with why the last
    // refused staging was refused.
    Q_INVOKABLE void noteDroppedComment(const QString &title);
    // The same for a genre (#370); `afterComment` keeps what
    // noteDroppedComment() said just before, so both are said.
    Q_INVOKABLE void noteDroppedGenre(const QString &title, bool afterComment = false);
    Q_INVOKABLE void clearError() { setErrorMessage({}); }

    // Stars 1 to 5, or -1 for none; `original` is the value the stick has
    // (-1 for none). Returns false, staging nothing, when refused.
    Q_INVOKABLE bool setRating(const QString &rekordboxPath, const QString &enginePath, const QString &filePath,
                               const QString &title, int original, int stars);
    // setRating() for a caller that is not showing the track: the same
    // staging, but errorMessage (the pane's, about the track it shows) is
    // left alone, and the refusal comes back as text, empty when the
    // rating is staged or taken back.
    Q_INVOKABLE QString rateTrack(const QString &rekordboxPath, const QString &enginePath, const QString &filePath,
                                  const QString &title, int original, int stars);
    // The comment as typed: line breaks become spaces and the ends are
    // trimmed (export.pdb's readers trim a padded string, so a trailing
    // space would not survive there and the catalogs would disagree).
    // Refused when the file's comment limit does not allow it.
    Q_INVOKABLE bool setComment(const QString &rekordboxPath, const QString &enginePath, const QString &filePath,
                                const QString &title, const QString &original, const QString &text);
    // The genre as typed, cleaned as setComment() cleans a comment and
    // otherwise written exactly: letter case is the user's (#370). Empty
    // clears it everywhere. `original` is the genre shown; taken again it
    // is no edit, unless the libraries hold different genres.
    Q_INVOKABLE bool setGenre(const QString &rekordboxPath, const QString &enginePath, const QString &filePath,
                              const QString &title, const QString &original, const QString &genre);
    // Why the last setComment() or setGenre() (or a staging that found the
    // session busy) was refused; empty when it was not (#538).
    Q_INVOKABLE QString lastRefusal() const
    {
        return m_lastRefusal;
    }
    Q_INVOKABLE bool hasStagedRating(const QString &filePath) const;
    // -1 for "no stars".
    Q_INVOKABLE int stagedRating(const QString &filePath) const;
    Q_INVOKABLE bool hasStagedComment(const QString &filePath) const;
    Q_INVOKABLE QString stagedComment(const QString &filePath) const;
    Q_INVOKABLE bool hasStagedGenre(const QString &filePath) const;
    Q_INVOKABLE QString stagedGenre(const QString &filePath) const;
    // For an edit staged again after a save left it alone, what the stick
    // holds for that field now ("On the stick now: 3 stars"); else empty.
    // Changes with pendingRevision.
    Q_INVOKABLE QString stickRatingNow(const QString &filePath) const;
    Q_INVOKABLE QString stickCommentNow(const QString &filePath) const;
    Q_INVOKABLE QString stickGenreNow(const QString &filePath) const;
    Q_INVOKABLE void unstageRating(const QString &filePath);
    Q_INVOKABLE void unstageComment(const QString &filePath);
    Q_INVOKABLE void unstageGenre(const QString &filePath);
    // What setComment() makes of `text`.
    Q_INVOKABLE static QString cleanComment(const QString &text);
    // The genres the stick's libraries hold that go with `typed` (#370):
    // those that start with it first, then those that hold it, ignoring
    // capitals, at most `most`. Empty before the stick is read.
    Q_INVOKABLE QStringList genreSuggestions(const QString &typed, int most = 6) const;
    // The stick's spelling of `typed` when exactly one genre on it is the
    // same genre (application::sameGenre: capitals and blanks at the ends)
    // and spelled otherwise; else empty. Offered, never put in its place.
    Q_INVOKABLE QString genreSpelling(const QString &typed) const;

    // One genre for many tracks at once (#370): the Set Genre dialog of a
    // playlist's menu and of All tracks'. A batch is named by the caller,
    // by something a staged rename leaves alone (ScanPage: "playlist:"
    // and the playlist's name in the scan, "\u0000all" for All tracks,
    // "track:" and the file for a single track, #564); staging
    // one again replaces it. Discard all, a Save and another stick's
    // session forget every batch. "track:" alone: each of the tracks its
    // own batch, so that several selected ones can be taken back one by
    // one or together (unstageTrackGenres).
    //
    // What staging `genre` for `filePaths` would do, before anything is
    // staged: {known, tracks, change, already, unreadable, refused,
    // tooLong, empty, genresGone, summary}. `tracks` counts each file
    // once, whatever spelling of it is named; `change` tracks get it;
    // `already` hold it as it is spelled (or have it staged); `unreadable`
    // have a genre Seabass cannot read and `refused` cannot be edited
    // here, both left out. An empty genre is never set (`empty`).
    // `summary` says all of it in sentences, with why and what to do.
    // With `wholeLibrary` (the files are every track Browse lists) also
    // `genresGone`: the genres no other listed track holds afterwards,
    // which the summary names.
    Q_INVOKABLE QVariantMap genreBatchPlan(const QStringList &filePaths, const QString &genre,
                                           bool wholeLibrary = false) const;
    // Stages `genre`, written exactly as given, for each of `tracks`
    // ({filePath, title}) the plan says changes, as batch `batch`. The
    // number staged: all of them, or none with errorMessage saying why
    // (the genre is empty or too long, the stick is not read yet, or it
    // takes no changes now).
    Q_INVOKABLE int setGenreForTracks(const QString &rekordboxPath, const QString &enginePath,
                                      const QVariantList &tracks, const QString &genre, const QString &batch);
    // How many genre changes taking batch `batch` back takes back: those
    // still staged as it staged them that no other batch names too.
    // Changes with pendingRevision.
    Q_INVOKABLE int genreBatchCount(const QString &batch) const;
    // Of `filePaths`, those with a batch of their own ("track:") to take
    // back, and taking those back in one step, as unstageGenreBatch().
    Q_INVOKABLE QStringList tracksWithOwnGenre(const QStringList &filePaths) const;
    Q_INVOKABLE bool unstageTrackGenres(const QStringList &filePaths);
    // Takes back what batch `batch` staged and is still staged so: one
    // Undo for the whole batch. The genre staged under it, typed by hand
    // or by another batch, is staged again, and that batch owns the file
    // again. A change another batch also names stays, as that one's.
    // While the stick is not read, nothing is taken back, errorMessage
    // says why and it returns false.
    Q_INVOKABLE bool unstageGenreBatch(const QString &batch);

signals:
    void pendingChanged();
    void errorMessageChanged();
    void commentLimitChanged();
    void holdIndexForTestingChanged();
    void leavingAfterSaveChanged();
    // Edits a save left alone were staged again, all of them at once. For
    // each, at the same place in both lists: the line the save's summary
    // has for it (empty when it has none), and what is true now, with the
    // stick's value and the user's. After them, in the same way, those not
    // staged again for a reason the summary could not know.
    void stagedAgain(const QStringList &notes, const QStringList &said);
    // A save wrote at least one of these edits, or found the stick holding
    // something else: the page should rescan.
    void tracksSaved();
    // One edit is on the stick now: `field` "rating" (stars, -1 for none),
    // "comment" or "genre" (text), for a pane showing the track.
    void fieldSaved(const QString &filePath, const QString &field, int stars, const QString &text);
    // The stick's session is about to save: an edit still open in a field
    // is to be staged now (LibraryEditSession::aboutToSave).
    void saveStarting();

private:
    bool attachSession(const QString &rekordboxPath, const QString &enginePath, bool reportMissing);
    bool stage(const QString &rekordboxPath, const QString &enginePath, const QString &filePath, const QString &title,
               TrackFieldValue value, const TrackRows &rows);
    // Many at once, all or none; the caller says pendingChanged().
    struct FieldStaging
    {
        QString rekordboxPath;
        QString enginePath;
        QString file;
        QString title;
        TrackFieldValue value;
        TrackRows rows;
    };
    bool stageMany(const std::vector<FieldStaging> &stagings);
    // Takes back what is staged for the file under any spelling of it, but
    // for the change `but`.
    void unstage(TrackField field, const QString &filePath, const QString &but = {});
    // The same in this object's lists only: the ids the session is to
    // unstage.
    QStringList forget(TrackField field, const QString &filePath, const QString &but);
    // The session holds the change now. The ids of the edits it replaces.
    QStringList recordStaged(const QString &id, const QString &name, const QString &filePath, TrackFieldValue value);
    // Takes back the batch `batchOf` names for each file with one, all or
    // none ("" names none).
    bool takeBackGenres(const std::function<QString(const QString &file)> &batchOf);
    void setErrorMessage(const QString &message);
    void forgetAll();
    // Starts reading the stick's index, unless one is being read or a
    // save is writing (then it starts when the save is done).
    void buildIndex();
    void publish();
    // The rows and limit for `filePath`, when the index is there; else the
    // sentence saying why an edit cannot be staged yet.
    bool answer(const QString &filePath, TrackRows &rows, CommentLimit &limit, QString &why) const;

    QPointer<LibraryEditSession> m_session;
    // By change id: what is staged, for the queries, and for which file.
    std::map<QString, TrackFieldValue> m_staged;
    // The genre batches staged (setGenreForTracks), by file: the genre
    // staged under every batch (typed by hand, or none), then one layer
    // per batch, the top one staged, and that staging's serial. A file
    // whose staged genre is another staging (typed by hand, taken back,
    // written) has no stack any more.
    struct GenreLayer
    {
        QString batch;
        std::string genre;
    };
    struct GenreStack
    {
        quint64 serial = 0;
        QString title;
        QString rekordboxPath;
        QString enginePath;
        std::optional<QString> bottom;
        std::vector<GenreLayer> layers;
        // The genre staged were the batch's layer not there (none: none).
        std::optional<std::string> genreWithout(const QString &batch) const;
        bool holds(const QString &batch) const;
    };
    // Each staged change's serial, by change id: which staging it is.
    std::map<QString, quint64> m_stageSerial;
    quint64 m_lastStageSerial = 0;
    quint64 genreSerialOf(const QString &filePath) const;
    // Its top staging is still the file's staged genre.
    bool genreStackLive(const QString &file, const GenreStack &stack) const
    {
        return stack.serial != 0 && stack.serial == genreSerialOf(file);
    }
    std::map<QString, GenreStack> m_genreStacks;
    // What taking a batch back comes to, before any of it is done.
    struct GenreTakeBack
    {
        // Every stack without the batch's layers; one left with none is
        // still there, for what lay under it.
        std::map<QString, GenreStack> stacks;
        std::vector<FieldStaging> under;  // to be staged again
        QStringList none;  // nothing lay under the batch
    };
    using GenreBatchOf = std::function<QString(const QString &file)>;
    // The files whose stack holds the batch `batchOf` names for them. The
    // stacks no longer live go first.
    QStringList filesOfGenreBatch(const GenreBatchOf &batchOf);
    // For those files. The index has to be ready.
    GenreTakeBack genresWithout(const QStringList &files, const GenreBatchOf &batchOf) const;
    // The session has `staged` now: the rest of taking back, in the lists
    // and what is to be unstaged.
    void finishGenres(GenreTakeBack without, const std::vector<FieldStaging> &staged);
    std::map<QString, QString> m_files;
    // The track's name in each change's notes, by change id.
    std::map<QString, QString> m_names;
    // Edits the last save left alone, to be staged again once the stick is
    // read. Dropped by whatever makes that wrong: the user setting the
    // field, a discard, an undo, another stick, a read that failed.
    struct LeftAlone
    {
        TrackFieldValue value;
        QString file;
        QString name;
    };
    std::map<QString, LeftAlone> m_leftAlone;
    // Those staged again, with what the stick held then.
    std::map<QString, QString> m_stagedAgain;
    bool m_leavingAfterSave = false;
    bool m_foundOther = false;
    bool leaving() const;
    void stageLeftAloneAgain();
    // The changes applied by the running save.
    int m_applied = 0;
    int m_pendingRevision = 0;
    QString m_errorMessage;
    // While rateTrack() runs, the messages setErrorMessage() is given are
    // kept here instead of shown.
    bool m_quiet = false;
    QString m_quietMessage;
    QVariantMap m_commentLimit;

    enum class IndexState
    {
        None,
        Building,
        Ready,
        Failed,
    };
    struct IndexRead
    {
        StickPathIndex index;
        std::string error;
        int generation = 0;
    };
    IndexState m_indexState = IndexState::None;
    StickPathIndex m_index;
    // Why the read failed, a phrase without a full stop (see paneText()).
    QString m_indexReason;
    QString m_rekordboxPath;
    QString m_enginePath;
    QString m_shownFile;
    // Bumped by invalidate(): a read started before it is not used.
    int m_generation = 0;
    int m_builds = 0;
    // readIndex() was asked and not yet answered: a stale read is read
    // again even with no track shown.
    bool m_indexWanted = false;
    // Why the last setRating()/setComment() was refused, without advice
    // on what to do next: for noteDroppedComment().
    QString m_lastRefusal;
    QFutureWatcher<IndexRead> m_indexWatcher;
    bool m_hold = false;
    std::optional<IndexRead> m_held;
    void takeRead(IndexRead read);
};

}  // namespace seabass::gui
