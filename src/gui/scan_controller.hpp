// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QAbstractListModel>
#include <QFutureWatcher>
#include <QObject>
#include <QQmlEngine>
#include <QStringList>
#include <QVariantMap>

#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "application/ports/cancellation_token.hpp"
#include "domain/catalog_damage.hpp"
#include "domain/playlist_names.hpp"
#include "domain/track.hpp"
#include "gui/async_request.hpp"
#include "gui/mix_fit_controller.hpp"
#include "gui/recordings_controller.hpp"
#include "gui/track_views.hpp"

namespace seabass::gui
{

class LibraryCatalogCache;

// Cover art borrowed from another catalog, by the borrowing track's
// sourceId: an Engine row's fallback is the same song's rekordbox art.
using FallbackArtwork = std::unordered_map<std::string, std::string>;

// Read-only Qt list model over the tracks ScanController last read.
class TrackListModel : public QAbstractListModel
{
    Q_OBJECT
    QML_ELEMENT
    QML_UNCREATABLE("Populated by ScanController; not constructible from QML")
    // The rows selected (#564), kept here by sourceId: the view makes and
    // drops its delegates as it scrolls, and the rows are replaced on every
    // sort and search, so neither a delegate nor a row number can hold it.
    Q_PROPERTY(int selectedCount READ selectedCount NOTIFY selectionChanged)
    // The row the keyboard is on, "" for none. Clearing the selection leaves
    // it, so the arrow keys go on from there.
    Q_PROPERTY(QString currentSourceId READ currentSourceId NOTIFY selectionChanged)

public:
    enum Roles {
        SourceIdRole = Qt::UserRole + 1,
        TitleRole,
        ArtistRole,
        DurationSecondsRole,
        CueCountRole,
        PlayCountRole,
        FilePathRole,
        ArtworkPathRole,
        BpmRole,
        KeyRole,
        CuesRole,
        PlaylistNamesRole,
        StreamingSourceRole,
        RatingRole,
        BitrateRole,
        CommentRole,
        AlbumRole,
        GenreRole,
        FallbackArtworkPathRole,
        PendingAdditionRole,
        PendingMoveRole,
        PendingImportRole,
        ImportChangeIdRole,
        AwaitingReadRole,
        UnreadableRole,
        // A recording the player left on the stick (Own Recordings): a
        // file no library lists, with when it was recorded, its size, and
        // whether the player finished its WAV header. False, invalid, 0
        // and false for every track a library lists.
        RecordingRole,
        RecordedAtRole,
        RecordingSizeBytesRole,
        RecordingUnfinishedRole,
        // ...and whether it holds no audio at all (as the Recordings page
        // says of it).
        RecordingHoldsNoAudioRole,
        // The title of the library track of the recordings' playlist that
        // holds the recording's audio (ScanController::recordingsPlaylist);
        // "" for a recording no library has, and for every library track.
        RecordingInLibraryAsRole,
        // In a folder's list (ScanController::showFolderTracks): the name
        // of the first playlist under the folder that holds the track,
        // "Name +N" when N more do; "" everywhere else.
        FolderPlaylistRole,
        // The names of the track's My Tags (#369) in rekordbox's order, for
        // the list's column; says so where they could not all be read. ""
        // for a track without any, and in a library that has none.
        MyTagNamesRole,
        SelectedRole,
    };

    explicit TrackListModel(QObject *parent = nullptr);

    int rowCount(const QModelIndex &parent = QModelIndex()) const override;
    QVariant data(const QModelIndex &index, int role) const override;
    QHash<int, QByteArray> roleNames() const override;

    void setTracks(std::vector<domain::Track> tracks);

    // The same rows again with more in them (Browse's cue pass landing),
    // or with a few staged edits shown (a track moved, added or taken
    // out): rows the list already shows are updated where they stand,
    // moved rather than rebuilt when the order changed, a few rows
    // inserted or removed where they go, so the view keeps its delegates,
    // its scroll position and its current row. More than a few rows
    // different is a new list, and resets like setTracks().
    void updateTracks(std::vector<domain::Track> tracks);

    // Served as fallbackArtworkPath, and as artworkPath for a row whose
    // own catalog names no art. Kept until the next call.
    void setFallbackArtwork(std::shared_ptr<const FallbackArtwork> fallbackArtwork);

    // The rows (by sourceId) that are in their playlist only because an
    // add is staged, served as pendingAddition. Set before the tracks.
    void setPendingAdditions(std::set<std::string> sourceIds) { m_pendingAdditions = std::move(sourceIds); }
    // The rows (by sourceId) shown at a place a staged move gives them,
    // served as pendingMove. Set before the tracks.
    void setPendingMoves(std::set<std::string> sourceIds) { m_pendingMoves = std::move(sourceIds); }
    // The rows of the track import (by sourceId): those that stand for a
    // staged change, with the id of that change (importChangeId); the new
    // tracks among them, not on the stick yet (pendingImport); the rows
    // the last save wrote, shown until the stick is read again
    // (awaitingRead). A row of either of the last two stands for no track
    // a library has read, and is served as unreadable: nothing plays,
    // opens or edits it. Set before the tracks.
    void setImportRows(std::map<std::string, QString> changeIds, std::set<std::string> newTracks,
                       std::set<std::string> awaitingRead)
    {
        m_importChangeIds = std::move(changeIds);
        m_importNewTracks = std::move(newTracks);
        m_importAwaitingRead = std::move(awaitingRead);
    }
    // The recording rows (by sourceId) among the tracks. Set before them.
    struct RecordingInfo
    {
        std::int64_t modifiedUnix = 0;
        std::uint64_t sizeBytes = 0;
        bool unfinished = false;
        bool holdsNoAudio = false;
        std::string inLibraryAs;
    };
    void setRecordingRows(std::unordered_map<std::string, RecordingInfo> rows) { m_recordingRows = std::move(rows); }
    void setFolderPlaylists(std::unordered_map<std::string, QString> names) { m_folderPlaylists = std::move(names); }
    // Staged renames, {scanned path: new path} with every renamed path
    // spelled out (ScanController::treeAliases()): playlistNames serves
    // the new names.
    void setPlaylistAliases(QVariantMap aliases) { m_playlistAliases = std::move(aliases); }

    // Random-access read of one row, by index into *this currently
    // displayed* (filtered/sorted) list -- not the full unfiltered
    // library. Every role, keyed by its own role name (same shape a
    // ListView delegate sees), as one QVariantMap: for a caller outside
    // a ListView/Repeater context (the track detail page's own prev/next
    // transition lookup) that needs a specific row's full data without
    // instantiating a delegate for it. Empty map for an out-of-range
    // index. Just reuses data()/roleNames(), no separate conversion
    // logic to keep in sync.
    Q_INVOKABLE QVariantMap trackAt(int index) const;
    // rowCount() itself isn't Q_INVOKABLE (it's an override with a
    // QModelIndex parameter QML can't supply) -- this is the plain,
    // no-argument form callers outside a ListView binding actually need.
    Q_INVOKABLE int trackCount() const { return rowCount(); }

    // The row showing this track now, or -1.
    Q_INVOKABLE int indexOfSourceId(const QString &sourceId) const;
    // The track a row shows, "" outside the list: one role, where trackAt()
    // copies them all.
    Q_INVOKABLE QString sourceIdAt(int index) const
    {
        return data(this->index(index), SourceIdRole).toString();
    }

