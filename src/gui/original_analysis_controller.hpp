// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QFutureWatcher>
#include <QObject>
#include <QPointer>
#include <QSet>
#include <QQmlEngine>
#include <QString>
#include <QVariantList>
#include <QVariantMap>

#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "application/ports/cancellation_token.hpp"
#include "gui/edit/analysis_restore_prepare.hpp"
#include "infrastructure/local/kept_rekordbox_analysis_file.hpp"

namespace seabass::gui
{

class LibraryEditSession;

// Restore original analysis, for Browse's playlist menu and (with the
// Experimental switch on) its row menu: the tracks of a playlist, or one
// track, whose analysis by rekordbox Analyse again kept on the stick
// (before it first replaced it) are each given it back, the player's too
// where it is kept with it, one RestoreAnalysisChange per track, staged in
// the stick's edit session; nothing is written until the save. A track
// whose player's analysis alone is kept (Beat Grids & Waveforms) is not
// counted nor touched: Restore Engine's Analysis is its way back.
//
// keptCount() is the menu's question, answered on a worker
// (refreshKeptCount()): how many of the playlist's tracks have an original
// kept, by the kept files' names alone (countKeptOriginals()), the two
// folders listed once until the next save. restoreOriginalAnalysis() prepares the changes on a worker and
// stages them; lastRestore() then holds the summary, and cueReview() the
// tracks whose cue points Analyse again moved, each with the switch that
// moves them back with the grid (off unless every move is under the
// threshold set in Preferences, as for Analyse again).
//
// Not behind the Experimental switch: it is the way back from Analyse
// again, and stays there when the feature is switched off.
class OriginalAnalysisController : public QObject
{
    Q_OBJECT
    QML_ELEMENT
    Q_PROPERTY(bool busy READ busy NOTIFY busyChanged)
    Q_PROPERTY(QString errorMessage READ errorMessage NOTIFY errorMessageChanged)
    // The playlist the last answered count is of, and the count; -1 while
    // none is known.
    Q_PROPERTY(QString keptCountPlaylist READ keptCountPlaylist NOTIFY keptCountChanged)
    Q_PROPERTY(int keptCount READ keptCount NOTIFY keptCountChanged)
    // {playlist, track (the file's name, for one track; empty for a
    // playlist), staged (what this restore staged), alreadyStaged (tracks
    // whose restore waited already and were left as staged), tracks, leftAlone: [{name, why}], cueTracks,
    // cuesToMove, autoCueTracks, askedCueTracks, cueFollowThresholdMs,
    // blockedCueTracks, unknownOriginTracks, cuesCannotMoveTracks}; a
    // track whose cue points cannot go back is counted only in the last.
    Q_PROPERTY(QVariantMap lastRestore READ lastRestore NOTIFY restoreReady)
    // The last restore's staged changes whose review moves cue points
    // (an earlier restore's stay staged, and are not listed):
    // [{changeId, subject, moves, largestMoveMs, moveCues, chosen,
    // cannotMove}]; `cannotMove` says why the cue points cannot go back
    // (empty when they can), and such a track's switch stays off.
    Q_PROPERTY(QVariantList cueReview READ cueReview NOTIFY cueReviewChanged)
    // The tracks of the last restore whose original grid would move the
    // beat from under cue points set on today's grid, or cannot be told
    // (#453), and have no cue switch: changeId, subject, offBeat (0 where
    // it cannot be told), anyway. They keep the analysis they have unless
    // their "Restore the beat grid anyway" is ticked.
    Q_PROPERTY(QVariantList gridOverCuesReview READ gridOverCuesReview NOTIFY cueReviewChanged)
    Q_PROPERTY(int stagedCount READ stagedCount NOTIFY stagedChanged)

public:
    explicit OriginalAnalysisController(QObject *parent = nullptr);
    ~OriginalAnalysisController() override;

    bool busy() const { return m_busy; }
    QString errorMessage() const { return m_errorMessage; }
    QString keptCountPlaylist() const { return m_keptCountPlaylist; }
    int keptCount() const { return m_keptCount; }
    QVariantMap lastRestore() const { return m_lastRestore; }
    QVariantList cueReview() const;
    QVariantList gridOverCuesReview() const;
    int stagedCount() const { return static_cast<int>(m_staged.size()); }

