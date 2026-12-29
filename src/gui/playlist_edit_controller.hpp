// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QFutureWatcher>
#include <QObject>
#include <QPointer>
#include <QQmlEngine>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QVariantList>
#include <QVariantMap>

#include <cstdint>
#include <deque>
#include <map>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <utility>
#include <vector>

#include "gui/edit/changes/playlist_edit_changes.hpp"
#include "gui/edit/staged_edits_store.hpp"

namespace seabass::gui
{

class LibraryEditSession;

// Browse's playlist editing (for everyone since 2026-11-19): creating a playlist, deleting
// one, adding a track to one, taking it out or moving it within one,
// staged into the stick's edit session like an added cue, so the page's
// Save writes them into every library on the stick (CreatePlaylistChange;
// the others where the playlist is).
class PlaylistEditController : public QObject
{
    Q_OBJECT
    QML_ELEMENT
    Q_PROPERTY(QString errorMessage READ errorMessage NOTIFY errorMessageChanged)
    // errorMessage says why a track is not deleted although nothing went
    // wrong: Seabass cannot tell which file is meant (trackDeleteUnsure()).
    Q_PROPERTY(bool trackStays READ trackStays NOTIFY errorMessageChanged)
    // Bumps whenever what is staged changes, so QML re-reads the queries.
    Q_PROPERTY(int pendingRevision READ pendingRevision NOTIFY pendingChanged)
    // The playlists staged to be created, in the order asked for: the
    // list shows them until Save makes them.
    Q_PROPERTY(QStringList newPlaylists READ newPlaylists NOTIFY pendingChanged)
    // The tracks staged to be added, as {playlist: [file paths]}, each
    // list in the order they were added: Browse shows them in their
    // playlist until Save writes them.
    Q_PROPERTY(QVariantMap pendingAdditions READ pendingAdditions NOTIFY pendingChanged)
    // The tracks staged to be removed, in the same shape: Matching shows
    // them again when their playlist is the one it leaves out.
    Q_PROPERTY(QVariantMap pendingRemovals READ pendingRemovals NOTIFY pendingChanged)
    // The tracks staged to move within a playlist, as {playlist:
    // [{filePath, toIndex}]}, each list in the order they were moved (a
    // track moved again counts as moved last): Browse shows them at their
    // new place until Save writes them. A track added at a place is listed
    // here too, at the point it was added, with "addedAt": true; so is one
    // added at the end after such an edit, with toIndex -1.
    Q_PROPERTY(QVariantMap pendingMoves READ pendingMoves NOTIFY pendingChanged)
    // Of pendingAdditions, in the same shape, the tracks staged out of the
    // playlist before they were added to it again (moved there and back,
    // too): Save puts them at its end, so Browse shows them there. Not
    // where the library shown is one either edit does not reach.
    Q_PROPERTY(QVariantMap pendingAddedAgain READ pendingAddedAgain NOTIFY pendingChanged)
    // The playlists staged to be renamed, as {path on the stick: new
    // path}: Browse lists them under the new name until Save writes it.
    // A playlist staged to be created is renamed in place instead (see
    // renamePlaylist), so it is never here.
    Q_PROPERTY(QVariantMap pendingRenames READ pendingRenames NOTIFY pendingChanged)
    // The playlist a track was last added to, for the row menu's
    // shortcut; empty until one was. Kept in the settings, across pages,
    // sticks and restarts (the menu leaves it out where the stick has no
    // such playlist).
    Q_PROPERTY(QString lastAddPlaylist READ lastAddPlaylist NOTIFY lastAddPlaylistChanged)
    // An edit asked for is being looked up on the stick (each catalog read
    // whole, off the GUI thread); the busy cursor shows meanwhile.
    Q_PROPERTY(bool busy READ busy NOTIFY busyChanged)
    // What the last save did with this page's playlist edits, in a line
    // ("\"50th\" saved: 3 tracks added"), for the page to show; empty when
    // it wrote none of them.
    Q_PROPERTY(QString lastSavedSummary READ lastSavedSummary NOTIFY lastSavedSummaryChanged)
    // The library the page shows ("rekordbox", "onelibrary", "engine"). A
    // playlist edited here is written in that one's order, whole, in every
    // library the edit reaches. Each edit keeps the one it was made in.
    Q_PROPERTY(QString libraryShown MEMBER m_libraryShown NOTIFY libraryShownChanged)

public:
    explicit PlaylistEditController(QObject *parent = nullptr);
    ~PlaylistEditController() override;

    QString errorMessage() const { return m_errorMessage; }
    bool trackStays() const { return m_trackStays; }
    int pendingRevision() const { return m_pendingRevision; }
    // The playlists made here and not yet saved, and the ones an import
    // staged (#547): the import's create lives in the session, not in
    // m_staged, so it is read from the session's pending ids.
    QStringList newPlaylists() const;
    // Follows the stick's edit session without staging anything, so the
    // playlists an import makes show as new before any edit is made here.
    Q_INVOKABLE void followSession(const QString &rekordboxPath, const QString &enginePath);
    QVariantMap pendingAdditions() const;
    QVariantMap pendingRemovals() const;
    QVariantMap pendingAddedAgain() const;
    QVariantMap pendingMoves() const;
    QVariantMap pendingRenames() const;
    QString lastAddPlaylist() const;
    bool busy() const { return m_busy; }
    QString lastSavedSummary() const { return m_lastSavedSummary; }