    int selectedCount() const { return static_cast<int>(m_selected.size()); }
    QString currentSourceId() const { return QString::fromStdString(m_currentId); }
    Q_INVOKABLE bool isSelected(const QString &sourceId) const { return m_selected.contains(sourceId.toStdString()); }
    // This row and no other; nothing for a track that is not listed. Only
    // listed rows are ever selected: one that a search or a take-back takes
    // out of the list is deselected, and stays so when it comes back.
    Q_INVOKABLE void selectOnly(const QString &sourceId);
    // This row in or out beside the others.
    Q_INVOKABLE void toggleSelected(const QString &sourceId);
    // The rows from the range's start to this one, as they are listed, in
    // place of the others or (`add`) beside them. The start is the row last
    // chosen by itself, and stays for the next range; once it has left the
    // list, the row the keyboard is on.
    Q_INVOKABLE void selectRangeTo(const QString &sourceId, bool add);
    Q_INVOKABLE void selectAll();
    // The selected rows in the list's order, each with what an action on
    // several needs: sourceId, filePath, title, playlistNames,
    // streamingSource, pendingAddition, pendingMove, pendingImport,
    // importChangeId, awaitingRead, unreadable, recording. Never the cues.
    Q_INVOKABLE QVariantList selectedTracks() const;
    Q_INVOKABLE void clearSelection();
    // Which list the rows are (its library, and the playlist, folder or
    // recordings shown), in words of the page's own. Another one clears the
    // selection: the same track in another list was not chosen there.
    Q_INVOKABLE void setSelectionScope(const QString &scope);
    // While the stick is read again the page leaves its playlist and picks
    // it again when the names arrive. Held from before that until the read
    // is over, the selection is judged once, by the list there is then. A
    // track an import wrote has its id in the library by then, and is found
    // by its file.
    Q_INVOKABLE void holdSelectionScope();
    Q_INVOKABLE void releaseSelectionScope();
    // The list named `from` is the same one under the name `to` (a playlist
    // the save renamed or moved).
    Q_INVOKABLE void moveSelectionScope(const QString &from, const QString &to);

    // The artworkPath and fallbackArtworkPath roles of a track from this
    // scan, as URLs, for the lists that are built outside the model.
    QString artworkFor(const domain::Track &track) const;
    QString fallbackArtworkFor(const domain::Track &track) const;
    // Whether the track is an import's row the player cannot play yet:
    // new from the import, or still waiting for its read.
    bool isUnreadable(const domain::Track &track) const
    {
        return m_importNewTracks.count(track.sourceId) > 0 || m_importAwaitingRead.count(track.sourceId) > 0;
    }

signals:
    void selectionChanged();

private:
    // sourceId, and for an import's row its file as a path key, by which it
    // is found again once a library lists it; "" for every other row.
    using Selection = std::unordered_map<std::string, std::string>;
    static std::string importPathKey(const domain::Track &track);
    // Whether anything changed; tells nobody.
    bool cutSelectionToRows();
    void findImportedRows();
    // Tells the view of the rows whose selected role is not what it was in
    // `before`.
    void repaintSelection(const Selection &before);
    // `selected` in place of what is selected, the keyboard on `current`.
    void takeSelection(Selection selected, const std::string &current);

