// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QObject>
#include <QPointer>
#include <QQmlEngine>
#include <QString>
#include <QStringList>
#include <QVariantMap>

#include <map>
#include <memory>
#include <set>

#include "gui/async_request.hpp"
#include "gui/edit/playlist_export_prepare.hpp"

namespace seabass::gui
{

class LibraryEditSession;

// Export Playlist to Another Stick (#347): one playlist of the stick in
// hand (A) onto another stick (B), into every library B has, in A's
// order. The tracks B lacks are copied with all that belongs to them,
// the ones it has are put into the playlist as they are, and what cannot
// be matched with certainty, or is on both with other cues, is asked.
//
// prepare() reads both sticks off the GUI thread
// (preparePlaylistExport); `busy` meanwhile. Then `overview` says what
// the export comes to, and with every question answered its changes are
// staged into B's edit session as one batch: saveStaged() or Save writes
// them, backup first, with Undo after. Nothing is written to A.
//
// Each answer (setExistingPlaylist(), setUnsureChoice(),
// setDifferingChoice()) prepares the export again from both sticks as
// they are; what was staged stays until the new batch is ready, which
// then takes its place.
class PlaylistExportController : public QObject
{
    Q_OBJECT
    QML_ELEMENT
    Q_PROPERTY(bool busy READ busy NOTIFY busyChanged)
    Q_PROPERTY(QString errorMessage READ errorMessage NOTIFY errorMessageChanged)
    // What the last preparing came to: {ready (false until the first
    // one is done), refusal, warnings (a list of words), playlist (A's, as Browse lists it),
    // playlistName (its own title, the last of its titles), targetPlaylist, playlistExists,
    // nameNeeded (the other stick has a playlist where one of its folders
    // would go: only a new name answers),
    // existingChoice ("ask", "add", "rename"), newName, toCopy, onTarget,
    // unsure, differing, leftOut, bytesToCopy, freeBytes, fits,
    // openQuestions, staged, note, rows: [{sourceFile, title, artist,
    // status ("copy", "onTarget", "unsure", "differs", "leftOut"),
    // reason, targetFile, bytes, choice, answered, sourceCueCount,
    // targetCueCount, sourceBpm, targetBpm, candidates: [{file, reason}]}]}.
    Q_PROPERTY(QVariantMap overview READ overview NOTIFY overviewChanged)
    // How many changes of the export wait in B's session.
    Q_PROPERTY(int stagedCount READ stagedCount NOTIFY overviewChanged)
    // The export may be saved without a press of Save (saveStaged()): it
    // makes a new playlist, what is staged is what the answers given come
    // to, with none being prepared, B's free space is measured, its backup
    // has a place, and nothing else of B's waits or is written. The whole
    // rule is mayThisSaveItself(), asked again whenever any of it changes.
    Q_PROPERTY(bool readyToSaveItself READ readyToSaveItself NOTIFY readyToSaveItselfChanged)
    // The person agreed to a backup on this computer, for a B without room.
    Q_PROPERTY(bool localBackupAccepted READ localBackupAccepted WRITE setLocalBackupAccepted NOTIFY
                   localBackupAcceptedChanged)

public:
    explicit PlaylistExportController(QObject *parent = nullptr);
    ~PlaylistExportController() override;

    bool busy() const { return m_prepare.busy(); }
    QString errorMessage() const { return m_errorMessage; }
    QVariantMap overview() const { return m_overview; }
    int stagedCount() const { return static_cast<int>(m_staged.size()); }
    bool readyToSaveItself() const { return m_readyToSaveItself; }
    bool localBackupAccepted() const { return m_localBackupAccepted; }
    void setLocalBackupAccepted(bool accepted);