    // `titles`, here and below: the playlist's from the top level down,
    // which tell it from another of the same path (#324).
    // How many of the playlist's tracks have an original analysis kept;
    // the answer comes as keptCountChanged().
    Q_INVOKABLE void refreshKeptCount(const QString &rekordboxPath, const QString &enginePath,
                                      const QString &playlist, const QStringList &titles = {});
    // The last count answered for the playlist on that stick, at once, or
    // -1 when none is known or the kept files changed since (a save, a
    // removal in Free Up Space): for a menu that has to be right the
    // moment it opens and must not change while it is open.
    Q_INVOKABLE int cachedKeptCount(const QString &rekordboxPath, const QString &enginePath,
                                    const QString &playlist, const QStringList &titles = {}) const;
    // Whose originals the playlist's count is of, from the same cache:
    // "rekordbox" when none of them has the player's analysis kept with
    // it, "" otherwise (some or all have it, or nothing is known).
    Q_INVOKABLE QString cachedKeptWhose(const QString &rekordboxPath, const QString &enginePath,
                                        const QString &playlist, const QStringList &titles = {}) const;
    // What is kept of one track, for its row's menu, at once from the
    // names the warm listed (keptOriginalFromCache(), no read of the
    // stick): "rekordbox" (rekordbox's alone), "both" (the player's goes
    // back with it), or "" (nothing of Analyse again's kept, or not known
    // yet).
    Q_INVOKABLE QString keptOriginalOf(const QString &rekordboxPath, const QString &enginePath,
                                       const QString &filePath) const;
    // Reads the stick's playlists and kept folders in the background, so
    // cachedKeptCount() knows every playlist's count before its menu first
    // opens: when Browse loads a stick, and again after each save on it.
    Q_INVOKABLE void warmKeptCounts(const QString &rekordboxPath, const QString &enginePath);
    // Stages a restore for each such track of the playlist; false, with
    // errorMessage set, when it cannot start. restoreReady() when staged.
    Q_INVOKABLE bool restoreOriginalAnalysis(const QString &rekordboxPath, const QString &enginePath,
                                             const QString &playlist, const QStringList &titles = {});
    // The same for one track, by its audio file as its rows name it: the
    // same prepare and the same change, staged alone.
    Q_INVOKABLE bool restoreOriginalAnalysisOfTrack(const QString &rekordboxPath, const QString &enginePath,
                                                    const QString &filePath);
    // The person's choice for one track's cue points, or every track's;
    // a track whose cue points cannot go back keeps its switch off. False
    // while a save writes.
    Q_INVOKABLE bool setMoveCuesBack(const QString &changeId, bool move);
    Q_INVOKABLE bool setMoveCuesBackForAll(bool move);
    Q_INVOKABLE bool setRestoreGridAnyway(const QString &changeId, bool anyway);
    // Takes back what the last restore staged; an earlier restore's stay.
    Q_INVOKABLE void dropStaged();

signals:
    void busyChanged();
    void errorMessageChanged();
    void keptCountChanged();
    void restoreReady();
    // A restore that could not start, or was refused once prepared: the
    // reason, also in errorMessage, for the dialog to say.
    void restoreRefused(const QString &message);
    void cueReviewChanged();
    void stagedChanged();

private:
    bool attachSession(const QString &rekordboxPath, const QString &enginePath);
    bool isOfLastRestore(const RestoreAnalysisChange &change) const;
    bool startRestore(AnalysisRestoreRequest request, const QString &playlist, const QString &track);
    void onPrepared();
    void onCounted();
    void onStickRemoved(const QString &libraryId);
    void setBusy(bool busy);
    void setErrorMessage(const QString &message);
    void refuse(const QString &message);
    void prune();
    // The stick's identity, which the counts are kept under.
    QString stickIdFor(const QString &rekordboxPath, const QString &enginePath) const;