    std::vector<domain::Track> m_tracks;
    Selection m_selected;
    std::string m_currentId;
    std::string m_rangeStartId;
    QString m_selectionScope;
    bool m_selectionScopeHeld = false;
    QString m_selectionScopeWhileHeld;
    std::shared_ptr<const FallbackArtwork> m_fallbackArtwork;
    std::set<std::string> m_pendingAdditions;
    std::set<std::string> m_pendingMoves;
    std::map<std::string, QString> m_importChangeIds;
    std::set<std::string> m_importNewTracks;
    std::set<std::string> m_importAwaitingRead;
    std::unordered_map<std::string, RecordingInfo> m_recordingRows;
    std::unordered_map<std::string, QString> m_folderPlaylists;
    QVariantMap m_playlistAliases;
};

// Result of a background scan task, see ScanController::scan(). Kept
// separate from ScanController's own state since it's built entirely on a
// worker thread, with no access to the controller itself.
struct ScanTaskResult
{
    // Which read this is: the catalog alone (Tracks), the same tracks
    // again with the cues a format keeps outside its catalog (Cues), or
    // once more with what the Full stage adds: the lengths a catalog
    // left out and Seabass probed, and the sizes (Full). Tracks and Cues
    // come through the relay; the task's own result is the Full result,
    // a failure, or a cancel.
    enum class Phase { Tracks, Cues, Full };
    Phase phase = Phase::Tracks;
    std::vector<domain::Track> tracks;
    // Only on the Tracks result: Engine rows' cover art borrowed from
    // the sibling rekordbox catalog, by sourceId.
    std::shared_ptr<const FallbackArtwork> fallbackArtwork;
    // Only on the Tracks result: "Artists", "Albums" and "My Tags" of these
    // tracks. The later results change none of the tags they are made of.
    TrackViews views;
    // Only on the Tracks result: a Cues result follows.
    bool cuesPending = false;
    // Only on the Tracks result: every playlist the catalog holds, by
    // full path, the empty ones among them, which no track names.
    std::vector<std::string> playlistPaths;
    // Every node, folders included, in the order the players show them
    // (folders before what they hold, siblings in the library's own
    // order), with the depth it sits at. What the sidebar draws as a tree.
    struct PlaylistNodeRow
    {
        std::string path;
        std::string ownName;
        int depth = 0;
        bool folder = false;
        // From the top level down; empty only in a test's nodes.
        std::vector<std::string> titles;
    };
    std::vector<PlaylistNodeRow> playlistNodes;
    // Only on the Tracks result: why the catalog's playlists could not be
    // read, empty when they could, or the catalog holds none: the sidebar
    // says so where the playlists would be, rather than listing none
    // (#159).
    QString playlistReadError;
    // Only on the Tracks result: what the read left out of a damaged
    // export.pdb (#508). Its playlists unread also set playlistReadError.
    domain::CatalogDamage damage;
    QString errorMessage;  // empty on success
    // The read failed because the system refused to open the catalog
    // (infrastructure::ReadAccess::Denied), not because it is damaged.
    bool accessDenied = false;
    // The read failed because the library is newer than this Seabass
    // knows: its database version, "" for any other failure. The message
    // is then Seabass's own words (unsupported_schema.hpp).
    QString unsupportedSchema;
    bool cancelled = false;  // stopped via cancelScan(); tracks is empty, errorMessage too
    // The scan() this belongs to, so a result from a scan that has since
    // been replaced or cancelled is dropped.
    std::uint64_t generation = 0;
};

// Carries a scan's first publication (the Tracks result) from its
// worker thread to the controller, while the task goes on to read the
// cues; the second arrives as the task's own result. Owned by the task,
// like its progress reporter, so a controller that is gone is never
// touched: its connection went with it.
class ScanPhaseRelay : public QObject
{
    Q_OBJECT

signals:
    void tracksRead(std::shared_ptr<seabass::gui::ScanTaskResult> result);
};

// Wraps the catalog cache for QML: reads every track out of a rekordbox,
// Engine or OneLibrary library path, exposed as `tracks`. The read itself
// runs on a background thread (via QtConcurrent) since it can take several
// seconds for a large library, scan() returns immediately, and `busy`/
// `scanCurrent`/`scanTotal` track progress for a UI-thread progress bar
// that can actually render while the work happens.
//
// In two phases for rekordbox, whose cues live in per-track ANLZ files
// outside its catalog: the catalog first (a tenth of a second on a stick),
// published at once, then the cues (seconds, cold), published again into
// the same rows. `busy` covers the first phase only; `cuesPending` the
// second. Engine and OneLibrary keep their cues in the catalog, so they
// publish once. Browse never needs file sizes and never asks for them.
class ScanController : public QObject
{
    Q_OBJECT
    QML_ELEMENT
    Q_PROPERTY(seabass::gui::TrackListModel *tracks READ tracksModel CONSTANT)
    // Matching's listen pass over this scan's tracks (Experimental).
    Q_PROPERTY(seabass::gui::MixFitController *mixFit READ mixFit CONSTANT)
    Q_PROPERTY(bool busy READ busy NOTIFY busyChanged)
    // True while a scan is running: it can be stopped at any time via
    // cancelScan(), after which scanCancelled() fires instead of the
    // results changing (nothing partial is ever kept or cached).
    Q_PROPERTY(bool scanCancellable READ scanCancellable NOTIFY busyChanged)
    Q_PROPERTY(int scanCurrent READ scanCurrent NOTIFY scanProgressChanged)
    Q_PROPERTY(int scanTotal READ scanTotal NOTIFY scanProgressChanged)
    Q_PROPERTY(QString errorMessage READ errorMessage NOTIFY errorMessageChanged)
    // The last error was the system refusing to let Seabass open the
    // catalog: the page says how to allow it (LibraryAccess) rather than
    // only which file it could not open.
    Q_PROPERTY(bool accessDenied READ accessDenied NOTIFY errorMessageChanged)
    // The last error was a library from newer player software than this
    // Seabass reads: its database version ("3.0.4"), "" for any other
    // error. The page offers to look for a newer Seabass.
    Q_PROPERTY(QString unsupportedSchema READ unsupportedSchema NOTIFY errorMessageChanged)
    // For that error: the dialog's title, and whether the library is newer
    // than this Seabass reads (only then can a newer Seabass help).
    Q_PROPERTY(QString unsupportedSchemaTitle READ unsupportedSchemaTitle NOTIFY errorMessageChanged)
    Q_PROPERTY(bool unsupportedSchemaNewer READ unsupportedSchemaNewer NOTIFY errorMessageChanged)
    // Where to look for a newer Seabass in words, for a dialog with no update checker to run.
    Q_PROPERTY(QString unsupportedSchemaAdvice READ unsupportedSchemaAdvice NOTIFY errorMessageChanged)
    Q_PROPERTY(QStringList playlistNames READ playlistNames NOTIFY playlistNamesChanged)
    // True when the last scan read the tracks but not the playlists: the
    // sidebar says so where the playlists would be (#159).
    Q_PROPERTY(bool playlistsUnreadable READ playlistsUnreadable NOTIFY playlistNamesChanged)
    // Why the playlists of the last scan could not be read.
    Q_PROPERTY(QString playlistReadError READ playlistReadError NOTIFY playlistNamesChanged)
    // What Browse says of the last scan's tracks whose artist, album or key
    // export.pdb could not read (Track::namesUnread, #506): how many, and
    // what to do. Empty when there are none.
    Q_PROPERTY(QString namesUnreadNote READ namesUnreadNote NOTIFY playlistNamesChanged)
    // How many track entries of a damaged export.pdb the last scan had to
    // leave out (#508), and what to do. Empty when there are none.
    Q_PROPERTY(QString tracksLeftOutNote READ tracksLeftOutNote NOTIFY playlistNamesChanged)
    Q_PROPERTY(QVariantMap playlistTrackCounts READ playlistTrackCounts NOTIFY playlistNamesChanged)
    // The sidebar's tree: one row per playlist in playlistNames and per
    // folder, in the players' order, as {path, name, depth, folder, playlist,
    // parent}. path is the name shown (what playlistNames holds for a
    // playlist), name its own title, parent the folder's path ("" at the top
    // level); playlist is false for a folder that holds no tracks of its own,
    // which is no playlist and is not in playlistNames.
    Q_PROPERTY(QVariantList playlistTreeRows READ playlistTreeRows NOTIFY playlistNamesChanged)
    // The folders the user closed in this stick's library, by path as shown;
    // remembered across scans and restarts. A folder not listed is open.
    Q_PROPERTY(QStringList collapsedPlaylistFolders READ collapsedPlaylistFolders NOTIFY collapsedPlaylistFoldersChanged)
    // Each playlist's small cover for the sidebar, {name: source}, the
    // library's own under "" for "All tracks": an
    // "image://playlist-thumb/<id>" URL (PlaylistThumbnailProvider) made
    // from the first four distinct covers in the playlist's own order, as
    // the list's rows serve them (TrackListModel::artworkFor). "" for a
    // playlist with no covers, whose row draws its neutral tile.
    Q_PROPERTY(QVariantMap playlistThumbnails READ playlistThumbnails NOTIFY playlistNamesChanged)
    // The lists made of the tracks' tags (#554, TrackViews): "Artists",
    // "Albums" and, where the library has them, "My Tags" (#369), folders of
    // views that the sidebar lists by key (viewsListed(), viewRow()) and that
    // list their tracks read only (showView()). Moves on when a scan finds
    // other names or tracks in them, not when it finds the same: a save of a
    // rating or a genre changes none of them.
    Q_PROPERTY(int viewsRevision READ viewsRevision NOTIFY viewsChanged)
    // Whether "My Tags" is among them.
    Q_PROPERTY(bool hasMyTags READ hasMyTags NOTIFY viewsChanged)
    // What Browse says, once, when the last scan could not read the My Tags,
    // or not all of them. Empty when it could, and for a library that has
    // none.
    Q_PROPERTY(QString myTagsUnreadNote READ myTagsUnreadNote NOTIFY playlistNamesChanged)
    Q_PROPERTY(int totalTrackCount READ totalTrackCount NOTIFY playlistNamesChanged)
    // True between the two publications of a rekordbox scan: the list is
    // there, its cue counts are not yet. Sorting by cues meanwhile sorts
    // what is known.
    Q_PROPERTY(bool cuesPending READ cuesPending NOTIFY cuesPendingChanged)
    // The track import's rows "All tracks" lists beside the scan's: the
    // new tracks a staged batch brings, and the rows the last save wrote
    // that the scan does not list yet. Counted as they are listed.
    Q_PROPERTY(int importNewTrackCount READ importNewTrackCount NOTIFY importRowsChanged)
    Q_PROPERTY(int importAwaitingReadCount READ importAwaitingReadCount NOTIFY importRowsChanged)
    // Of those new tracks, some go into playlists of an imported folder
    // (#461): the list names them in its Playlist column.
    Q_PROPERTY(bool importNamesPlaylists READ importNamesPlaylists NOTIFY importRowsChanged)
    // Own Recordings (Experimental): the recordings the players left on
    // the stick, listed as Clean Up Recordings lists them, off the GUI
    // thread, after each scan and again whenever a delete or a keep of
    // the stick's recordings ends (RecordingsChanges). Off, nothing is
    // listed and recordingCount stays 0; switched off, what was listed
    // goes.
    Q_PROPERTY(bool recordingsEnabled READ recordingsEnabled WRITE setRecordingsEnabled NOTIFY
                   recordingsEnabledChanged)
    Q_PROPERTY(int recordingCount READ recordingCount NOTIFY recordingsChanged)
    // The list shows the recordings (showRecordings()), not the library.
    Q_PROPERTY(bool showingRecordings READ showingRecordings NOTIFY showingRecordingsChanged)
    // A listing of the stick's recordings runs; the stick read last has
    // had its recordings listed (none may be on it). A listing of another
    // stick, which a new scan of this one outran, counts for neither and
    // changes nothing.
    Q_PROPERTY(bool recordingsListing READ recordingsListing NOTIFY recordingsListingChanged)
    Q_PROPERTY(bool recordingsListed READ recordingsListed NOTIFY recordingsListingChanged)
    // The root of the stick the last scan was of, as its recordings are
    // listed and kept (KeepRecordingController's stickRoot).
    Q_PROPERTY(QString recordingsRoot READ recordingsRoot NOTIFY recordingsListingChanged)
    // The stick playlist the recordings are shown with (Browse: "Own
    // Recordings"; "" for none): showRecordings() lists its tracks, as
    // filterByPlaylist() does, and after them the recordings. A recording
    // whose audio a FLAC of that playlist holds, as long to the sample at
    // the same rate, is listed with that track's title as
    // recordingInLibraryAs.
    Q_PROPERTY(QString recordingsPlaylist READ recordingsPlaylist WRITE setRecordingsPlaylist NOTIFY
                   recordingsPlaylistChanged)
    // How many recording rows the list shows now (searched): they come
    // after the playlist's rows in its own order.
    Q_PROPERTY(int recordingRowsShown READ recordingRowsShown NOTIFY recordingRowsShownChanged)

public:
    explicit ScanController(QObject *parent = nullptr);
    // Stops a scan still running for this page, cue phase included,
    // without waiting for it: the task holds nothing of this controller.
    ~ScanController() override;