    // The playlist `playlist` (its full path) of the stick whose PIONEER
    // and Engine Library folders are sourceRekordbox and sourceEngine, to
    // the stick of targetRekordbox and targetEngine (either of a pair may
    // be empty). Every answer starts open. False, with errorMessage, for
    // a request refused at once. targetLibraryId is B's
    // (StickIdentity::libraryId) where it was picked; empty, the stick at
    // B's place now is B. Another stick there later is never exported to.
    // sourceFormat is the library of A the playlist was picked in, whose
    // tracks and order are exported (PlaylistExportRequest::sourceFormat).
    Q_INVOKABLE bool prepare(const QString &sourceRekordbox, const QString &sourceEngine,
                             const QString &targetRekordbox, const QString &targetEngine, const QString &playlist,
                             const QString &targetLibraryId = QString(), const QString &sourceFormat = QString());
    // B has a playlist of that name: "add" puts the missing tracks at its
    // end, "rename" makes a new one named `newName`, "ask" takes the
    // answer back.
    Q_INVOKABLE bool setExistingPlaylist(const QString &choice, const QString &newName = QString());
    // A track that cannot be matched with certainty, by its file on A:
    // "" leaves it out, "copy" copies it, a file of B (one of its
    // candidates) puts that track into the playlist. "ask" takes the
    // answer back.
    Q_INVOKABLE bool setUnsureChoice(const QString &sourceFile, const QString &choice);
    // A track both sticks have with other cues or tempo: "keep" puts B's
    // track into the playlist as it is, "leave" leaves it out, "ask"
    // takes the answer back.
    Q_INVOKABLE bool setDifferingChoice(const QString &sourceFile, const QString &choice);
    // The same answer for every track still asked about of a kind:
    // setDifferingChoice() for each differing track.
    Q_INVOKABLE bool setAllDiffering(const QString &choice);
    // Prepares again with the answers given, after a save or to see the
    // sticks as they are now.
    Q_INVOKABLE bool refresh();
    // Stops the preparing; what was staged stays.
    Q_INVOKABLE void cancel();
    // Saves the staged batch in the background
    // (LibraryEditSession::saveInBackground): what the page does by itself
    // for a new playlist. Whether the save started: never when
    // readyToSaveItself would be false if asked now.
    Q_INVOKABLE bool saveStaged();
    // Takes the staged batch back out of B's session.
    Q_INVOKABLE void dropStaged();

signals:
    void busyChanged();
    void errorMessageChanged();
    void overviewChanged();
    void readyToSaveItselfChanged();
    void localBackupAcceptedChanged();
    // A save wrote the export to B; whole when it wrote every change,
    // none skipped and none left waiting.
    void exported(bool whole);

private:
    bool attachSession();
    // Whether the stick at B's place is the one the export is for; another
    // one there, or none known, is refused with errorMessage.
    bool targetIsThere();
    // Whether B's session holds a change that is not the export's own:
    // known by the change itself, not its id, since another page's edit
    // of the same playlist or track has the same id and takes the
    // export's place when staged (#347).
    bool othersPending() const;
    // The ids of the export's changes B's session still holds as staged,
    // each the very change the export staged: what is unstaged when the
    // export makes way, never another page's edit staged over one.
    QStringList stillStaged() const;
    bool start();
    // `answers`: m_answers as the run was started.
    void onPrepared(PreparedPlaylistExport prepared, int answers);
    // The one rule for a save nobody pressed (readyToSaveItself). Last of
    // it, the stick: another one in B's place sets errorMessage.
    bool mayThisSaveItself();
    void updateReadyToSaveItself();
    void setErrorMessage(const QString &message);
    void forgetStaged();

    QPointer<LibraryEditSession> m_session;
    PlaylistExportRequest m_request;
    // B's library id, and its strong one
    // (EditSessionRegistry::strongStickIdentityAt) when it has one.
    QString m_targetLibraryId;
    QString m_targetStrongId;
    QString m_errorMessage;
    QVariantMap m_overview;
    std::map<QString, std::shared_ptr<PendingChange>> m_staged;
    int m_applied = 0;
    // Counts every answer given or taken back, and every preparing asked
    // for: what is staged came from m_stagedAnswers, and is out of date
    // when that is not the last (its run still going, refused, cancelled
    // or failed).
    int m_answers = 0;
    int m_stagedAnswers = -1;
    bool m_addsToExisting = false;
    bool m_localBackupAccepted = false;
    bool m_readyToSaveItself = false;
    // Each preparing has a watcher of its own: a newer one supersedes it
    // and its late answer is swallowed. Last, so it goes first, waiting
    // a bounded moment for its worker.
    AsyncRequest<PreparedPlaylistExport> m_prepare{this, [this]() { emit busyChanged(); }};
};

}  // namespace seabass::gui