    // rekordboxPath is the stick's PIONEER folder and enginePath its
    // Engine Library folder; either may be empty. Each looks the playlist
    // up on the stick off the GUI thread, in the order asked, and stages
    // the change when that is done (busy meanwhile); a refusal, then or
    // at once, sets errorMessage. Return false for one refused at once.
    // A new, empty playlist called `name` (trimmed) at the top level of
    // every library on the stick. Refuses a name that is empty, holds a
    // "/" (a folder path) or a ";" (Engine takes none), or that a library
    // on the stick or an earlier create already has. The create is staged
    // only once its lookup confirms the name: createStaged says so, and a
    // refusal after the lookup (errorMessage, createRefused) says the
    // opposite; callers must not treat the true return as the create being
    // staged.
    Q_INVOKABLE bool createPlaylist(const QString &rekordboxPath, const QString &enginePath, const QString &name);
    // `name` made in each library on the stick that lacks it, whichever
    // those are, so that what is added to it after goes into every
    // library (Browse's Own Recordings, a playlist the person never
    // named, which some libraries may be without). Stages nothing where
    // every library has it already, which is no refusal. Staged, it is a
    // new playlist as createPlaylist's is (newPlaylists, dropNewPlaylist);
    // while some libraries have it already it is not renamed or deleted
    // until saved, as either would reach those libraries only. Refused
    // while a delete or a rename of it is staged, the track import's
    // create of it waits, a library holds the name twice, or one holds a
    // folder there.
    Q_INVOKABLE bool createPlaylistWhereMissing(const QString &rekordboxPath, const QString &enginePath,
                                                const QString &name);
    // The one way a track goes into such a playlist: as addToPlaylist,
    // with the playlist first made, in the same lookup, in the libraries
    // that lack it (createPlaylistWhereMissing's rule), and the add then
    // going into every library on the stick. Nothing is staged when either
    // is refused, and the create waits with the add for the page's answer
    // to additionNeedsLibraries (dropAddition leaves nothing behind).
    Q_INVOKABLE bool addToPlaylistMakingItWhereMissing(const QString &rekordboxPath, const QString &enginePath,
                                                       const QString &playlist, const QString &filePath,
                                                       const QString &title, int toIndex = -1,
                                                       const QString &moveFrom = QString(),
                                                       const QStringList &moveFromTitles = {});
    // The same for several tracks, as addTracksToPlaylist takes them.
    Q_INVOKABLE bool addTracksToPlaylistMakingItWhereMissing(const QString &rekordboxPath, const QString &enginePath,
                                                             const QString &playlist, const QVariantList &tracks,
                                                             const QString &moveFrom = QString(),
                                                             const QStringList &moveFromTitles = {});
    Q_INVOKABLE void dropNewPlaylist(const QString &name);
    Q_INVOKABLE bool isNewPlaylistStaged(const QString &name) const;
    // Staged by createPlaylistWhereMissing while some library has it.
    Q_INVOKABLE bool isMadeWhereMissing(const QString &name) const;
    // Why `playlist` may not be made where it is missing now because of
    // adds staged into it before (into the libraries that had it then
    // only: made now, the others would have it without them), or "". The
    // import into Own Recordings heeds it too.
    Q_INVOKABLE QString partialAdditionsRefusal(const QString &playlist) const;
    // `playlist` deleted from every library on the stick that has it as a
    // playlist: a library where the node at that path is a folder, or a
    // playlist holding others (Engine), is left alone and the page told
    // (stagedWithNote); refused when that leaves none.
    //
    // `titles`, for this and the two below: the playlist's titles from the
    // top level down, as shown. A library where the path is another
    // playlist, of other titles, is left alone and the page told (#324).
    // Without them, and with different playlists of that spelling in the
    // libraries, which is meant is not known and nothing is staged.
    Q_INVOKABLE bool deletePlaylist(const QString &rekordboxPath, const QString &enginePath, const QString &playlist,
                                    const QStringList &titles = {});
    // Deleting a playlist together with its tracks. A track is the
    // playlist's when any library on the stick lists its file there, and
    // it goes (out of every library, its file onto the list Free Up Space
    // deletes from) only when no playlist in any library holds it once
    // this one is gone: one another playlist uses stays on the stick.
    //
    // The playlist goes from the libraries deletePlaylist reaches. Where
    // the node at that path is a folder (rekordbox, OneLibrary) or an
    // Engine playlist holding others, it stays with everything in it, and
    // what it lists counts as another playlist's: no track goes on such a
    // library's word, and one it lists stays. The page is told before
    // (deleteWithTracksPlanned's leftAlone) and when it is staged
    // (stagedWithNote), and the save's summary says it again. Refused, as
    // the plain delete is, when nothing but such nodes has the name, or
    // while a create of it waits for Save (madeBySaveRefusal): when asked,
    // and again when the stick has been read.
    //
    // planDeleteWithTracks reads what that comes to and says it with
    // deleteWithTracksPlanned, for the page to ask with; nothing is
    // staged. deletePlaylistWithTracks stages it: the playlist's delete,
    // from every library that has it, and behind it the delete of the
    // tracks (DeleteTracksChange::forPlaylist, which checks each again at
    // Save). Refused when a library on the stick cannot be read: what its
    // playlists still use is then not known. keepPlaylist takes both back.
    Q_INVOKABLE bool planDeleteWithTracks(const QString &rekordboxPath, const QString &enginePath, const QString &playlist,
                                          const QStringList &titles = {});
    // `confirmedTracks` is how many tracks the user agreed to let go (the
    // number planDeleteWithTracks said): the stick is read again, and if
    // more would go by now nothing is staged and the error says so. Below
    // 0, any number. `agreedFiles`, the plan's "files", says which they
    // are: as few as before, but another one among them, is refused as well,
    // with its name (#652).
    Q_INVOKABLE bool deletePlaylistWithTracks(const QString &rekordboxPath, const QString &enginePath,
                                              const QString &playlist, int confirmedTracks = -1,
                                              const QStringList &titles = {}, const QStringList &agreedFiles = {});
    // The playlist is staged to be deleted with its tracks.
    Q_INVOKABLE bool isTracksDeleteStaged(const QString &playlist) const;
    // The file is one a playlist staged so takes with it, and no add
    // staged in this batch puts it into another playlist.
    // Or it is staged to go by itself (deleteTrack), whatever adds it.
    Q_INVOKABLE bool isTrackDeleteStaged(const QString &filePath) const;
    // Deleting one track from every library on the stick, playlists and
    // all; its file goes onto the list Free Up Space deletes from.
    // planDeleteTrack reads what that comes to and says it with
    // deleteTrackPlanned, for the page to ask with; deleteTrack stages it,
    // `playlistsNamed` being the plan's "named". Written after the
    // batch's other edits of the track, which can all stay staged: they
    // land and go with it. Refused, by both: a library that cannot be
    // read, a streaming track, one an import still waits to save, one that
    // goes with its playlist already.
    Q_INVOKABLE bool planDeleteTrack(const QString &rekordboxPath, const QString &enginePath, const QString &filePath,
                                     const QString &title);
    Q_INVOKABLE bool deleteTrack(const QString &rekordboxPath, const QString &enginePath, const QString &filePath,
                                 const QString &title, const QStringList &playlistsNamed);
    // The same for several, with one look at the stick for all: `tracks`
    // are maps of filePath and title, and for deleteTracks also `named`, of
    // the plan's tracks. planDeleteTracks says what goes and what is left
    // out with deleteTracksPlanned (`asked` comes back in it), and is
    // refused where none can go. deleteTracks stages a delete for each, to
    // be kept or saved as by deleteTrack, or none: one that cannot go by
    // then refuses them all.
    Q_INVOKABLE bool planDeleteTracks(const QString &rekordboxPath, const QString &enginePath,
                                      const QVariantList &tracks, const QVariantMap &asked = {});
    // The stick is being read for one of these two questions. Another asked
    // for meanwhile is not taken: it would take the place of the first.
    Q_INVOKABLE bool preparesDeleteQuestion() const;
    Q_INVOKABLE bool deleteTracks(const QString &rekordboxPath, const QString &enginePath, const QVariantList &tracks);
    Q_INVOKABLE void keepTrack(const QString &filePath);
    Q_INVOKABLE void keepTracks(const QVariantList &tracks);
    // Staged by deleteTrack, not with a playlist's tracks.
    Q_INVOKABLE bool isTrackChosenForDelete(const QString &filePath) const;
    // `titles`, here and for addToPlaylist and moveInPlaylist: the
    // playlist's, from the top level down, as shown. A library where the
    // path is a playlist of other titles is left alone, which
    // stagedWithNote says; without them, and the libraries holding two
    // that read the same, the edit is refused (#324).
    // A track staged to leave the playlist already is left as it is: that
    // removal may be half of a move, and a plain one in its place would
    // outlive the move taken back.
    Q_INVOKABLE bool removeFromPlaylist(const QString &rekordboxPath, const QString &enginePath, const QString &playlist,
                                        const QString &filePath, const QString &title, const QStringList &titles = {});
    // The same for several tracks ({filePath, title} each): one look at the
    // stick, and staged together or not at all (#564).
    // Of a track that is staged into `playlist` the add is taken back, of a
    // move the whole move (movesTakenBack): a removal beside it would leave
    // the track in neither playlist. It is taken out as well only when the
    // library shown has it there.
    Q_INVOKABLE bool removeTracksFromPlaylist(const QString &rekordboxPath, const QString &enginePath,
                                              const QString &playlist, const QVariantList &tracks,
                                              const QStringList &titles = {});
    // The file at the end of `playlist` in every library on the stick
    // that has it (or will: one staged to be created), or at `toIndex`
    // (from 0, its place after the add) when one is given: one change
    // either way. Staging it again replaces the add staged before.
    // Remembers the playlist as lastAddPlaylist.
    //
    // A file some library holding the playlist has no row for (a track
    // rekordbox exported that Engine has not been synced to yet) is not
    // staged at once: the add would leave that library alone, and its
    // player would show the playlist short. additionNeedsLibraries asks
    // the page, which answers addAnyway() or dropAddition(). `moveFrom`,
    // when given, is the playlist the track is moved out of (the drag
    // card's Move): its removal is staged with the add, after it, or not
    // at all. It leaves that playlist only in the libraries where the add
    // goes in, so none loses the track; the question, or stagedWithNote,
    // names the ones where it stays.
    Q_INVOKABLE bool addToPlaylist(const QString &rekordboxPath, const QString &enginePath, const QString &playlist,
                                   const QString &filePath, const QString &title, int toIndex = -1,
                                   const QString &moveFrom = QString(), const QStringList &titles = {},
                                   const QStringList &moveFromTitles = {});
    // The same for several tracks ({filePath, title} each), at the end of
    // `playlist` in this order (#564): one look at the stick, and staged
    // together or not at all, with their removals from `moveFrom`. One
    // question (additionsNeedLibraries) for all that some library lacks.
    Q_INVOKABLE bool addTracksToPlaylist(const QString &rekordboxPath, const QString &enginePath, const QString &playlist,
                                         const QVariantList &tracks, const QString &moveFrom = QString(),
                                         const QStringList &titles = {}, const QStringList &moveFromTitles = {});
    // The page's answers to additionsNeedLibraries, by the `ask` it named:
    // all that some library with the playlist has, only those that every
    // one has, or none.
    Q_INVOKABLE void addAllAnyway(int ask);
    Q_INVOKABLE void addOnlyThoseEverywhere(int ask);
    Q_INVOKABLE void dropAdditions(int ask);
    // For tests: how many looks at the stick's playlists were started.
    Q_INVOKABLE int lookupsStarted() const { return m_lookupsStarted; }
    // The page's answers to additionNeedsLibraries, by the playlist and
    // file it named.
    Q_INVOKABLE void addAnyway(const QString &playlist, const QString &filePath);
    Q_INVOKABLE void dropAddition(const QString &playlist, const QString &filePath);
    // For the same question: where the track stays in the playlist it is
    // moved from, and why, in words; "" when it stays nowhere.
    Q_INVOKABLE QString stayingNote(const QString &playlist, const QString &filePath) const;
    // Every ask still waiting answered "Don't add" at once: the page is
    // being left (its "Open Sync"). waitingAdditionsDropped follows.
    Q_INVOKABLE void dropWaitingAdditions();
    // The add taken back. Of a move, the whole move: the removal alone
    // would leave the track in neither playlist. (keepInPlaylist() takes
    // back the removal alone, and the track is in both.)
    Q_INVOKABLE void keepOutOfPlaylist(const QString &playlist, const QString &filePath);
    // The same for several tracks ({filePath, title} each), told once, and
    // movesTakenBack where some were moves.
    Q_INVOKABLE void keepTracksOutOfPlaylist(const QString &playlist, const QVariantList &tracks);
    // The staged add into `playlist` is half of a move: keepOutOfPlaylist()
    // also keeps the track where it was.
    Q_INVOKABLE bool isMovedInto(const QString &playlist, const QString &filePath) const;
    // How many of these are.
    Q_INVOKABLE int movesAmong(const QString &playlist, const QVariantList &tracks) const;
    Q_INVOKABLE bool isAdditionStaged(const QString &playlist, const QString &filePath) const;
    // The file to `toIndex` (from 0) in `playlist`'s order as Browse shows
    // it, in every library on the stick that has the playlist. Moving it
    // again replaces the move staged before.
    Q_INVOKABLE bool moveInPlaylist(const QString &rekordboxPath, const QString &enginePath, const QString &playlist,
                                    const QString &filePath, const QString &title, int toIndex,
                                    const QStringList &titles = {});
    // The same for several in one step, all or none: each {filePath, title,
    // toIndex}, made in this order, as ScanController::movesToGap() has
    // them. One with toIndex -1 needs no move: one staged before goes. One
    // with "carried" is moved again only to stay where it is shown.
    Q_INVOKABLE bool moveTracksInPlaylist(const QString &rekordboxPath, const QString &enginePath, const QString &playlist,
                                          const QVariantList &tracks, const QStringList &titles = {});
    Q_INVOKABLE void keepPositionInPlaylist(const QString &playlist, const QString &filePath);
    Q_INVOKABLE void keepPositionsInPlaylist(const QString &playlist, const QVariantList &tracks);
    Q_INVOKABLE bool isMoveStaged(const QString &playlist, const QString &filePath) const;
    // Tracks staged into `playlist` less those staged out of it: what its
    // count becomes at Save.
    Q_INVOKABLE int trackCountChange(const QString &playlist) const;
    // A track is staged into, out of or within `playlist`.
    Q_INVOKABLE bool isPlaylistEdited(const QString &playlist) const;
    Q_INVOKABLE void keepPlaylist(const QString &playlist);
    Q_INVOKABLE void keepInPlaylist(const QString &playlist, const QString &filePath);
    Q_INVOKABLE void keepTracksInPlaylist(const QString &playlist, const QVariantList &tracks);
    Q_INVOKABLE bool isPlaylistStaged(const QString &playlist) const;
    Q_INVOKABLE bool isRemovalStaged(const QString &playlist, const QString &filePath) const;
    // Save takes the track out of `playlist` in the library shown: its
    // removal reaches that one, and it was not added again after.
    Q_INVOKABLE bool leavesPlaylist(const QString &playlist, const QString &filePath) const;