    // Test seam: every ScanController scans through this cache rather
    // than LibraryCatalogCache::instance() while it is set. nullptr
    // restores the real one. Taken at scan() time.
    static void setCatalogCacheForTesting(LibraryCatalogCache *cache);
    // Test seam: {scanned path: own title} added to what the scan read,
    // for a stick that is not there. Cleared by an empty map.
    static void setPlaylistOwnNamesForTesting(const QVariantMap &names);
    // Test seam: the tree nodes {path, ownName, depth, folder} the held
    // scan lists, for a stick that is not there; they come first, in this
    // order. Cleared by an empty list.
    static void setPlaylistNodesForTesting(const QVariantList &nodes);

    // Test seam: run by every readRowsAgain(), on its worker thread, before
    // it reads. Empty for none.
    static void setRowReadGateForTesting(std::function<void()> gate);

    TrackListModel *tracksModel() { return &m_model; }
    MixFitController *mixFit() const { return m_mixFit; }
    bool busy() const { return m_busy; }
    int scanCurrent() const { return m_scanCurrent; }
    int scanTotal() const { return m_scanTotal; }
    QString errorMessage() const { return m_errorMessage; }
    bool accessDenied() const { return m_accessDenied; }
    QString unsupportedSchema() const { return m_unsupportedSchema; }
    QString unsupportedSchemaTitle() const;
    bool unsupportedSchemaNewer() const;
    QString unsupportedSchemaAdvice() const;
    QStringList playlistNames() const { return m_playlistNames; }
    bool playlistsUnreadable() const { return m_playlistsUnreadable; }
    QString playlistReadError() const { return m_playlistReadError; }
    QString namesUnreadNote() const;
    QString tracksLeftOutNote() const;
    QVariantMap playlistTrackCounts() const { return m_playlistTrackCounts; }
    QVariantList playlistTreeRows() const { return m_playlistTreeRows; }
    QStringList collapsedPlaylistFolders() const { return m_collapsedPlaylistFolders; }
    QVariantMap playlistThumbnails() const { return m_playlistThumbnails; }
    int viewsRevision() const { return m_viewsRevision; }
    bool hasMyTags() const { return m_views.find(myTagsKey()) != nullptr; }
    QString myTagsUnreadNote() const;
    int totalTrackCount() const { return static_cast<int>(m_allTracks.size()); }
    bool cuesPending() const { return m_cuesPending; }
    int importNewTrackCount() const { return m_importNewShown; }
    int importAwaitingReadCount() const { return m_importAwaitingShown; }
    bool importNamesPlaylists() const { return m_importNamesPlaylists; }
    bool recordingsEnabled() const { return m_recordingsEnabled; }
    void setRecordingsEnabled(bool enabled);
    int recordingCount() const { return static_cast<int>(m_recordings.size()); }
    bool showingRecordings() const { return m_showRecordings; }
    bool recordingsListing() const { return m_recordingsListing; }
    bool recordingsListed() const { return m_recordingsListed; }
    QString recordingsRoot() const { return m_recordingsRoot; }
    QString recordingsPlaylist() const { return m_recordingsPlaylist; }
    void setRecordingsPlaylist(const QString &playlist);
    int recordingRowsShown() const { return m_recordingRowsShown; }
    // For tests: how many paths the track import's rows have had made
    // into a key (application::normalizedPathKey) so far. Nothing while
    // no import is staged or awaiting the read; with one, each row and
    // each scanned track once per change of either, not per rebuild.
    Q_INVOKABLE int importPathKeysComputed() const { return m_importPathKeysComputed; }

    // For tests: how often the index of the scan's files (trackWithFile())
    // was made. Once for each read of the stick that a staged add meets.
    Q_INVOKABLE int filePathIndexesMade() const { return m_filePathIndexesMade; }

    // format is "rekordbox" or "engine"; path is the corresponding
    // DetectedStick.rekordboxPath / .enginePath. siblingRekordboxPath (only
    // used when format is "engine") gives Engine tracks the same song's
    // rekordbox art, matched by title+artist, as fallbackArtworkPath: shown
    // when the Engine art does not load, and as the art itself for a track
    // its Engine catalog names none for. A scan whose first phase is
    // still running is ignored rather than overlapped; one in its cue
    // phase is stopped and replaced.
    // The message a read gets when the stick went away under it; the page
    // retries when the stick is back only for this one.
    Q_INVOKABLE QString stickGoneText() const;
    // The stick was reported removed. A read that failed with the
    // failing-drive text (the folder still looked there, as it can before
    // the system has unmounted) is now a removed stick, and is retried
    // once when it returns.
    Q_INVOKABLE void stickWentAway();
    Q_INVOKABLE void scan(const QString &format, const QString &path, const QString &siblingRekordboxPath = QString());

    // True if exportLibrary.db (OneLibrary) exists for the stick at this
    // PIONEER root. It isn't present on every rekordbox export (only
    // newer hardware/rekordbox versions create it), so ScanPage.qml uses
    // this to disable rather than hide the third library-source option.
    // A cheap file-existence check, not a scan, safe to call directly
    // from a QML binding.
    Q_INVOKABLE bool hasOneLibrary(const QString &pioneerRoot) const;
    // Whether the tracks listed are this library's. While another one is
    // read, and after a read that failed, they are those of the one before.
    Q_INVOKABLE bool listsLibrary(const QString &format, const QString &path) const
    {
        return !m_listedFormat.isEmpty() && m_listedFormat == format && m_listedPath == path;
    }