    QPointer<LibraryEditSession> m_session;
    QFutureWatcher<PreparedAnalysisRestore> m_prepareWatcher;
    QFutureWatcher<int> m_countWatcher;
    application::CancellationToken m_cancel;
    AnalysisRestoreRequest m_request;
    QString m_preparingPlaylist;
    QString m_preparingTrack;
    QString m_countingPlaylist;
    std::optional<AnalysisRestoreRequest> m_countNext;
    AnalysisRestoreRequest m_counting;
    application::CancellationToken m_countCancel;
    // Catalog path to stick identity, and the paths each warmed stick was
    // loaded by.
    mutable std::map<QString, QString> m_stickIds;
    std::map<QString, std::pair<QString, QString>> m_warmPaths;
    std::vector<QFuture<bool>> m_warmFutures;
    // stickRemoved of the MediaController followed now, if any.
    QMetaObject::Connection m_followedMedia;
    // Each stick's warms, stopped when it goes; the destructor stops all.
    std::map<QString, application::CancellationToken> m_warmCancels;
    QString m_keptCountPlaylist;
    int m_keptCount = -1;
    bool m_busy = false;
    QString m_errorMessage;
    QVariantMap m_lastRestore;
    std::vector<std::shared_ptr<RestoreAnalysisChange>> m_staged;
    // What the last restore staged, by id: what its dialog reviews and
    // takes back.
    QSet<QString> m_lastStagedIds;
};

// Free Up Space's kept original analyses: rekordbox's kept by Analyse
// again, and the player's of the same tracks (one Beat Grids & Waveforms
// kept alone is not listed: it is that page's), in groups: of tracks on
// the stick and of tracks gone from it, for each. Ticking a group stages
// the removal of its files (#388): every ticked group's files are one
// RemoveKeptAnalysisChange in the stick's edit session, which the page's
// Save writes, as it writes the page's other removals. Every group starts
// unticked: deleting is always the person's choice, and of a track not on
// the stick under its name all that is known is that, not that it was
// deleted. A tick is what the session holds staged.
class KeptAnalysisSpaceController : public QObject
{
    Q_OBJECT
    QML_ELEMENT
    // [{kind: "rekordbox" | "earlier" | "engine", gone, count, bytes,
    // sizeHuman, included}], in that order: rekordbox, the player, then
    // the gone.
    Q_PROPERTY(QVariantList groups READ groups NOTIFY groupsChanged)
    Q_PROPERTY(int totalCount READ totalCount NOTIFY groupsChanged)
    Q_PROPERTY(QString totalBytesHuman READ totalBytesHuman NOTIFY groupsChanged)
    Q_PROPERTY(int includedCount READ includedCount NOTIFY groupsChanged)
    Q_PROPERTY(QString includedBytesHuman READ includedBytesHuman NOTIFY groupsChanged)
    Q_PROPERTY(qlonglong includedBytes READ includedBytes NOTIFY groupsChanged)
    Q_PROPERTY(bool busy READ busy NOTIFY busyChanged)
    Q_PROPERTY(QString errorMessage READ errorMessage NOTIFY groupsChanged)
    Q_PROPERTY(QString uncheckedNote READ uncheckedNote NOTIFY groupsChanged)

public:
    explicit KeptAnalysisSpaceController(QObject *parent = nullptr);
    ~KeptAnalysisSpaceController() override;

    struct Group
    {
        QString kind;
        bool gone = false;
        std::vector<infrastructure::local::KeptAnalysisFileInfo> files;
        bool included = false;
        // Kept files that are no entry: nothing to restore from them.
        bool damaged = false;
        std::uint64_t bytes() const;
    };
    // Whether a change staged on another page needs the file or its record
    // (LibraryEditSession::stagedChangeNeeds): it stays (#471).
    bool neededByStagedChange(const infrastructure::local::KeptAnalysisFileInfo &file) const;
    int neededIn(const Group &group) const;
    // The group's bytes but the needed files'.
    std::uint64_t removableBytes(const Group &group) const;
    struct Listing
    {
        std::vector<Group> groups;
        QString error;
        // Which entries are left out of `groups`, and why; empty for none.
        QString unchecked;
    };
    // The listing as a worker makes it; public for a test.
    static Listing listKept(const std::string &stickRoot, const std::string &enginePath);

    QVariantList groups() const;
    int totalCount() const;
    QString totalBytesHuman() const;
    int includedCount() const;
    QString includedBytesHuman() const;
    qlonglong includedBytes() const;
    bool busy() const { return m_listing; }
    QString errorMessage() const { return m_error; }
    QString uncheckedNote() const { return m_uncheckedNote; }

    Q_INVOKABLE void refresh(const QString &rekordboxPath, const QString &enginePath);
    // Ticks or unticks a group, which stages or unstages its removal.
    // False when the session would not take it (it said why: the lock,
    // another page's edits, a save running, another stick at the place);
    // the ticks are then as the session has them.
    Q_INVOKABLE bool setIncluded(int index, bool included);
    Q_INVOKABLE bool setAllIncluded(bool included);

signals:
    void groupsChanged();
    void busyChanged();

private:
    void onListed();
    // The catalog path the stick's session is found by.
    QString lockPath() const;
    void attachSession();
    // Stages every ticked group's files as one change, or unstages it.
    bool restage();
    // The ticks as the session's staged change has them.
    void syncTicksFromSession();

    QFutureWatcher<Listing> m_listWatcher;
    QPointer<LibraryEditSession> m_session;
    std::vector<Group> m_groups;
    QString m_error;
    QString m_uncheckedNote;
    QString m_rekordboxPath;
    QString m_enginePath;
    // The strong id of the stick refresh() listed (empty when it had
    // none): a tick stages only for that stick (#383), and the session's
    // own check refuses a save to another.
    QString m_strongIdAtRead;
    bool m_listing = false;
};

}  // namespace seabass::gui