    // Renames `playlist` (its last segment; an Engine playlist's children
    // follow it) to `newName`, trimmed, in every library on the stick that
    // has it; a library where the node at that path is a folder keeps its
    // name, the page told (stagedWithNote), and none but those is a
    // refusal. Refuses a name that is empty or holds "/" or ";", one the
    // stick has at the new path, a new playlist's or another rename's name, a
    // playlist inside a folder being renamed or a folder holding one, and
    // a second rename of a playlist edited under its new name since. So is
    // one after which a playlist inside it would read as one the stick has.
    //
    // How the edits after a rename find the playlist. Browse shows the new
    // name at once, so every later edit is asked for under it, while the
    // stick still has the old one until Save. Save applies the changes in
    // the order they were staged, so the rename is written before every
    // edit asked for after it, and those edits must address the playlist
    // by its new name. Each edit is therefore looked up on the stick by
    // the path it has there now (stickPathOf: the new name mapped back to
    // the old, for the playlists inside it too, which the stick's tree
    // names: one only spelled as if inside keeps its own), and staged under
    // the name
    // shown, which is the one the stick has by its turn. An edit staged
    // before the rename keeps the old name, and is written before it. The
    // queries take either name (namesOf). Taking the rename back
    // (keepPlaylistName) takes back the edits addressed to the new name,
    // which would find nothing at Save; a second rename would leave them
    // addressing a name the first never gives it, so it is refused while
    // there are any.
    //
    // A playlist staged to be created is renamed in place: its create and
    // every edit staged into it are staged again under the new name, in
    // their order. Nothing of it is on the stick to rename.
    //
    // `titles` names the playlist from the top level, as the list shows it:
    // the new path is its folders' titles and the new name. A path with a
    // "/" and no titles that spell it is refused, since a title may hold
    // a "/" (#324).
    Q_INVOKABLE bool
    renamePlaylist(const QString &rekordboxPath, const QString &enginePath, const QString &playlist, const QString &newName, const QStringList &titles = {});
    // Renames the folder `titles` (from the top level) to `newName` in
    // every library on the stick (#405): a folder in rekordbox and
    // OneLibrary, in Engine the playlist that holds the others; what it
    // holds goes along. Staged as a playlist rename is, shown under the
    // new name, taken back by keepPlaylistName (either name). Refused,
    // with errorMessage saying why, while anything at or in it waits for
    // Save, or where the new name is taken.
    Q_INVOKABLE bool renameFolder(const QString &rekordboxPath, const QString &enginePath, const QStringList &titles,
                                  const QString &newName);
    // Takes a rename back, the playlist named by either name.
    Q_INVOKABLE void keepPlaylistName(const QString &playlist);
    Q_INVOKABLE bool isRenameStaged(const QString &playlist) const;

    // Moves a playlist or folder (with everything in it) into a folder or
    // to the top level, before a sibling or last; the same folder is a
    // reorder (MovePlaylistChange). Each is named by its titles from the
    // top level down, as the stick has them: `playlistTitles` the node,
    // `parentTitles` the folder (empty: the top level), `beforeSibling`
    // the title it lands before in that folder (empty: last). Every check
    // against the libraries is made at Save, before the first write; here
    // only what can be told from the titles. Moves stack: the titles name
    // the tree as the moves and new folders staged before leave it (as
    // the list shows it), and Save applies them in that order. Moves and
    // new folders are staged beside other playlist edits: one Save click
    // writes the other edits first, as one save with its own backup, and
    // then the moves and new folders, as a second (LibraryEditSession).
    // The other edits name playlists by their paths before the moves, so
    // they need no renaming; an edit that would make, rename or delete a
    // name a staged move or new folder relies on is refused
    // (treeNameConflict). Only Discard takes a staged move back, with
    // everything else staged.
    Q_INVOKABLE bool movePlaylist(const QString &rekordboxPath, const QString &enginePath,
                                  const QStringList &playlistTitles, const QStringList &parentTitles,
                                  const QString &beforeSibling);
    // movePlaylist, with `onRefused` called wherever the move is refused,
    // at once or later in the lookup's callback: createFolderHolding uses
    // it to take the new folder back when the move into it is refused.
    // `onStaged`, when given, runs with the move's change id once it is
    // staged (movePlaylistInOrder stages the folder's new order then).
    bool movePlaylistWithRefusal(const QString &rekordboxPath, const QString &enginePath,
                                  const QStringList &playlistTitles, const QStringList &parentTitles,
                                  const QString &beforeSibling, const std::function<void(const QString &)> &onRefused,
                                  const std::function<void(const QString &)> &onStaged = {});
    // Puts the children of the folder `folderTitles` (titles from the top
    // level down; empty: the top level) into the order `orderTitles` (the
    // children's own titles, as Browse shows them after the drop) in every
    // library on the stick (ReorderPlaylistsChange, #384). `draggedTitle`
    // is the row dragged. One per folder: staged again, it replaces the
    // earlier order. Refused at once for a title the order holds twice, a
    // dragged row two playlists of one name could be, or a folder staged
    // for delete; a rename or delete inside the folder staged after it is
    // refused until it is saved or discarded (treeNameConflict).
    Q_INVOKABLE bool reorderPlaylists(const QString &rekordboxPath, const QString &enginePath,
                                      const QStringList &folderTitles, const QStringList &orderTitles,
                                      const QString &draggedTitle);
    // `pairedMove`: the titles of the playlist movePlaylistInOrder moved in
    // for this order. The order is kept with that mark, so a replay after a
    // crash takes both or neither, as the drop did.
    bool reorderPlaylistsWithRefusal(const QString &rekordboxPath, const QString &enginePath,
                                     const QStringList &folderTitles, const QStringList &orderTitles,
                                     const QString &draggedTitle, const std::function<void(const QString &)> &onRefused,
                                     const QStringList &pairedMove = {});
    // A drop between two rows of another folder (#384): the row moved in
    // last (movePlaylist with no sibling, which no library can refuse for
    // a sibling it lacks), then that folder put in `orderTitles` order
    // (reorderPlaylists). A refused order takes the move back too, so a
    // drop stages both or neither.
    Q_INVOKABLE bool movePlaylistInOrder(const QString &rekordboxPath, const QString &enginePath,
                                         const QStringList &playlistTitles, const QStringList &parentTitles,
                                         const QStringList &orderTitles);
    // Creates an empty folder inside the folder `parentTitles` (titles from
    // the top level down, as movePlaylist's; empty: the top level), last
    // there (CreateFolderChange). The parent may be a folder staged before
    // it. It may be the target of a move or new folder staged after it.
    Q_INVOKABLE bool createFolder(const QString &rekordboxPath, const QString &enginePath, const QString &name,
                                  const QStringList &parentTitles = {});
    // createFolder, and the row `moveTitles` names (from the top level
    // down, as movePlaylist's) moved into the new folder: the two edits
    // staged through the same paths as createFolder and movePlaylist, the
    // folder first, then the move into it, so one Save writes one folder
    // holding the row. Refused as createFolder is when the name cannot be
    // used, and refused as movePlaylist is when the move into the new
    // folder cannot be (the new folder takes the dragged row's own name,
    // say): then neither edit is staged, and the message says why.
    Q_INVOKABLE bool createFolderHolding(const QString &rekordboxPath, const QString &enginePath, const QString &name,
                                         const QStringList &parentTitles, const QStringList &moveTitles);
    // True for a folder this controller made and saved in this session.
    // An empty Engine folder reads back as a playlist (Engine keeps no
    // folder flag), so the list asks this to keep showing it as a folder.
    // Read again when pendingRevision moves; known until the app closes.
    Q_INVOKABLE bool madeAsFolder(const QString &path) const { return madeAs(path, true); }
    // The moves and new folders staged, in the order they will be written,
    // for the playlist list to show them before Save: {kind: "move",
    // titles, parent, before} (the titles of movePlaylist's arguments, as
    // lists) or {kind: "folder", name, parent} (parent: the titles of the
    // folder it goes into, empty for the top level) or {kind: "order",
    // parent, order, dragged} (a folder's new order: its titles, its
    // children's titles in the new order, the row dragged). Read again
    // when pendingRevision moves.
    Q_INVOKABLE QVariantList stagedTreeEdits() const;