    // playlistName empty shows every scanned track again.
    Q_INVOKABLE void filterByPlaylist(const QString &playlistName);
    // A folder's list: every track of `playlists` (as playlistNames spells
    // them, in the players' tree order), each once, at its first place, a
    // playlist's tracks in its own order. Read only: no staged edit shows
    // in it. The folderPlaylist role names the first playlist of a row,
    // "Name +N" when N more hold it. An empty list shows no rows at all,
    // which is how a folder is selected before its tracks are asked for.
    // filterByPlaylist() and showRecordings() leave it.
    Q_INVOKABLE void showFolderTracks(const QStringList &playlists);
    // The keys of the views' rows the sidebar lists: with no filter all but
    // those inside a folder `open` does not name, with one the views whose
    // name holds it and the folders above them (TrackViews::listed()). Keys
    // alone, as there may be thousands: a row asks for its own with viewRow().
    Q_INVOKABLE QStringList viewsListed(const QStringList &open, const QString &filter) const
    {
        return m_views.listed(open, filter);
    }
    // The key the view has now (TrackViews::current()), "" for none.
    Q_INVOKABLE QString currentView(const QString &key) const { return m_views.current(key); }
    // The names of the My Tags of `key` this library has no more.
    Q_INVOKABLE QStringList myTagsGone(const QString &key) const { return m_views.myTagsGone(key); }
    // One of them: {name, depth, folder, count, thumbnail, readOnlyText,
    // orderName, myTags}; count is of the tracks, or of the names in a folder.
    // {} for a key there is no more. `myTags`: [{key, name, category}], the tags that make up the key
    // (viewWith()), empty for any other view.
    Q_INVOKABLE QVariantMap viewRow(const QString &key) const;
    // The key of the view `shown` with that of `key` added, for the tracks
    // that have both My Tags, or taken out again where it is one of them (""
    // when none is left); `key` alone where the two do not go together, as an
    // artist and a tag. One key to viewRow() and showView().
    Q_INVOKABLE QString viewWith(const QString &shown, const QString &key) const { return m_views.with(shown, key); }
    // The My Tags of a track of this scan, for its details: {state,
    // categories: [{name, tags: [{name, key}]}]}. state is "" where the
    // library has no My Tags, "none" for a track without any, "read", and
    // "unread" where they could not all be read: `categories` then holds those
    // that could. key is the tag's among the views.
    Q_INVOKABLE QVariantMap trackMyTags(const QString &sourceId) const;
    // The tracks of a view, read only as a folder's: no staged edit shows in
    // it. In its own order ("playlist"), album by album and file by file. An
    // unknown key, or a folder's, lists nothing. filterByPlaylist(),
    // showFolderTracks(), showRecordings() and a new scan leave it.
    Q_INVOKABLE void showView(const QString &key);
    // What playlistSummary() says of all the tracks of `playlists` (each
    // once), and `playlistCount`, the number of playlists, and
    // `playlistCovers`, [{name, artwork}] one per playlist in order: the
    // playlist's own title and its covers as playlistSummary() has them.
    Q_INVOKABLE QVariantMap folderSummary(const QStringList &playlists) const;
    // The tracks folderSummary() sums up, as playlistTracks() lists a
    // playlist's (the folder's pop-up reads them), each with `folderPlaylist`
    // as the list's Playlist column has it. Nothing staged shows in them.
    Q_INVOKABLE QVariantList folderTracks(const QStringList &playlists) const;
    // The list shows the tracks of recordingsPlaylist, as
    // filterByPlaylist() shows a playlist (what is staged into it
    // included), and the stick's recordings after them, a row each, newest
    // first: the file's name as the title, its length as the duration
    // ("recording" true, see TrackListModel). Their sourceId is
    // "recording:" and the path, as PlaybackController::loadFile() names
    // what it plays. filterByPlaylist() goes back to the library, and so
    // does a new scan, as it does to "All tracks".
    Q_INVOKABLE void showRecordings();
    // Lists the stick's recordings again, when they are enabled and the
    // stick is known (a scan has been asked for).
    Q_INVOKABLE void refreshRecordings();
    // The listed recording at `filePath` (a row's filePath), as the
    // Recordings page's rows have it (RecordingListModel::rowOf(), by its
    // role names: path, fileName, modified, unfinished, heldSeconds,
    // declaredSeconds, declaredUnusable, missingBytes, holdsNoAudio and
    // the rest), for the Save as FLAC form; {} for none.
    Q_INVOKABLE QVariantMap recordingAt(const QString &filePath) const;
    // The playlist edits staged, as PlaylistEditController has them,
    // shown in the playlist they are for until Save: the tracks to be
    // added ({playlist: [file paths]}) at its end, flagged pendingAddition,
    // then the tracks to be moved ({playlist: [{filePath, toIndex}]}) at
    // their new place in its order, in the order moved, flagged
    // pendingMove (a track added at a place is among them with "addedAt",
    // put there and flagged pendingAddition only; toIndex -1: at the end,
    // when its turn comes). `addedAgain`: of the
    // additions, those staged out of the playlist first
    // (PlaylistEditController::pendingAddedAgain): shown at its end too,
    // not in the place they have on the stick.
    Q_INVOKABLE void setPendingEdits(const QVariantMap &additions, const QVariantMap &moves,
                                     const QVariantMap &addedAgain = QVariantMap());
    // The moves that put these rows of the playlist shown, in this order,
    // together before the row at `gap` of the list (its count: at the end),
    // in the order to stage them: [{filePath, title, toIndex}], toIndex -1
    // for one that needs none. A move of one of them staged before is
    // replaced by its new one, so the places are counted without it. The
    // moves of other rows staged since were counted with it: where those
    // would end up elsewhere now, they are among the moves again, with
    // "carried", and every row but these stays where the list shows it.
    // Empty when none of them can be placed.
    Q_INVOKABLE QVariantList movesToGap(const QStringList &sourceIds, int gap) const;
    // The same for one track of any playlist, to its end.
    Q_INVOKABLE QVariantList movesToEnd(const QString &playlist, const QString &filePath) const;
    // The track import's staged batch, as TrackImportController::
    // stagedImport has it ({revision, playlist, atIndex, rows, landed}),
    // shown until Save: each new track as a row of its own, flagged
    // pendingImport, in "All tracks" at its end and in the batch's
    // playlist at the place the save gives it, with the id of its change
    // as importChangeId; each track of the stick's the batch puts into
    // the playlist, there and only there, flagged pendingAddition, its
    // entry's change id as importChangeId (anywhere else it is the
    // stick's track as it is). Before the playlist editor's additions and
    // moves, as the save writes them. `landed` (the rows the last save
    // wrote) is listed in "All tracks", flagged awaitingRead, until the
    // stick has been read again: the next scan's list replaces them, and
    // a scan that fails drops them with the rest. A row whose track the
    // scan already has is never shown twice; paths are compared by
    // application::normalizedPathKey. The same revision again changes
    // nothing.
    Q_INVOKABLE void setStagedImport(const QVariantMap &import);
    // The playlists staged to be renamed, {path in the scan: new path}, as
    // PlaylistEditController::pendingRenames has them: listed, filtered by
    // and shown in the rows' playlistNames under the new name until Save,
    // their tracks and counts the scanned playlist's. A renamed folder's
    // children, by the scanned tree, are listed under it; a playlist whose
    // title starts with the folder's name and a "/" is not one (#324). The
    // scan is not touched: taking a rename back lists the old name again.
    Q_INVOKABLE void setPlaylistAliases(const QVariantMap &renames);
    // `name` as playlistNames spells it now: across the last change of the
    // aliases (a name listed before it, renamed or given back since), or
    // a scanned name under its alias. What the page re-picks its playlist
    // by when the names change.
    Q_INVOKABLE QString currentPlaylistName(const QString &name) const;
    // The playlist `shown` in playlistNames as the scan names it: its name
    // before a staged rename of it or of a folder above it. What stays
    // while renames are staged and taken back (#370 R4-S3).
    Q_INVOKABLE QString playlistNameInScan(const QString &shown) const { return scannedPlaylistName(shown); }

    // Matches against title, artist, album, genre or the name of a My Tag,
    // case-insensitive substring. Empty
    // clears the search.
    Q_INVOKABLE void search(const QString &query);

    // field is one of "playlist" (the selected playlist's own order, or
    // scan order when no playlist is selected), "title", "artist", "key",
    // "bpm", "duration", "cues", "plays", "genre".
    Q_INVOKABLE void setSort(const QString &field, bool ascending);