    // Deleting a folder: the folder `titles` names (from the top level
    // down, as the list shows it) and everything in it go, the playlists
    // inside as Browse's delete takes a playlist (DeletePlaylistChange,
    // written with the other playlist edits), then every folder from the
    // deepest up (DeleteFolderChange, written with the moves and new
    // folders). Tracks stay on the stick, listed under All tracks.
    // Nothing is written before Save. planFolderDelete reads what the
    // folder holds now and says it (folderDeletePlanned: path, name,
    // titles, playlists, subfolders, contents), for the page to ask;
    // deleteFolder stages it, refused unless the folder still holds what
    // `contents` (the plan's, as it was shown) says, and every change it
    // stages is refused at Save when the folder is no longer so then.
    // Refused while an edit waits inside the folder, or a move or new
    // folder relies on it.
    Q_INVOKABLE bool planFolderDelete(const QString &rekordboxPath, const QString &enginePath,
                                      const QStringList &titles);
    Q_INVOKABLE bool deleteFolder(const QString &rekordboxPath, const QString &enginePath, const QStringList &titles,
                                  const QStringList &contents);
    // Takes a folder's delete back, everything staged with it; `path` the
    // folder's titles joined by "/", or anything inside it.
    Q_INVOKABLE void keepFolder(const QString &path);
    // The folder at `path` (titles joined by "/") waits to be deleted, on
    // its own or with a folder holding it.
    Q_INVOKABLE bool isFolderDeleteStaged(const QString &path) const;
    // Takes back a new folder staged by this page (path: its titles
    // joined by "/"), and with it this page's edits that rely on it: the
    // moves into, out of or beside it, the folders and playlists made in
    // it, and the tracks staged into those. Refused while another page's
    // edit relies on it.
    Q_INVOKABLE bool dropNewFolder(const QString &path);