    // For the manual "Merge with..." picker (ScanPage.qml): searches the
    // full last-scanned track list (not the page's own filtered/sorted
    // `tracks` model. A search typed into the picker must never disturb
    // what's currently shown on the page underneath it) by title/artist,
    // same case-insensitive substring match as search() above, excluding
    // excludeSourceId (the track already chosen as one side of the
    // merge). Returns light {sourceId, title, artist, durationSeconds,
    // filePath} maps, not full Track data, just enough to render picker
    // rows and disambiguate near-identical titles by file path. Capped at
    // 50 matches; a query that vague isn't narrowing anything anyway.
    Q_INVOKABLE QVariantList findMergeCandidates(const QString &query, const QString &excludeSourceId) const;

    // Every other track by one artist, for the "more by this artist" list
    // on the track panel. Matched on the whole artist string rather than
    // a substring: "Kollektiv Turmstrasse" and "Kollektiv Turmstrasse &
    // Someone" are different credits, and folding them together would
    // offer a jump to a track the DJ did not ask about. Searches the
    // unfiltered set, so the list still works while a playlist or a
    // search is narrowing the view. {count, tracks}: how many there are,
    // and the first 20 by title, as rows for the panel. An artist can have
    // thousands ("Various Artists"), and this is asked each time a track
    // is shown.
    Q_INVOKABLE QVariantMap tracksByArtist(const QString &artist, const QString &excludeSourceId) const;

    // For the Matching panel: searches the full
    // last-scanned track list (same m_allTracks findMergeCandidates()
    // already searches, not the page's filtered/sorted `tracks` model) for
    // tracks compatible with anchorSourceId's key/BPM, excluding streaming
    // tracks (Engine/TIDAL) the same way findMergeCandidates() does --
    // never worth suggesting here either. keyTiers is an additive
    // (union) selection of domain::keyRelationMatchesAnyMode()'s own
    // four tier names -- "match" (same key), "relative" (relative major/
    // minor), "harmonic" (one step around the wheel, same mode -- the
    // classic harmonic-mixing move, either energy direction), "energymix"
    // (the one-step energy-mix diagonal) -- a track matches if its
    // relation to the anchor is any tier in the set. An empty keyTiers
    // means no key filtering at all
    // (sorted by BPM closeness instead), same vocabulary the key-tier row
    // uses.
    // bpmTolerancePct is a hard filter -- anything outside it is excluded,
    // not just deprioritized. minRating <= 0 disables the rating filter.
    // textQuery is a case-insensitive title/artist substring match, same
    // as findMergeCandidates(). targetPlaylistName is a filter too, not
    // just where Before/After would write: empty ("All tracks" selected)
    // searches the whole library same as before, but a real playlist
    // name restricts candidates to that playlist's own members -- This
    // Playlist behaves exactly like any other filter here (key tiers,
    // rating, BPM), not a separate write-target concept layered on top.
    // Each result carries {sourceId, title, artist, key, keyRelation,
    // camelotLabel, bpm, rating, artworkPath, durationSeconds,
    // playlistNames}. camelotLabel is e.g. "8A" (empty if the key didn't
    // parse). keyRelation is domain::keyRelationLabel() of how the
    // anchor's key relates to this track's own key -- "anchor -> track"
    // order, so "Energy Boost"/"Energy Drop" read as "mixing from the
    // anchor into this track" ("Same key", "Relative major/minor", ...;
    // empty if either key didn't parse) -- shown regardless of keyTiers,
    // including when keyTiers is empty, where it's arguably most useful
    // since that's the one state that doesn't already filter by it.
    //
    // `mixFit` is Matching's Experimental part (domain/mix_fit.hpp), from
    // the measures mixFit's listen pass took; empty, nothing of it is
    // done and the results are as they always were. With {kicksAlike:
    // true} only candidates whose kick is alike to the anchor's are kept
    // (where the anchor has a steady kick); with {order: "groove"} the
    // candidates are ordered by groove fit, best first, those without a
    // picture after them. Either way, before the cap of 100, and each
    // result then also carries kickLagMs and kickDiffMs (where its kick
    // is steady), grooveScore, grooveStep (0 none, 1 weak, 2 fair, 3
    // strong) and grooveWords.
    // `excludePlaylistName` (as playlistNames spells it; empty for none)
    // leaves out every track already in that playlist, the ones staged into
    // it and not yet saved too (those came with setPendingEdits, which
    // Browse also shows from); `stagedRemovals` ({playlist: [file paths]})
    // are tracks staged out of it, which then show again. Removals are an
    // argument, not a setPendingEdits one: Browse shows a removed track
    // until Save, so setPendingEdits has no use for them and passing them
    // there would change what Browse draws.
    Q_INVOKABLE QVariantList findCompatibleTracks(const QString &anchorSourceId, const QStringList &keyTiers,
                                                   int minRating, double bpmTolerancePct, const QString &textQuery,
                                                   const QString &targetPlaylistName,
                                                   const QVariantMap &mixFit = QVariantMap(),
                                                   const QString &excludePlaylistName = QString(),
                                                   const QVariantMap &stagedRemovals = QVariantMap()) const;

    // Thin QML-facing wrapper around domain::classifyKeyRelation() --
    // the track detail page's own prev/next transition panel uses this
    // rather than re-deriving key relationships itself. `relation` is a
    // lowercase machine-readable tag ("same"/"relative"/"adjacentup"/
    // "adjacentdown"/"energymix"/"unrelated"/"unknown") so a caller can
    // pick its own wording/color per tier (e.g. a friendlier "Dissonant
    // transition" for "unrelated" than domain::keyRelationLabel()'s own
    // neutral "Unrelated key", which several other, less opinionated
    // callers also use); `label` is that same neutral default for a
    // caller that doesn't want to override it. Like
    // classifyKeyRelation() itself, "adjacentup"/"adjacentdown" depend on
    // argument order (keyA -> keyB); every other tag is symmetric.
    Q_INVOKABLE QVariantMap keyRelation(const QString &keyA, const QString &keyB) const;

    // What hovering a playlist in Browse's sidebar shows
    // (PlaylistSummaryPopup.qml), worked out from the tracks already in
    // memory, so it costs nothing to ask on hover; an empty name is the
    // whole library ("All tracks"). A track listed twice counts twice,
    // as the sidebar's own count does.
    //   count, totalDurationSeconds, withCues, withoutCues
    //   bpmMin, bpmMax: over the tracks that have one, 0 when none does
    //   bpmBins: [{bpm, count}] from the bin holding bpmMin to the one
    //     holding bpmMax, every bin listed, empty ones at 0; `bpm` is the
    //     bin's lower edge. bpmBinWidth BPM wide: 1, or 2 when the range
    //     is wider than 40. Empty when no track has a BPM
    //   bpmPeak: the lower edge of the fullest bin (the lowest of equals)
    //   longest, shortest: {title, artist, durationSeconds} of the
    //     longest and shortest track with a length, empty maps when none
    //   keys: [{camelot, key, count}] in wheel order (1A, 1B, 2A ...),
    //     enharmonic spellings folded into one wheel position, `key` the
    //     first spelling met; the tracks without a key that parses last,
    //     as one entry with camelot and key empty
    //   artwork: [{source, fallbackSource}], the first few distinct
    //     covers in the playlist's own order, as the list's rows serve
    //     them (TrackListModel::artworkFor)
    Q_INVOKABLE QVariantMap playlistSummary(const QString &playlist) const;
    // The title of the playlist `shown` in playlistNames, as its own node
    // has it: a title may hold a "/", so it is not the text after the
    // path's last one. A staged rename counts. Where the scan knows no
    // such playlist (one staged to be made), the text after the last "/".
    Q_INVOKABLE QString playlistOwnName(const QString &shown) const;
    // Opens or closes a folder of the sidebar, and remembers it.
    Q_INVOKABLE void setPlaylistFolderCollapsed(const QString &path, bool collapsed);