    // What is staged outlives a crash. Every time it changes, the whole
    // batch is written to this machine (StagedEditsStore) as the calls
    // above that staged it, in their order; when nothing is staged the
    // file goes, so a full save or a discard leaves none and a partial
    // save leaves what it did not write. A crash leaves the last batch.
    //
    // The batch Seabass last kept for this stick and never saved, as
    // {count, stickLabel, savedAtUtc}; empty when there is none.
    Q_INVOKABLE QVariantMap leftOverEdits(const QString &rekordboxPath, const QString &enginePath);
    // Stages it again by making the same calls in the same order, with
    // these paths and the stick's files under its mount point of the day.
    // Each is looked up on the stick again, so an edit the stick no longer
    // allows (a playlist the player deleted meanwhile) is refused as a
    // fresh one would be, and the rest go on. Busy while it runs; then
    // leftOverEditsKept, and errorMessage names what could not be kept.
    // An add confirmed past "Not in every library" is not asked again.
    // Refused (false) while anything is staged into the stick.
    Q_INVOKABLE bool keepLeftOverEdits(const QString &rekordboxPath, const QString &enginePath);
    Q_INVOKABLE void discardLeftOverEdits(const QString &rekordboxPath, const QString &enginePath);
    // Where the batch for this stick is kept.
    Q_INVOKABLE QString leftOverEditsFile(const QString &rekordboxPath, const QString &enginePath);

signals:
    void errorMessageChanged();
    // A create asked for with createPlaylist is staged (its lookup
    // confirmed the name): `playlist` is the trimmed name. Nothing is
    // staged when the lookup refuses; that sets errorMessage instead.
    void createStaged(const QString &playlist);
    // The opposite: a create asked for with createPlaylist was refused
    // after its lookup came back (a library on the stick has the name, or
    // the session would not take the change): `playlist` is the trimmed
    // name. Nothing is staged, so a caller waiting for createStaged of that
    // name must let go of whatever it held for it.
    void createRefused(const QString &playlist);
    void lastAddPlaylistChanged();
    void busyChanged();
    void lastSavedSummaryChanged();
    void libraryShownChanged();
    void pendingChanged();
    // A save wrote at least one of these edits: the page should rescan.
    void playlistsSaved();
    // A save finished without writing (or the stick changed): what the page
    // took for a reveal at aboutToSave must not outlive it, or a later Undo
    // Last Save (which emits playlistsSaved, not aboutToSave) would reveal it.
    void saveWroteNothing();
    // The stick's session is about to save (LibraryEditSession::aboutToSave):
    // the page takes what it needs of the staged edits before they apply.
    void aboutToSave();
    // An add asked for is waiting: `missingLibraries` (display names:
    // "rekordbox", "OneLibrary", "Engine") hold the playlist but have no
    // row for the file; `addedLibraries` the ones the add would reach;
    // `folderLibraries` have a folder of that name, which takes no
    // tracks. Nothing is staged until addAnyway().
    void additionNeedsLibraries(const QString &playlist, const QString &filePath, const QString &title,
                                const QStringList &missingLibraries, int toIndex, const QStringList &addedLibraries,
                                const QStringList &folderLibraries);
    // The same for several tracks asked for at once, one question for them
    // all: `ask` (for the answers), playlist, tracks (how many were asked
    // for), lacking (how many some library lacks), everywhere (how many
    // none does), nowhere (how many no library with the playlist has: never
    // added), missingLibraries, folderLibraries, addedLibraries (the ones
    // with every lacking track), alike (the lacking ones are lacking in
    // the same libraries, so "in addedLibraries only" is so for each), and
    // stays (where moved tracks stay in their playlist, as stayingNote).
    void additionsNeedLibraries(const QVariantMap &question);
    // What planDeleteWithTracks found: playlist, libraries (display names
    // of the ones the playlist is deleted from), leftAlone (in words, the
    // ones it stays in, or ""), going and staying (tracks that
    // would be deleted, and ones another playlist keeps), withoutFile
    // (streaming rows: nothing to delete), megabytes (the files going,
    // rounded up; 0 when no size is known).
    void deleteWithTracksPlanned(const QVariantMap &plan);
    // What planDeleteTrack found: filePath, title, libraries (names of the
    // ones that list it), playlists (full paths as Browse shows them once
    // this batch is saved), named (for deleteTrack, not to show),
    // megabytes (rounded up; 0 when no size is known).
    void deleteTrackPlanned(const QVariantMap &plan);
    // What planDeleteTracks found: tracks (each filePath, title and named),
    // leftOut (each title and why, in a few words), libraries, playlists and
    // megabytes of all that go together, sizesUnknown (how many of them no
    // library knows the size of), twins (how many of the files Free Up Space
    // keeps for now, beside a track of almost the same file name that
    // stays), twinsGoing (how many have one that goes too), doubles (how many rows named a file counted already).
    void deleteTracksPlanned(const QVariantMap &plan);
    // What planFolderDelete found: path (titles joined by "/"), name,
    // titles, playlists (how many go with it), subfolders and contents
    // (what it holds, folderEntries(): for deleteFolder, not to show).
    void folderDeletePlanned(const QVariantMap &plan);
    // An edit asked for is staged, and leaves some library alone that the
    // person may have expected it to reach (a folder of the playlist's
    // name): `message` says which, and why, for the page to show.
    void stagedWithNote(const QString &message);
    // Staged moves were taken back with something else (the playlist they
    // go to deleted, a save cancelled): `message` says the tracks stay.
    void movesTakenBack(const QString &message);
    // A new playlist, folder or name is staged beside one the stick or this
    // session has already that differs from it only in capitals (#512):
    // `message` says which, why it matters and what to do, for the page to
    // show. Never sent for a name that is the same with its accents stored
    // another way: that one is refused, as the same spelling is.
    void stagedBesideLookAlike(const QString &message);
    // The asks additionNeedsLibraries and additionsNeedLibraries made are
    // void: the session was discarded, the stick changed, or dropWaitingAdditions. The page
    // drops what it still has queued, and an answer to one does nothing.
    void waitingAdditionsDropped();
    // keepLeftOverEdits is done: `kept` of `total` edits are staged again,
    // and `refusals` say why the others are not.
    void leftOverEditsKept(int kept, int total, const QStringList &refusals);
    // The staged edits could not be written to this computer (`file`), so a
    // crash would take them.
    void stagedEditsNotKept(const QString &file);

private:
    bool attachSession(const QString &rekordboxPath, const QString &enginePath);
    QStringList importMadePlaylists() const;
    // Queues a lookup of `playlist` on the stick; `then` runs on the GUI
    // thread with what it found, unless a save is writing by then.
    void lookUp(const QString &rekordboxPath, const QString &enginePath, const std::string &playlist,
                std::function<void(const PlaylistWhereabouts &)> then);
    // The same, with the rows of `files` (PlaylistWhereabouts::files), and
    // where `also` is when it is given: the playlist they move out of.
    void lookUpWithFiles(const QString &rekordboxPath, const QString &enginePath, const std::string &playlist,
                         const std::string &also, std::vector<std::string> files,
                         std::function<void(const PlaylistWhereabouts &, const PlaylistWhereabouts &)> then);
    // The same, with the playlist's tracks read from every library on the
    // stick as well (PlaylistWhereabouts::tracks).
    void lookUpWithTracks(const QString &rekordboxPath, const QString &enginePath, const std::string &playlist,
                          const std::optional<domain::PlaylistPath> &path,
                          std::function<void(const PlaylistWhereabouts &)> then);
    // The reasons a delete with tracks cannot go ahead on what was read,
    // set as the error; false when there is one.
    bool tracksDeletable(const QString &playlist, const PlaylistWhereabouts &where,
                         const std::optional<domain::PlaylistPath> &path);
    // The same for two paths read in one turn, a move's or a rename's old
    // and new; `withReach` reads what a rename takes along as well
    // (PlaylistWhereabouts::reach), from every library when `folderReach`
    // (a folder rename, renameReach()). `refused`, when given, runs with the
    // reason wherever the lookup ends without calling `then` (the stick
    // unreadable, a worker that threw, a session no longer attachable): a
    // caller that staged something ahead of it takes that back there.
    void lookUp(const QString &rekordboxPath, const QString &enginePath, const std::string &playlist,
                const std::string &also, std::function<void(const PlaylistWhereabouts &, const PlaylistWhereabouts &)> then,
                bool withReach = false, std::function<void(const QString &)> refused = {},
                const std::optional<domain::PlaylistPath> &path = {}, bool folderReach = false,
                bool withSmartlists = false);
    // The same for a folder: what it holds (PlaylistWhereabouts::folder).
    void lookUpFolder(const QString &rekordboxPath, const QString &enginePath, const std::vector<std::string> &titles,
                      std::function<void(const PlaylistWhereabouts &)> then);
    // The same for the node these titles name from the top level down,
    // never by a joined path (playlistWhereaboutsByTitles): a title may
    // hold a "/" (#324). `refused` as for lookUp.
    void lookUpByTitles(const QString &rekordboxPath, const QString &enginePath, const std::vector<std::string> &titles,
                        std::function<void(const PlaylistWhereabouts &)> then,
                        std::function<void(const QString &)> refused);
    // What deleting the folder at `path` stages, from what the stick
    // holds: the playlists inside, then the folders from the deepest up,
    // each with the libraries holding it; or why it cannot.
    struct FolderStep
    {
        std::vector<std::string> titles;
        std::string path;  // spelled as the library spells it
        QStringList libraries;
    };
    struct FolderPlan
    {
        QString refusal;
        std::vector<FolderStep> playlists;
        std::vector<FolderStep> folders;
    };
    FolderPlan planFolder(const QString &path, const PlaylistWhereabouts &where) const;
    // Why the folder at `path` cannot be deleted now, before the stick is
    // read: already staged, edits waiting inside it, a tree edit relying
    // on it. Empty when it can.
    QString folderDeleteBlocked(const QString &path) const;
    // Why an edit of `names` cannot be staged now: a folder holding one
    // of them waits to be deleted. `what` opens the refusal. Empty when
    // it can.
    QString folderDeleteRefusal(const QStringList &names, const QString &what) const;
    // The same for adding, moving or removing a track: also when one of
    // the playlists itself waits to be deleted.
    QString trackEditGoingRefusal(const QStringList &names, const QString &what) const;
    void runNextLookup();
    void onLookupFinished();
    void setBusy(bool busy);
    // Tallies one change the running save applied (by its id), and words
    // the tally once the save is done.
    void noteApplied(const QString &changeId);
    QString describeApplied() const;
    QString describePlaylistsApplied() const;
    // The same for a save that touched one folder or playlist, in a
    // sentence about it: Folder "Sub" deleted from "Track IDs".
    QString describeAppliedOne(const QString &subject) const;
    void setErrorMessage(const QString &message, bool trackStays = false);
    // stagedWithNote(message), unless kept calls are being made again.
    void notify(const QString &message);
    // An add takes the removals that move its track there along (see
    // movedOutFor).
    void unstage(const QString &changeId);
    // The staged removals that belong to the add `addId`.
    QStringList movedOutFor(const QString &addId) const;
    // unstage in the session it was staged in, which attachSession may have
    // since moved on from (a refused move takes a folder staged for it back
    // there).
    void unstageIn(LibraryEditSession *session, const QString &changeId);
    // Takes back every staged move into `playlist`, which is to be deleted:
    // the tracks stay where they are. Says so in a sentence, "" when there
    // was none. The caller tells the page what is staged now.
    QString takeBackMovesInto(const QString &playlist);
    // Drops from m_newPlaylists every name whose create is no longer
    // staged, and from m_additions, m_removals and m_moves every change
    // that is not.
    void forgetUnstagedNewPlaylists();
    // The path a playlist shown as `shown` has on the stick now: a staged
    // rename's new path mapped back to its old one, for the playlists the
    // stick's tree holds in it too (Rename::inside), never for one only
    // spelled as if inside (#324).
    QString stickPathOf(const QString &shown) const;
    // Why an edit of these paths (playlists or folders, as Browse shows
    // them) is refused: one is a path a staged rename takes away ("Box/Zed"
    // once "Box" waits to be renamed "Crate"), where Save would find
    // nothing and the edit would be lost. Under the new name the rename
    // gives it, and it is edited there. Only playlists the rename takes
    // along (Rename::inside); the renamed one itself and a playlist only
    // spelled as if inside are left to the other checks. Empty when none is.
    QString oldNameRefusal(const QStringList &shown) const;
    // Why a move or a new folder into `target` is refused: Browse shows
    // it by the name a staged rename gives it (or inside such a folder),
    // and the stick has it under the old name until Save. Empty when not.
    QString renamedTargetRefusal(const QString &target) const;
    // The same for its titles as shown; nothing when they do not spell
    // `shown` (or none were given).
    std::optional<domain::PlaylistPath> stickTitlesOf(const QString &shown, const QStringList &titles) const;
    // The titles it has when a change staged now is applied, the renames
    // staged before it done: the ones shown, else those the libraries
    // agree on. keptTitles() spells them for the kept request.
    std::optional<domain::PlaylistPath> titlesAtSave(const QString &shown, const QStringList &titles,
                                                     const PlaylistReach &reach) const;
    QString keptTitles(const QString &shown, const QStringList &titles, const PlaylistReach &reach) const;
    static QString joinedForKeeping(const std::optional<domain::PlaylistPath> &path);
    // An edit of `playlist` was staged that leaves these libraries alone,
    // where it is another playlist of the same spelling (#324).
    // `staged`: how many edits of it were staged just now.
    void sayOthersStay(const QString &playlist, const QStringList &others, std::size_t staged);
    struct Rename;
    // The staged rename stickPathOf maps `shown` through, or none.
    const Rename *renameGiving(const QString &shown) const;
    // The edits staged under a name `rename` gives: the renamed
    // playlist's own and those of the playlists inside it, which were
    // looked up through it (#324).
    std::vector<QString> editsUnder(const Rename &rename) const;
    // `shown` and, when a rename maps it, the stick's path: the names an
    // edit of it may have been staged under.
    QStringList namesOf(const QString &shown) const;
    // Whether `path` is `folder` or spelled below it. The spelling alone:
    // a title may hold "/", so a match refuses an edit, or at most takes
    // back one that waits for Save. Rename::gives(), which what Save writes
    // does go by, asks the tree as well.
    static bool within(const QString &path, const QString &folder);
    // The edits staged under a name at or spelled below `path`.
    std::vector<QString> editsAddressing(const QString &path) const;
    // The edits staged under a name `addresses` takes.
    std::vector<QString> editsAddressing(const std::function<bool(const QString &)> &addresses) const;
    // The edits staged under the playlist `playlist`, and that name only:
    // a title that starts with its name and "/" may be another playlist
    // beside it (#324). Those of the playlists inside a renamed one:
    // editsUnder.
    std::vector<QString> editsOfPlaylist(const QString &playlist) const;
    // The new folder this page staged at `path`, and what this page made
    // in it or moved into it, as paths. Found by titles: nothing on the
    // stick is inside a folder Save has yet to make, and a title holding
    // "/" may only spell a path inside it (#324). `moved`, if given, gets
    // those moved into it, whose own contents are on the stick.
    QStringList newFolderHolds(const QString &path, QStringList *moved = nullptr) const;
    // A staged new playlist renamed in place (see renamePlaylist).
    void renameNewPlaylist(const QString &playlist, const QString &renamed);
    // One track of an add or a removal.
    struct PlaylistTrack
    {
        QString filePath;
        QString title;
        int toIndex = -1;
        // Confirmed past "Not in every library" (addAnyway, or kept so).
        bool anyway = false;
        // Found by the lookup: in every library the playlist is in, or in
        // none of them.
        bool everywhere = false;
        bool nowhere = false;
        // The libraries on the stick with a row for it.
        QStringList withFile;
    };
    using PlaylistTracks = std::vector<PlaylistTrack>;
    static PlaylistTracks tracksOf(const QVariantList &tracks);
    static std::vector<std::string> filesOf(const PlaylistTracks &tracks);
    // The ids of the staged adds of these files into `playlist`, by file.
    std::map<QString, QString> addsStagedInto(const QString &playlist, const PlaylistTracks &tracks) const;
    // The removals that belong to these: each half of a move.
    std::vector<std::pair<QString, QString>> movedOutForAll(const std::map<QString, QString> &adds) const;  // id, file
    // These taken back in one step with the removals that belong to them.
    // How many of them were moves.
    std::size_t takeBackAdds(const std::map<QString, QString> &adds);
    // Those of `ids` that are staged taken back in one step, told once.
    void takeBackStaged(const QStringList &ids);
    // `tracks` less those staged out of `playlist` and not added to it
    // again since.
    PlaylistTracks withoutLeaving(const QString &playlist, const PlaylistTracks &tracks) const;
    // `tracks` without those `refusal` has a reason against. Asked for by
    // the page, one such refuses them all: the reason is the error, with
    // "none is <done>" for several, and nothing is returned. Kept ones made
    // again are refused one by one, as they would be on their own; nothing
    // is returned when none is left.
    std::optional<PlaylistTracks> withoutRefused(PlaylistTracks tracks, const QString &done,
                                                 const std::function<QString(const PlaylistTrack &)> &refusal);
    // Taking tracks out of a playlist, with what its lookup found.
    struct PendingRemoval
    {
        QString playlist;
        QStringList libraries;
        OnlyPlaylist only;
        // The library shown as it was asked for (shownForEdit()).
        QString shown;
    };
    // Nothing when the lookup says it cannot be done (the error says why).
    // `path`: the playlist's titles on the stick as it was looked up.
    std::optional<PendingRemoval> removalFrom(const QString &playlist, const QStringList &titles,
                                              const std::optional<domain::PlaylistPath> &path,
                                              const PlaylistWhereabouts &where);
    // An add as asked for, with the libraries its lookup found.
    struct PendingAdd
    {
        QString rekordboxPath;
        QString enginePath;
        QString playlist;
        PlaylistTracks tracks;
        QString moveFrom;
        QStringList libraries;
        // Asked through addToPlaylistMakingItWhereMissing: the libraries
        // the playlist is made in first (none when it needs no making or
        // its create is staged), and those that had it.
        bool whereMissing = false;
        QStringList createIn;
        QStringList having;
        // Into fewer libraries than the stick has (Edit::partial).
        bool partial = false;
        // The libraries left out because the playlist's path is a folder
        // there, said by the save's summary.
        QStringList folders;
        // Its create was staged when it was looked up: the libraries are
        // every one on the stick.
        bool madeAtLookup = false;
        // Which playlist it is, where a path can read as two (#324), and
        // the titles of moveFrom.
        OnlyPlaylist only;
        QStringList moveFromTitles;
        // Tracks moved: the removals from moveFrom, staged with the adds,
        // each only in the libraries its add goes into (leavesIn()).
        std::optional<PendingRemoval> out;
        // The page was asked, and the question said where they stay.
        bool asked = false;
        // The library shown as it was asked for (shownForEdit()).
        QString shown;
    };
    // The library an edit asked for now is made in: the one shown, or for
    // a kept edit made again the one it was made in then.
    QString shownForEdit() const;
    // Fills in `out` for a move, from what the lookup says of moveFrom
    // (`path`: its titles on the stick). False when the move cannot be
    // made; a kept one goes on as an add, its removals refused.
    bool lookedOut(PendingAdd &add, const std::optional<domain::PlaylistPath> &path, const PlaylistWhereabouts &source);
    // The libraries a moved track is taken out of moveFrom in.
    static QStringList leavesIn(const PendingAdd &add, const PlaylistTrack &track);
    static QString stayingText(const PendingAdd &add);
    // All of its tracks, or none (false).
    bool stageAdd(const PendingAdd &add);
    // Stages `add` as the lookup found its files, or asks the page first.
    void stageOrAsk(PendingAdd add, const PlaylistWhereabouts &where, const QStringList &folders);
    // Keeps `add` waiting and asks the page, unless the same playlist and
    // file are waiting already. `lacking`: the libraries without each track.
    void askAbout(const PendingAdd &add, const std::vector<QStringList> &lacking, const QStringList &folders);
    // addToPlaylist for one track or several, with the page's answer to
    // additionNeedsLibraries given in advance for a track with `anyway` (a
    // kept add, see keepLeftOverEdits).
    bool requestAdd(const QString &rekordboxPath, const QString &enginePath, const QString &playlist,
                    const PlaylistTracks &tracks, const QString &moveFrom, const QStringList &titles,
                    const QStringList &moveFromTitles);
    // addToPlaylistMakingItWhereMissing for the same.
    bool requestAddWhereMissing(const QString &rekordboxPath, const QString &enginePath, const QString &playlist,
                                const PlaylistTracks &tracks, const QString &moveFrom,
                                const QStringList &moveFromTitles);
    bool requestRemoval(const QString &rekordboxPath, const QString &enginePath, const QString &playlist,
                        const PlaylistTracks &tracks, const QStringList &titles);
    // `inPlace`: files whose move staged before goes with it; `carried`:
    // those moved though they are to be deleted.
    bool requestMoves(const QString &rekordboxPath, const QString &enginePath, const QString &playlist,
                      const PlaylistTracks &tracks, const QStringList &titles, const QStringList &inPlace = {},
                      const std::set<QString> &carried = {});
    // Why tracks cannot move out of `moveFrom` into `playlist`, "".
    QString moveOutRefusal(const QString &moveFrom, const QString &playlist, std::size_t tracks) const;
    // Why nothing may be made or added where `playlist` is missing now, ""
    // when it may: a staged delete or rename of it, or the import's create.
    QString whereMissingRefusal(const QString &playlist) const;
    // ...and what the stick says against it, read by a lookup: a name a
    // library holds twice, or a folder at its path.
    static QString whereMissingRefusal(const QString &playlist, const PlaylistWhereabouts &where);
    // Stages the where-missing create of `playlist` in `lacking`; false
    // when the session refuses it.
    bool stageCreateWhereMissing(const QString &rekordboxPath, const QString &enginePath, const QString &playlist,
                                 const QStringList &lacking, const QStringList &having);
    // The track import's create of `playlist` waits in the session.
    bool importMakes(const QString &playlist) const;
    // Why `playlist` may not be deleted, with or without its tracks, while
    // a create of it waits for Save (made where missing, or the import's),
    // or "".
    QString madeBySaveRefusal(const QString &playlist) const;
    // The create of `playlist` made where missing, when nothing staged or
    // asked for goes into it any more.
    void takeBackUnneededCreate(const QString &playlist);
    // Adds waiting for the page's answer, keyed by the playlist and the
    // file as a pair: packed into one string with "|", a playlist "X|Y"
    // made "X" look still needed (#329).
    std::map<std::pair<QString, QString>, PendingAdd> m_waitingAdds;
    // The same for several tracks at once, by the number the page was asked
    // with.
    std::map<int, PendingAdd> m_waitingBatches;
    int m_lastAsk = 0;
    std::size_t asksWaiting() const { return m_waitingAdds.size() + m_waitingBatches.size(); }
    // Stages the batch answered for, less the tracks `leaveOut` takes.
    void answerBatch(int ask, const std::function<bool(const PlaylistTrack &)> &leaveOut);

    QPointer<LibraryEditSession> m_session;
    struct Lookup
    {
        QString rekordboxPath;
        QString enginePath;
        std::string playlist;
        std::string also;  // empty: one path
        std::vector<std::string> files;  // asked of the first path (PlaylistWhereabouts::files)
        std::function<void(const PlaylistWhereabouts &, const PlaylistWhereabouts &)> then;
        bool withTracks = false;  // read the first path's tracks too (PlaylistWhereabouts::tracks)
        // With the tracks or the reach: which playlist, when its titles are
        // known. A rename's is the one it finds, also beside another of
        // that path in one library.
        std::optional<domain::PlaylistPath> path;
        bool withReach = false;  // read what a rename to `also` takes along (PlaylistWhereabouts::reach)
        bool withSmartlists = false;  // count those under Engine's playlist (PlaylistWhereabouts::smartlists)
        bool folderReach = false;  // that reach from every library (renameReach(), a folder rename)
        std::vector<std::string> folderTitles;  // not empty: read what this folder holds instead
        std::vector<std::string> byTitles;  // not empty: find the node of these titles instead
        std::function<void(const QString &)> refused;  // the lookup ended without `then` (see lookUp)
        QStringList tracksToDelete;  // not empty: read what deleting these files comes to instead
        bool asksToDelete = false;  // that is for the question, not to stage it
    };
    std::deque<Lookup> m_lookups;
    int m_lookupsStarted = 0;
    QFutureWatcher<std::pair<PlaylistWhereabouts, PlaylistWhereabouts>> m_lookupWatcher;
    bool m_busy = false;
    // The running save's applied changes: how many of each kind, and the
    // playlists they were in.
    std::map<QString, int> m_appliedKinds;
    std::set<QString> m_appliedPlaylists;
    // The moves this save applied, the path each put a node at to the path
    // it had before the save, and those first paths: a node moved twice
    // in one save is said once.
    std::map<QString, QString> m_appliedMovedTo;
    std::set<QString> m_appliedMoveNodes;
    // Where a folder was made, deleted from or moved to, as (its own name,
    // its folder's path): by kind and path, from the requests' titles.
    std::map<QString, std::pair<QString, QString>> m_appliedWhere;
    // #410: the adds this save found done (the playlist held the track
    // already), by playlist: said apart, never counted as added.
    std::map<QString, int> m_appliedAlreadyIn;
    QString describeAlreadyIn(const QString &leaving) const;
    // ...and the playlists such an add put in the order of the library it
    // was made in (#410 review): said as that, not as "already in".
    std::set<QString> m_appliedReordered;
    // The tracks deleteTrack() took off the stick, each with the files of
    // almost the same name: Free Up Space keeps its file while one of those
    // is a track's still.
    struct AppliedTrackDelete
    {
        QString title;
        std::string file;
        std::vector<std::string> otherFiles;
    };
    std::vector<AppliedTrackDelete> m_appliedTrackDeletes;
    QString describeReordered(const QString &leaving) const;
    void noteWhere(const QString &kind, const QString &subject, const QString &ownName, const QString &parentTitles);
    QString m_lastSavedSummary;
    std::set<QString> m_staged;  // change ids
    // What was made on this stick in this session, a folder (true) or a
    // playlist (false), by the path it has now: what the person made a
    // thing as decides it on every library, also on Engine DJ where an
    // empty folder reads as an empty playlist. No track goes into a folder
    // made, nothing is moved into a playlist made. The last one made at a
    // path wins; a saved rename or move takes its entries along, a saved
    // delete drops them, Undo Last Save and the session's stick going
    // forget them all.
    std::map<QString, bool> m_madeAsFolder;
    // Every folder delete staged by its folder's path: the ids staged
    // with it, in their order (the playlists inside, the folders deepest
    // first, its own last).
    std::map<QString, std::vector<QString>> m_folderDeletes;
    // A saved rename or move of `from` to `to` (a delete when `to` is
    // empty) applied to m_madeAsFolder: at and under `from`.
    void moveMade(const QString &from, const QString &to);
    bool madeAs(const QString &path, bool folder) const;
    // Why nothing can be moved into `target` ("Folder/Sub", empty for the
    // top level), as the stick (`into`) and this session tell; empty when
    // it can, or when only Save can tell (a move or new folder waits).
    QString moveTargetRefusal(const QString &target, const PlaylistWhereabouts &into) const;
    // Why `title` cannot be moved into the folder `parentTitles` (empty:
    // the top level): `there` (looked up by those titles and `title`)
    // finds a playlist or folder of that title in a library that also
    // holds the one moved (`having`), and Save would refuse the whole move
    // for it. Empty when none does. A move staged before that takes that
    // one out of the folder does not change the answer, only its words
    // (save that first).
    QString moveIntoTwinRefusal(const QString &title, const QStringList &parentTitles, const QStringList &having,
                                const PlaylistWhereabouts &there) const;
    // createFolder's checks and staging; `moveTitles` (empty for a plain
    // createFolder) names a row to move into the folder once it is staged.
    bool createFolderImpl(const QString &rekordboxPath, const QString &enginePath, const QString &name,
                          const QStringList &parentTitles, const QStringList &moveTitles);
    // A move or a new folder is staged on this stick, by any controller.
    bool treeEditWaiting() const;
    // Why an edit that makes, renames or deletes `names` cannot be staged
    // now: a move or new folder staged on this stick, by any controller,
    // relies on one of them (or on something inside one). Empty when it can.
    QString treeNameConflict(const QStringList &names) const;
    // Why a move or new folder relying on `reliedOn` cannot be staged now:
    // an edit staged on this stick, by any controller, deletes one of them
    // (or something holding one) or renames it away. `what` opens the
    // refusal ("Moving \"X\""). Empty when it can.
    QString treeEditReliesOnRemoved(const QStringList &reliedOn, const QString &what) const;
    // Why a playlist cannot be made or renamed to `name` now (from `from`,
    // empty for a new one): a folder waiting to be moved would hold what
    // reads the same (#324). treeNameConflict() has the moved node itself.
    QString movedFolderTakes(const QString &name, const QString &from = {}) const;
    // A name a new playlist or a rename staged in this session gives that
    // only looks like `name` (#512, application::comparePlaylistNames):
    // the same with its accents stored another way, or, with `capitals`,
    // the same but for capitals. `except`, that spelling is not counted
    // (the playlist being renamed itself). Empty when there is none.
    QString stagedLookAlike(const QString &name, bool capitals, const QString &except = {}) const;
    // stagedBesideLookAlike(message), unless kept calls are being made again.
    void notifyLookAlike(const QString &message);
    // The other way round: a new playlist or a new name waiting to be
    // saved reads as `path`, where a move or a new folder goes, or
    // (`holdsOthers`) as something a folder moved there may hold. `what`
    // opens the refusal ("Moving \"X\"").
    QString newNameReadsAs(const QString &path, bool holdsOthers, const QString &what) const;
    // Reads what deleting the file comes to, refuses what cannot go, and
    // hands `then` the rest.
    bool lookUpTrackDelete(const QString &rekordboxPath, const QString &enginePath, const QString &filePath,
                           const QString &title, std::function<void(const TrackDeletePlan &)> then);
    // Reads it for several, one plan for each, and refuses nothing.
    void lookUpTrackDeletes(const QString &rekordboxPath, const QString &enginePath, const PlaylistTracks &tracks,
                            std::function<void(const std::vector<TrackDeletePlan> &)> then);
    // A track to stage the delete of, with the playlists the user was told.
    struct TrackToDelete
    {
        PlaylistTrack track;
        QStringList named;
    };
    bool requestTrackDeletes(const QString &rekordboxPath, const QString &enginePath,
                             const std::vector<TrackToDelete> &asked);
    // A change for each, all staged or none.
    void stageTrackDeletes(const QString &rekordboxPath, const QString &enginePath,
                           const std::vector<TrackToDelete> &going, const std::vector<const TrackDeletePlan *> &plans);
    // The staged adds by the path key of their file.
    struct Edit;
    using AddsByKey = std::multimap<std::string, const Edit *>;
    AddsByKey stagedAddsByKey() const;
    // The playlists the track is in: as the stick names them, for
    // deleteTrack(), and as Browse lists them once this batch is saved.
    struct PlaylistsLeft
    {
        QStringList named;
        QStringList shown;
    };
    PlaylistsLeft playlistsLeft(const TrackDeletePlan &plan, const QString &filePath, const AddsByKey &adds) const;
    // The names the question about a delete gives these libraries.
    static QString trackDeleteLibraryName(const QString &library);
    // Why the file cannot be staged to go now, by what else is staged, or "".
    QString trackDeleteBlocked(const QString &filePath, const QString &title) const;
    // Why a file staged to go takes no edit in a playlist, or "".
    QString trackGoingRefusal(const QString &filePath, const QString &title, const QString &playlist) const;
    // The playlist is staged to be deleted, or a folder it is in.
    bool playlistGoes(const QString &playlist) const;
    // The files each staged delete of tracks takes, by the change's id,
    // spelt as paths are compared (normalizedPathKey), each with the paths
    // of other files the stick has under that key.
    using FilesGoing = std::multimap<std::string, std::vector<std::string>>;
    std::map<QString, FilesGoing> m_trackDeletes;
    // One of `files` is a track's that stays, by what `goes` says of each.
    static bool anyStays(const std::vector<std::string> &files, const std::function<bool(const std::string &)> &goes);
    // `filePath`, whose key is `key`, is one of `files`.
    static bool isAmong(const FilesGoing &files, const std::string &key, const std::string &filePath);
    // The id of the staged delete of this one file (deleteTrack), or "".
    QString trackDeleteIdOf(const QString &filePath) const;
    QStringList m_newPlaylists;
    // The new playlists made only where a library lacked them
    // (createPlaylistWhereMissing()), with the libraries that had them:
    // none, and it is renamed as any new playlist is.
    std::map<QString, QStringList> m_madeWhereMissing;
    // One edit of a track's place in a playlist, as staged: `remake`
    // makes its change again for the playlist under another name (a new
    // playlist renamed in place), `sequence` says when it was staged
    // across the three lists.
    struct Edit
    {
        QString id;
        QString playlist;
        QString file;
        int toIndex = -1;
        std::uint64_t sequence = 0;
        std::function<std::unique_ptr<PendingChange>(const std::string &playlist)> remake;
        // An add staged into fewer libraries than the stick has (those
        // holding the playlist then): the playlist is not made where it is
        // missing while it waits (partialAdditionsRefusal).
        bool partial = false;
        // For an add or a removal: the libraries it writes the track in.
        QStringList libraries;
    };
    // Every add staged, in order; the ones no longer in m_staged are left
    // out when read.
    std::vector<Edit> m_additions;
    // The same for every removal and every move staged.
    std::vector<Edit> m_removals;
    std::vector<Edit> m_moves;
    // An add or a removal ready to stage, with the call it is kept as.
    struct StagedTrack
    {
        bool add = false;
        Edit edit;
        StagedEditRequest request;
    };
    // `moveTo`: the playlist it is moved to, "" when it is only taken out.
    StagedTrack removalOf(const QString &rekordboxPath, const QString &enginePath, const PendingRemoval &out,
                          const PlaylistTrack &track, const QString &moveTo) const;
    // The edit's change for `playlist`, a removal tied to the add of the
    // move it is half of (`request`).
    static std::unique_ptr<PendingChange> changeOf(const Edit &edit, const StagedEditRequest &request,
                                                   const QString &playlist);
    // All of them in this order, or none: one change of the session, one
    // pendingChanged() and so one kept copy. The removals that belong to an
    // add staged again are staged again behind it.
    bool stageTracks(std::vector<StagedTrack> tracks);
    // The track was added to the playlist it is taken out of since.
    bool addedSince(const Edit &removal) const;
    // Reaches the library shown (any, when the page has not said which).
    bool reachesShown(const Edit &edit) const;
    // The files of those that are staged, in that order.
    QVariantMap filesByPlaylist(const std::vector<Edit> &edits) const;
    // Every rename staged: its change id, the name Browse lists the
    // playlist by, the new path, and the path on the stick: `from`, unless
    // another playlist has that path (domain::PlaylistNames).
    struct Rename
    {
        QString id;
        QString from;
        QString to;
        QString path;
        // The stick's paths of the playlists its tree holds in it
        // (RenameReach::inside): the ones shown under the new name too.
        // As the stick was when the rename was staged: nothing else writes
        // it before Save.
        QStringList inside;
        // Whether `shown` is the playlist under its new name, or one the
        // tree holds in it, never one only spelled as if it were (#324).
        bool gives(const QString &shown) const;
    };
    std::vector<Rename> m_renames;
    // The renames this save applied: the edits written after one address
    // the playlist by its new name, and are counted under the old one with
    // the rename, as one playlist.
    std::vector<Rename> m_appliedRenames;
    // How each staged new playlist's create is made again under another
    // name, by its name.
    std::map<QString, std::function<std::unique_ptr<PendingChange>(const std::string &playlist)>> m_creates;
    std::uint64_t m_sequence = 0;
    int m_pendingRevision = 0;
    // The playlist names the session's import creates, last heard (#547).
    QStringList m_importMade;
    QString m_libraryShown;
    QString m_errorMessage;
    bool m_trackStays = false;