    // The tracks of a playlist as the drag contract has them (TrackDragItem:
    // sourceId, filePath, title, artist, durationSeconds, bpm, key,
    // artworkPath, fallbackArtworkPath, streamingSource, playlistNames), in
    // the playlist's own order, whatever Browse shows: the playlist popup's
    // rows. With the staged state as Browse shows it: staged adds at the
    // end and staged moves in place (pendingAddition, pendingMove); staged
    // removals are listed, the page marks them. "" or an unknown name gives
    // none.
    Q_INVOKABLE QVariantList playlistTracks(const QString &playlist) const;
    // Every track of the library with a file, whatever Browse shows, as
    // [{filePath, title}]: what All tracks' Set genre... is for (#370).
    // The rows of a pending track import are not listed.
    Q_INVOKABLE QVariantList libraryTracks() const;

    // The whole library row for one track, by sourceId, whether or not
    // Browse's filter shows it: what a list row carries for playing it
    // (file, art, cues, unreadable flag) and for the details pane. Empty when the library holds no
    // such track.
    Q_INVOKABLE QVariantMap trackBySourceId(const QString &sourceId) const;
    // The same tracks as light rows, in the order asked, for a queue:
    // what the player lists (file, title, artist, art), without the cues
    // and not the unreadable ones. Tracks the library does not hold are
    // left out. One call and one index lookup per id, however large the
    // library is.
    Q_INVOKABLE QVariantList queueRowsBySourceIds(const QStringList &sourceIds) const;

    // Backs Settings' "Hide tracks from streaming services" toggle.
    // Streaming tracks (Engine/TIDAL) still show up in m_allTracks (they
    // came from a real scan), this just excludes them from what
    // applyFilters() actually displays, same as the search/playlist
    // filters above. Unrelated to the *unconditional* exclusion of
    // streaming tracks from Clean Up/Sync/Library Consistency. This is
    // purely a display preference.
    Q_INVOKABLE void setHideStreamingTracks(bool hide);

    bool scanCancellable() const { return m_busy; }
    // Also stops the cue phase: scanCancelled() fires at once and the
    // cues never land, even while the read itself is still finishing on
    // its thread.
    Q_INVOKABLE void cancelScan();

    // The tracks of these audio files have other cues on the stick now (a
    // save): only their rows are read again and changed where they stand,
    // then tracksPublished(true). While a scan reads, once it is over, as
    // what it lands may be from before the save; a scan() started meanwhile
    // reads them anyway. rowsNotRead() when it cannot be done: the list is
    // out of date then, and only a scan() helps.
    Q_INVOKABLE void readRowsAgain(const QStringList &files);

signals:
    void busyChanged();
    void scanProgressChanged();
    void errorMessageChanged();
    void playlistNamesChanged();
    void collapsedPlaylistFoldersChanged();
    void viewsChanged();
    void scanCancelled();
    void cuesPendingChanged();
    // Each time the list is published: once for Engine and OneLibrary,
    // twice for rekordbox (the catalog, then its cues), once when a
    // rekordbox scan is cancelled between the two. cuesLanded: this is
    // the second one, the same rows updated where they stand. After a
    // readRowsAgain() too.
    void tracksPublished(bool cuesLanded);
    void rowsNotRead();
    // The Full stage landed: rows that had no length show one now. The
    // rows update where they stand; nothing else about the page changes.
    void detailsPublished();
    void importRowsChanged();
    void recordingsEnabledChanged();
    void recordingsChanged();
    void showingRecordingsChanged();
    void recordingsListingChanged();
    void recordingsPlaylistChanged();
    void recordingRowsShownChanged();

private:
    void setBusy(bool busy);
    void setCuesPending(bool pending);
    void setScanProgress(int current, int total);
    void setErrorMessage(const QString &message, bool accessDenied, const QString &unsupportedSchema = {});
    // `error` why the last scan's playlists could not be read, empty when
    // they could: playlistsUnreadable and playlistReadError follow it.
    void setPlaylistsRead(const QString &error);
    // inPlace: the same tracks with more in them, see
    // TrackListModel::updateTracks().
    void applyFilters(bool inPlace = false);
    // A playlist whole and in its order, with what is staged into it, before
    // any staged move; and the places staged since, in their order
    // (StagedPlace in playlist_edit_changes.hpp).
    struct PlacedRow
    {
        std::string sourceId;
        std::string filePath;
        std::string title;
        bool comes = false;  // not in it before its place in `places`
    };
    struct PlacedAt
    {
        std::string sourceId;
        int toIndex = -1;
        bool added = false;
    };
    struct StagedOrder
    {
        std::vector<PlacedRow> rows;
        std::vector<PlacedAt> places;
    };
    // The adds and moves staged for a playlist (scanned path, and the name
    // it is shown under while a rename is staged) applied to its rows, as
    // Browse and the playlist popup show them; the rows staged in or moved
    // are put in the two sets.
    void applyStagedPlaylistEdits(std::vector<domain::Track> &result, const QString &scannedFilter,
                                  const QString &shownName, std::set<std::string> &pendingAdditions,
                                  std::set<std::string> &pendingMoves,
                                  StagedOrder *stagedOrder = nullptr) const;
    // movesToGap() in `staged`, before the row `next` (none: at the end).
    QVariantList movesBefore(const StagedOrder &staged, const QStringList &sourceIds,
                             const std::optional<std::string> &next) const;
    // The moves staged for a playlist, under either name, in their order.
    QVariantList stagedMovesIn(const QString &scannedFilter, const QString &shownName) const;
    void onTracksRead(std::shared_ptr<ScanTaskResult> result);
    void onScanFinished();
    // Both publications and the task's failures end here.
    void handleResult(ScanTaskResult &result);
    void publishTracks(ScanTaskResult &result);
    void publishCues(ScanTaskResult &result);
    void publishDetails(ScanTaskResult &result);
    void takeRows(std::vector<domain::Track> &&rows);