    // The call that staged each change, by its id: what the snapshot
    // holds. A change staged again (the same id) holds its last call.
    std::map<QString, StagedEditRequest> m_requests;
    void record(const QString &changeId, StagedEditRequest request);
    // Writes what is staged, in the session's order, or removes the file
    // when nothing is (pendingChanged).
    void writeSnapshot();
    QString libraryIdFor(const QString &rekordboxPath, const QString &enginePath) const;
    QString mountPointFor(const QString &rekordboxPath, const QString &enginePath) const;
    StagedEditsStore m_store;
    // Library ids: told that their copy is not kept, and whose kept file
    // this page wrote or offered, the only ones it may replace.
    QSet<QString> m_toldNotKept;
    QSet<QString> m_mayReplace;
    // This controller wrote the stick's file, or took it over by keeping
    // it: only then does an empty batch remove it. Another page's, or a
    // batch not yet answered for, is left alone.
    bool m_ownsSnapshot = false;
    QString m_snapshotLibraryId;

    // keepLeftOverEdits: the calls still to make, one at a time (each
    // waits for its lookup), and what became of those made. Adds to one
    // playlist that follow each other are one call, and so are removals:
    // one look at the stick for all of them.
    std::deque<StagedEditRequest> m_replay;
    QString m_replayRekordboxPath;
    QString m_replayEnginePath;
    bool m_replaying = false;
    int m_replayTotal = 0;
    QStringList m_replayRefusals;
    // The running call's refusal (setErrorMessage holds it back while
    // replaying), and what staging it would have changed.
    QString m_replayError;
    // The moves a replay staged again, by the moved playlist's titles
    // (joined by PlaylistFileSeparator) to their new change ids: an order
    // kept as one drop with a move takes that move back when it is refused.
    std::map<QString, QString> m_replayMoves;
    int m_replayRevision = 0;
    std::size_t m_replayWaiting = 0;
    // The running call found nothing to do (a where-missing create of a
    // playlist every library has by now): kept, not refused.
    bool m_replayNothingNeeded = false;
    bool issue(const StagedEditRequest &request);
    void replayNext();
    void settleReplayCall();
    // Counts `edits` of the running call as refused, for its reason.
    void refuseKept(std::size_t edits);
    // One of them, and the removal kept with it.
    void refuseKeptEdit(const QString &why);
    // Puts each kept removal that is half of a move with its add
    // (m_replayOuts). One whose add cannot be told is left out, and said.
    void joinKeptMoves();
    // The removals that go with a kept add, by its playlist and file: made
    // with it or not at all. And the running call's.
    std::map<std::pair<QString, QString>, StagedEditRequest> m_replayOuts;
    std::optional<StagedEditRequest> m_replayOut;
    std::optional<StagedEditRequest> keptOutOf(const StagedEditRequest &add) const;
    // The edits of the running call, how many of them are refused so far,
    // and the first of them.
    std::vector<StagedEditRequest> m_replayCall;
    std::size_t m_replayCallRefused = 0;
    PlaylistTracks keptTracks() const;
    StagedEditRequest m_replayCurrent;
};

}  // namespace seabass::gui