    TrackListModel m_model;
    QFutureWatcher<ScanTaskResult> m_watcher;
    application::CancellationToken m_scanCancel;  // fresh per scan(), so a stale cancel never hits a new scan
    std::uint64_t m_scanGeneration = 0;
    // The scan whose tracks are listed, 0 after one that failed.
    std::uint64_t m_listedGeneration = 0;
    // The task of the last scan() is not over: the cues and details it has
    // still to land would replace m_allTracks.
    bool m_scanReading = false;
    // The MP3 cue timing setting the last scan() began under.
    bool m_scanCorrectsMp3 = true;
    // For readRowsAgain(), until they are read.
    QStringList m_rowsToRead;
    std::vector<domain::Track> m_allTracks;
    // The position in m_allTracks by sourceId: made on first use, dropped
    // when m_allTracks is replaced (dropImportPathKeys()).
    mutable std::unordered_map<std::string, std::size_t> m_indexBySourceId;
    mutable bool m_indexBySourceIdMade = false;
    const domain::Track *trackWithSourceId(const std::string &sourceId) const;
    // The same by the file, spelled exactly so; the first of several rows.
    mutable std::unordered_map<std::string, std::size_t> m_indexByFile;
    mutable bool m_indexByFileMade = false;
    mutable int m_filePathIndexesMade = 0;
    void dropFileIndex();
    const domain::Track *trackWithFile(const std::string &filePath) const;
    QStringList m_playlistNames;
    QVariantMap m_playlistTrackCounts;
    // The names and counts as scanned, before the aliases.
    QStringList m_scannedPlaylistNames;
    QVariantMap m_scannedPlaylistTrackCounts;
    // {scanned path: own title}, folders included: Engine counts any
    // playlist with children as a folder, and it can still be renamed
    // (#328).
    QVariantMap m_scannedPlaylistOwnNames;
    // What the playlists of this scan are called here: their path, and
    // where they are too when another one has that path (B in the folder A
    // and a top-level "A/B", #324). A "scanned path" in this class is that
    // name, and so is the name of every membership in m_allTracks, so two
    // of one path have rows, tracks, counts and covers of their own.
    domain::PlaylistNames m_playlistsNamed;
    void nameMemberships(std::vector<domain::Track> &tracks) const;
    // The sidebar's rows as scanned, before the aliases: folders and
    // playlists in the players' order, then playlists only tracks name.
    struct ScannedTreeRow
    {
        QString path;
        QString ownName;
        int depth = 0;
        bool folder = false;
        bool playlist = true;
        // The row of the folder it is in, by its path; empty at the top.
        QString parent;
    };
    std::vector<ScannedTreeRow> m_scannedTreeRows;
    QVariantList m_playlistTreeRows;
    QStringList m_collapsedPlaylistFolders;
    // Where the closed folders are kept: by stick, catalog and folder.
    QString collapsedFoldersSettingsKey() const;
    void loadCollapsedPlaylistFolders();
    // By the name the catalog has (m_scannedPlaylistThumbnails) and by
    // the name shown, renames applied (m_playlistThumbnails).
    QVariantMap m_scannedPlaylistThumbnails;
    QVariantMap m_playlistThumbnails;
    void collectPlaylistThumbnails(const std::vector<domain::Track> &tracks);
    // The staged renames as setPlaylistAliases() was given them, {path:
    // new path}, and m_playlistAliases: what they make of every scanned
    // path, by the tree (treeAliases()).
    QVariantMap m_playlistRenames;
    QVariantMap m_playlistAliases;
    // The aliases before their last change (the same after a scan).
    QVariantMap m_previousPlaylistAliases;
    // {scanned path: path shown} for every path a rename in `renames`
    // touches: the renamed one and, by the scanned tree, what it holds.
    QVariantMap treeAliases(const QVariantMap &renames) const;
    void rebuildPlaylistNames();
    // The scanned path of a playlist listed as `shown` under `aliases`
    // (treeAliases()'s).
    static QString scannedPlaylistName(const QVariantMap &aliases, const QString &shown);
    QString scannedPlaylistName(const QString &shown) const { return scannedPlaylistName(m_playlistAliases, shown); }
    QString m_currentPlaylistFilter;
    TrackViews m_views;
    int m_viewsRevision = 0;
    // showView(): the list is this view's; empty for none.
    QString m_shownView;
    // showFolderTracks(): the list is a folder's, of these playlists.
    bool m_folderMode = false;
    QStringList m_folderPlaylists;
    // The tracks of playlists, each once, as a folder lists them.
    struct FolderRow
    {
        const domain::Track *track = nullptr;
        // Indexes into the playlists asked for, each once, ascending.
        std::vector<int> playlists;
    };
    struct FolderCollection
    {
        std::vector<FolderRow> rows;
        // Each playlist's own tracks in its own order (a track once).
        std::vector<std::vector<const domain::Track *>> perPlaylist;
    };
    FolderCollection collectFolder(const QStringList &playlists) const;
    // The summary of rows (position, track): playlistSummary() and folderSummary().
    QVariantMap summarize(const std::vector<std::pair<int, const domain::Track *>> &entries) const;
    QVariantList coversOf(const std::vector<const domain::Track *> &tracks) const;
    QVariantMap m_pendingAdditions;
    QVariantMap m_pendingMoves;
    QVariantMap m_pendingAddedAgain;
    // The playlist shown (movesToGap()).
    StagedOrder m_stagedOrder;
    // The track import's rows (setStagedImport()), read once per change:
    // the landed ones first, then the batch's, in the save's order.
    struct ImportRow
    {
        QString changeId;
        bool existing = false;  // a track the stick has; `track` holds its file only
        bool landed = false;
        std::string pathKey;
        domain::Track track;  // a new track's row as it will be listed
        QStringList playlists;  // the batch's playlists it goes into (#461)
    };
    std::vector<ImportRow> m_importRows;
    QString m_importPlaylist;
    int m_importAtIndex = -1;
    QVariant m_stagedImportRevision;
    // The landed rows' change ids the stick read since has replaced (or a
    // failed read has dropped).
    std::set<QString> m_supersededLanded;
    // The scanned tracks by path key, and each one's key by sourceId: made
    // when an import's rows first need them, again only after m_allTracks
    // is replaced (dropImportPathKeys()).
    std::unordered_map<std::string, std::size_t> m_trackByPathKey;
    std::unordered_map<std::string, std::string> m_pathKeyBySourceId;
    bool m_importPathKeysMade = false;
    int m_importPathKeysComputed = 0;
    int m_importNewShown = 0;
    bool m_importNamesPlaylists = false;
    int m_importAwaitingShown = 0;
    void makeImportPathKeys();
    void dropImportPathKeys();
    // The landed rows are the stick's as read now, or gone with a read
    // that failed: no longer listed.
    void supersedeLandedRows();
    // Own Recordings: the stick the last scan was of, and what was listed
    // there last, newest first.
    QString m_recordingsRoot;
    std::vector<application::Recording> m_recordings;
    std::vector<RecordingListModel::HeaderState> m_recordingStates;
    bool m_recordingsEnabled = false;
    bool m_showRecordings = false;
    bool m_recordingsListing = false;
    bool m_recordingsListed = false;
    // Each recording's copy in the recordings' playlist, by its file on
    // the stick ("" for none), in m_recordings' order.
    std::vector<std::string> m_recordingCopies;
    QString m_recordingsPlaylist;
    int m_recordingRowsShown = 0;
    struct RecordingsListing
    {
        RecordingsListResult listed;
        std::vector<std::string> copies;
    };
    QFutureWatcher<RecordingsListing> m_recordingsWatcher;
    void onRecordingsListed();
    void setShowRecordings(bool show);
    void setRecordingsListing(bool listing);
    void setRecordingsListed(bool listed);
    QString m_currentSearchQuery;
    // What the last scan() read, for the listen pass.
    QString m_scanFormat;
    QString m_scanPath;
    QString m_listedFormat;  // listsLibrary()
    QString m_listedPath;
    MixFitController *m_mixFit = nullptr;
    void offerTracksForListening();
    QString m_sortField = "playlist";
    bool m_sortAscending = true;
    bool m_hideStreamingTracks = false;
    bool m_busy = false;
    bool m_cuesPending = false;
    int m_scanCurrent = 0;
    int m_scanTotal = 0;
    QString m_errorMessage;
    bool m_accessDenied = false;
    QString m_unsupportedSchema;
    // The last scan read the tracks but not the playlists, and why.
    bool m_playlistsUnreadable = false;
    QString m_playlistReadError;
    // Track entries of a damaged export.pdb the last scan left out (#508).
    std::size_t m_tracksLeftOut = 0;
    bool m_tracksUncounted = false;  // and more, nobody knows how many (#568)

    AsyncRequest<std::vector<domain::Track>> m_rowsRequest{this, nullptr};
};

}  // namespace seabass::gui
