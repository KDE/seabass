// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtQuick.Dialogs
import QtQuick.Layouts
import QtQuick.Templates as T
import SeabassGui
import "common/FileName.js" as FileName
import "common/OtherSticks.js" as OtherSticks
import "common/SaveSummary.js" as SaveSummary

Page {
    id: root
    required property string stickLabel
    required property string rekordboxPath
    required property string enginePath
    required property var playbackController
    required property var appSettingsController

    // Fired when a row is clicked anywhere except its own artwork (which
    // plays directly instead, see trackDelegate's own MouseAreas).
    // Carries the live scanController instance itself, not just an id --
    // Main.qml's handler pushes the detail page with it directly, so
    // that page's own prev/next lookups (trackAt()/trackCount()) read
    // the exact same already-scanned, currently filtered/sorted list
    // this page is showing, instead of re-scanning from scratch.
    signal trackDetailRequested(var scanController, int trackIndex, string format, string libraryPath)
    // "Open Sync" in the dialog about a track Engine does not have yet:
    // Sync after Rekordbox Export brings it there.
    signal openRekordboxExportSyncRequested()
    // "Show on the Recordings page" on a recording of Own Recordings: Clean
    // Up Recordings of this stick, at the recording at `path`.
    signal recordingsPageRequested(string path)
    // "Free up space" when not every track of an import fits (#359): the
    // Free Up Space page of this stick, pushed over this page, so edits
    // that wait for Save stay where they are.
    signal freeUpSpaceRequested()
    // "Export to <stick>" in a playlist's menu: Export Playlist to Another
    // Stick (#347) of `playlist` (its full path) onto that stick, known by
    // its library paths and, should another one take its place, its
    // targetLibraryId. targetLabel is its label, targetName what it is
    // called on screen (exportSticks()).
    signal exportPlaylistRequested(string playlist, string targetLabel, string targetRekordboxPath,
                                   string targetEnginePath, string targetName, string targetLibraryId)
    // "Compare to..." in a playlist's menu (#396): Compare Playlists of
    // this stick, `playlistA` (the playlist the menu is for) against
    // `playlistB`, both by their names on the stick, in the library
    // `format` shown here.
    signal playlistCompareRequested(string format, string playlistA, string playlistB)

    // The window's MediaController, whose sticks a playlist can be exported
    // to; null: no other stick is offered.
    property var mediaController: null
    // The sticks other than this one (or folder libraries), a browsed
    // backup left out: {key, label, name, rekordboxPath, enginePath,
    // libraryId, refusal}. refusal says why no playlist can go there, "" when one
    // can. key is the stick's own (where it is mounted): a label is not,
    // two sticks may share one. Of those that do, name adds that place.
    // Asked when the playlist menu opens.
    function exportSticks() {
        return OtherSticks.list(root.mediaController?.sticks ?? null, root.rekordboxPath, root.enginePath, root.stickLabel)
            .map(({stick, other}) => {
                other.refusal = root.exportRefusal(stick, other);
                return other;
            });
    }
    // Why no playlist can go to that stick, as one line; "" when it can.
    function exportRefusal(stick, other) {
        if (!stick.mounted && !stick.isFolder) {
            return qsTr("%1 is not mounted").arg(other.name);
        }
        if (stick.libraryAccessDenied === true) {
            return qsTr("Seabass may not read %1").arg(other.name);
        }
        if (stick.unanswered === true) {
            return qsTr("%1 doesn't answer, try again in a moment").arg(other.name);
        }
        if (other.rekordboxPath.length === 0 && other.enginePath.length === 0) {
            return qsTr("%1 has no library Seabass can export to").arg(other.name);
        }
        if (stick.readOnly) {
            return qsTr("%1 is write-protected").arg(other.name);
        }
        // Not yet known to be writable: its reading is still out.
        if (stick.readOnlyKnown === false) {
            return qsTr("%1 is still being read, try again in a moment").arg(other.name);
        }
        return "";
    }
    // Those a playlist can go to.
    function exportTargets() {
        return root.exportSticks().filter(other => other.refusal.length === 0);
    }

    // The window's KeepRecordingController, which Save as FLAC on a
    // recording of Own Recordings runs through, as the Recordings page's
    // does; null: nothing is offered to save.
    property var keepController: null
    // Looks for a newer Seabass when a library is newer than this one reads.
    property var updateChecker: null

    readonly property bool hasRekordbox: rekordboxPath.length > 0
    readonly property bool hasEngine: enginePath.length > 0
    // OneLibrary lives alongside export.pdb under the same PIONEER root
    // (see ScanController::hasOneLibrary()'s own doc comment). It's a
    // third view onto the DeviceLibrary side of the stick, not a
    // separately-stored DetectedStick path, so it needs hasRekordbox
    // (the path it reads from) rather than a path of its own.
    readonly property bool hasOneLibrary: root.hasRekordbox && scanController.hasOneLibrary(root.rekordboxPath)
    // How many libraries the stick has: with one, a row's memberships (the
    // library shown) are every library's.
    readonly property int librariesOnStick: (root.hasRekordbox ? 1 : 0) + (root.hasOneLibrary ? 1 : 0)
        + (root.hasEngine ? 1 : 0)

    // Deliberately a plain property, not bound to appSettingsController.
    // preferredFormat (unlike every other page's FormatToggle). That
    // setting is a shared, persisted, binary Rekordbox/Engine choice used
    // by Clean Up, Sync, and Local Cue Backup, none of which understand a
    // third "onelibrary" value. Library-source browsing here is scoped to
    // just this page and doesn't persist across restarts.
    property string format: root.hasRekordbox ? "rekordbox" : "engine"
    // A plain function, not a cached property: QML evaluates onFormatChanged
    // before a *dependent* property like a cached "path" has re-settled, so
    // reading a cached path here could see the previous format's value.
    // A function call is always evaluated fresh against the current format.
    function currentPath() {
        // "onelibrary" reads from the same PIONEER root as "rekordbox" -
        // falls into this branch already, no separate case needed.
        return root.format === "engine" ? root.enginePath : root.rekordboxPath;
    }

    // A count with its noun in English, singular or plural.
    function plural(n, one, many) {
        return n === 1 ? "1 " + one : n + " " + many;
    }

    ScanController {
        id: scanController
        objectName: "scanController"
        // Off, the stick's recordings are not even listed.
        recordingsEnabled: root.ownRecordingsEnabled
        recordingsPlaylist: root.ownRecordingsEnabled ? root.ownRecordingsPlaylist : ""
        // playlistNames only becomes available once the (async) scan
        // finishes, so restoring the last-selected playlist has to wait
        // for this rather than happening at Component.onCompleted
        // alongside rescan() below.
        // A scan that ends without the saved playlist in its list (a
        // failed one) leaves no reveal for a later rescan to act on.
        onBusyChanged: {
            if (!scanController.busy) {
                const note = root.myTagsGoneNote;
                root.showListLeft();
                root.myTagsGoneNote = note;
                // The rows and the playlist are the new read's now, or the
                // read failed: either way the selection is judged by what
                // is listed (rescan() holds it).
                scanController.tracks.releaseSelectionScope();
                root.playlistToReveal = "";
                root.summaryPageToKeep = null;
                root.viewToKeep = "";
                root.listLeft = null;
                root.playlistToKeep = null;
            }
        }
        onPlaylistNamesChanged: {
            // A summary page stays on what it shows while that is still
            // listed; anything else goes back to the playlist picked last.
            // So does an artist or an album.
            const before = !scanController.busy ? "" : root.viewShown ? root.shownView : root.viewToKeep;
            if (!root.keepView() && !root.keepSummaryPage()) {
                root.restoreSelectedPlaylist(true);
            }
            root.noteMyTagsGone(before);
            root.listLeft = null;
            // The playlist menu's Restore original analysis is right the
            // first time it opens.
            root.originalAnalysisController.warmKeptCounts(root.rekordboxPath, root.enginePath);
        }
    }

    // Backs the "Merge with..." picker below, reuses CleanupController
    // wholesale (planManualMerge()/apply()) rather than a bespoke write
    // path, since a manual two-track merge is mechanically identical to
    // an auto-detected group's cleanup once the group exists.
    CleanupController {
        id: mergeController
    }

    // Backs the "click the waveform to add a cue" form in the track
    // details column (TrackDetailPanel).
    AddCueController {
        id: addCueController
    }

    // The hot cue pads of the zoomed waveform (#102), the app's one
    // CuePadController: it edits this page's stick while the page is open,
    // staged into the same session as everything else here.
    property var cuePadController: null
    readonly property bool editsHotCues: true
    function openCuePads() {
        if (root.cuePadController) {
            root.cuePadController.openStick(root.rekordboxPath, root.enginePath);
        }
    }
    Connections {
        target: root.cuePadController && ("objectName" in root.cuePadController) ? root.cuePadController : null
        ignoreUnknownSignals: true
        // The rows of the saved tracks, where they stand: the place in the
        // library is where the next cue is set.
        function onPadsSaved(files) {
            if (files && files.length > 0) {
                scanController.readRowsAgain(files);
            } else {
                root.rescan();
            }
        }
    }
    Component.onDestruction: {
        if (root.cuePadController) {
            root.cuePadController.openStick("", "");
        }
    }

    // A track's rating and comment, edited in the track details (#105),
    // staged into the same session and written by the same Save into
    // every catalog on the stick that lists the file.
    property var trackEditController: TrackEditController {}
    // Whether there is a controller to rate with (a test may hand the page
    // a plain object), which the rows' stars and the panel both need.
    readonly property bool hasTrackEditing: ("objectName" in root.trackEditController)
    Connections {
        target: ("objectName" in root.trackEditController) ? root.trackEditController : null
        ignoreUnknownSignals: true
        function onTracksSaved() {
            root.rescan();
        }
        // Ratings and comments the save left alone are staged again (#425):
        // said in its summary while that is open, else together over the
        // list, a line each.
        function onStagedAgain(notes, said) {
            const rest = [];
            for (let i = 0; i < said.length; ++i) {
                if (!editHost.replaceSummaryNote(notes[i], said[i])) {
                    rest.push(said[i]);
                }
            }
            const shown = rest.slice(0, 3);
            if (rest.length > shown.length) {
                const more = rest.length - shown.length;
                shown.push(more + (more === 1 ? " more was left alone. Its" : " more were left alone. Their")
                           + " track details show what the stick has now, and what is staged again.");
            }
            // What did not happen: a warning on the window's card (#546).
            if (shown.length > 0) {
                WindowToast.say(root, shown.join("\n"), {kind: "warning"});
            }
        }
    }
    // Leaving with that save: nothing is staged again behind the user.
    // Not a Binding: asking whether the controller has the property reads it,
    // and Qt 6.8 then sees the target depend on what is written to it.
    Connections {
        target: editHost
        function onLeavingAfterSaveChanged() {
            if (root.hasTrackEditing && ("leavingAfterSave" in root.trackEditController)) {
                root.trackEditController.leavingAfterSave = editHost.leavingAfterSave;
            }
        }
    }

    // Playlist editing (out of the experimental setting since 2026-11-19):
    // creating and deleting a playlist, adding a track to one and taking it
    // out, staged into the same session as an added cue, written by the
    // same Save into every library on the stick that has the playlist.

    // The playlist the list is showing, by name: set where the selection
    // is made, since the row number is the FILTERED list's when the
    // playlist filter is in use.
    property string shownPlaylist: ""

    // A folder of the sidebar picked: Browse then offers all the tracks
    // under it (shownFolder, its path), listed read only once the button is
    // pressed (folderTracksLoaded) and not before: nothing is read for a
    // folder nobody asked about. shownPlaylist is empty meanwhile, so
    // every question about the playlist shown (a drop, "Remove from", a
    // move) already answers "none".
    property string shownFolder: ""
    property var shownFolderPlaylists: []
    property bool folderTracksLoaded: false
    readonly property bool folderShown: root.shownFolder.length > 0

    // An artist or an album of the sidebar picked (#554): its key among the
    // scan's views (ScanController.showView()), "" for none. Listed at once,
    // read only as a folder's tracks are; shownPlaylist is empty meanwhile.
    property string shownView: ""
    readonly property bool viewShown: root.shownView.length > 0
    readonly property var viewInfo: root.viewShown && scanController.viewsRevision >= 0
        ? scanController.viewRow(root.shownView) : ({})
    readonly property string viewLabel: root.viewInfo.name ?? ""
    // The My Tags the list is narrowed to (#369), [{key, name, category}]:
    // the tracks that have all of them. Empty for any other list.
    readonly property var shownMyTags: Array.from(root.viewInfo.myTags ?? [])
    // `key` as the sidebar gives it: "" when the last tag was taken out,
    // which is all the tracks again.
    function showViewOrAll(key) {
        if (key.length > 0) {
            root.showView(key);
        } else {
            root.selectPlaylist(0, "");
        }
    }
    // Said where a tag is looked for: a track whose tags did not read may
    // have it.
    readonly property string myTagsUnreadHint: scanController.myTagsUnreadNote.length === 0 ? ""
        : " " + (scanController.hasMyTags ? qsTr("Some tags could not be read.") : qsTr("The My Tags could not be read."))
    // Of the tags the list was narrowed to before a read, those the library
    // has no more. Nothing where it has none at all, as Engine's.
    // Said over the list that is shown for it, until another is chosen.
    property string myTagsGoneNote: ""
    property string myTagsGoneList: ""
    readonly property string listShown: root.showingRecordings ? "recordings"
        : JSON.stringify([root.shownView, root.shownPlaylist, root.shownFolder])
    onListShownChanged: {
        // While the stick is read the list is left and comes back.
        if (!scanController.busy) {
            root.myTagsGoneNote = "";
        }
    }
    function noteMyTagsGone(before) {
        const gone = scanController.hasMyTags ? scanController.myTagsGone(before) : [];
        if (gone.length > 0) {
            root.myTagsGoneNote = gone.length === 1 ? qsTr("The tag \"%1\" was not found in this library.").arg(gone[0])
                : qsTr("These tags were not found in this library: %1.").arg(gone.join(", "));
            root.myTagsGoneList = root.listShown;
        }
    }
    // The view shown when the stick was asked to be read again, shown again
    // if the new list still has it; dropped as summaryPageToKeep is.
    property string viewToKeep: ""
    // The playlist or the folder's list shown when the stick was asked to be
    // read again, as {playlist, folder, playlists}: shown again when that
    // read fails or is cancelled, as its rows are listed still. null for
    // none, and once the names of a new list are in or another is picked.
    property var listLeft: null
    // A read of the stick ended without a list: what was shown before it.
    function showListLeft() {
        const left = root.listLeft;
        const view = scanController.currentView(root.viewToKeep);
        if (view.length > 0) {
            root.showView(view);
        } else if (left !== null && root.showingRecordings && root.ownRecordingsListed) {
            // Its playlist may not be on the stick yet.
            root.showOwnRecordings();
        } else if (root.summaryPageToKeep !== null && root.keepSummaryPage()) {
            return;
        } else if (left !== null && left.folder.length > 0) {
            root.showFolder(left.folder, left.playlists);
            root.loadFolderTracks();
        } else if (left !== null) {
            const index = scanController.playlistNames.indexOf(left.playlist);
            const listed = index >= 0 || root.newPlaylistNames.indexOf(left.playlist) >= 0;
            root.selectPlaylist(index >= 0 ? index + 1 : listed ? -1 : 0, listed ? left.playlist : "", false);
        }
    }
    function showView(key) {
        const fromRecordings = root.showingRecordings;
        // First of all: the selection is not judged by "All tracks" on the way.
        root.shownView = key;
        root.showingRecordings = false;
        root.selectedPlaylistIndex = 0;
        root.shownPlaylist = "";
        root.summaryPlaylist = "";
        root.summaryPageToKeep = null;
        root.viewToKeep = "";
        root.listLeft = null;
        root.forgetFolder();
        scanController.showView(key);
        if (fromRecordings && !scanController.busy) {
            root.offerQueue();
        }
    }
    // False when no view is to be kept, or the library has it no more.
    function keepView() {
        // The names changed without a read of the stick (a rename staged):
        // the list is still the view's.
        if (!scanController.busy) {
            return root.viewShown;
        }
        // Picked while the stick is read, or before that.
        const key = scanController.currentView(root.viewShown ? root.shownView : root.viewToKeep);
        root.viewToKeep = "";
        // A playlist the save just made is shown instead, as from any list.
        if (key.length === 0
                || (root.playlistToReveal.length > 0
                    && scanController.playlistNames.indexOf(root.playlistToReveal) >= 0)) {
            root.shownView = "";
            return false;
        }
        root.showView(key);
        return true;
    }
    // Whether the folder shown may hold a track: a folder without
    // playlists, or whose playlists are all known to be empty, has nothing
    // to list, so it says so at once and offers no button.
    readonly property bool folderMayHoldTracks: {
        const counts = scanController.playlistTrackCounts || {};
        return root.shownFolderPlaylists.some(name => counts[name] === undefined || counts[name] > 0);
    }
    // The summary page stands for the track list: for a folder until its
    // tracks are asked for, and for a playlist whose hover card's button
    // asked for the page (summaryPlaylist), until "Show Tracks".
    property string summaryPlaylist: ""
    readonly property bool summaryPageShown: (root.folderShown && !root.folderTracksLoaded)
        || (root.summaryPlaylist.length > 0 && root.summaryPlaylist === root.shownPlaylist && !root.showingRecordings)
    onSummaryPageShownChanged: {
        root.playAllNote = "";
        // The search is the list's: closed with it, not only hidden, so
        // the list comes back whole.
        if (root.summaryPageShown) {
            root.closeSearch();
        }
    }
    onShownFolderChanged: root.playAllNote = ""
    onSummaryPlaylistChanged: root.playAllNote = ""
    // What the page shows is asked of the scan again when the library was
    // read again, its cue points landed or an edit was staged, and only
    // while the page shows. A run of such changes (a scan ending sends
    // three) is answered once, a moment after the last (refreshSummary()).
    property int summaryRevision: 0
    readonly property var pageSummary: {
        root.summaryRevision;
        if (!root.summaryPageShown) {
            return ({});
        }
        return root.folderShown ? scanController.folderSummary(root.shownFolderPlaylists)
            : scanController.playlistSummary(root.summaryPlaylist);
    }
    readonly property var pageTracks: {
        root.summaryRevision;
        if (!root.summaryPageShown) {
            return [];
        }
        return root.folderShown ? scanController.folderTracks(root.shownFolderPlaylists)
            : scanController.playlistTracks(root.summaryPlaylist);
    }
    function refreshSummary() {
        if (root.summaryPageShown) {
            summaryRefreshTimer.restart();
        }
    }
    Timer {
        id: summaryRefreshTimer
        objectName: "summaryRefreshTimer"
        interval: 60
        onTriggered: root.summaryRevision += 1
    }
    Connections {
        target: scanController
        function onPlaylistNamesChanged() { root.refreshSummary(); }
        function onBusyChanged() { root.refreshSummary(); }
        function onCuesPendingChanged() { root.refreshSummary(); }
        function onTracksPublished() { root.refreshSummary(); }
        function onRowsNotRead() { root.rescan(); }
    }
    // Anything staged or taken back (a track added or moved, a delete, a
    // rename) may be about what the page shows.
    readonly property int editRevision: root.playlistEditController.pendingRevision
    onEditRevisionChanged: {
        // The playlist whose page is shown was staged for deletion: the
        // page closes and its (struck out) list shows, as the list of a
        // playlist does.
        if (root.summaryPlaylist.length > 0 && root.playlistEditController.isPlaylistStaged(root.summaryPlaylist) === true) {
            root.summaryPlaylist = "";
        }
        root.refreshSummary();
    }
    // The page open now, as {folder} or {playlist}; null for none.
    function heldSummaryPage() {
        if (!root.summaryPageShown) {
            return null;
        }
        return root.folderShown ? {folder: root.shownFolder} : {playlist: root.summaryPlaylist};
    }
    // The page that was open when the stick was asked to be read again
    // (rescan() clears what is shown): opened again when the new list
    // arrives, if it still lists it. Dropped by a pick meanwhile and by a
    // read that ends without a list.
    property var summaryPageToKeep: null
    // The playlists under a folder, as the sidebar's tree lists them now;
    // null when the tree has no such folder.
    function playlistsUnderFolder(path) {
        const rows = scanController.playlistTreeRows;
        const at = rows.findIndex(r => r.path === path && r.playlist !== true);
        if (at < 0) {
            return null;
        }
        const under = [];
        for (let i = at + 1; i < rows.length && rows[i].depth > rows[at].depth; ++i) {
            if (rows[i].playlist === true) {
                under.push(rows[i].path);
            }
        }
        return under;
    }
    // The list of playlists changed (the stick read again, a rename staged
    // or taken back): the summary page stays on its folder or playlist
    // while that is still listed, under its name now. False when there is
    // no page to keep or what it showed is gone; the caller then shows the
    // playlist picked last, as ever.
    function keepSummaryPage() {
        const held = root.summaryPageToKeep ?? root.heldSummaryPage();
        root.summaryPageToKeep = null;
        if (held === null) {
            return false;
        }
        // A playlist the save just made is shown instead (restoreSelectedPlaylist()).
        if (root.playlistToReveal.length > 0 && scanController.playlistNames.indexOf(root.playlistToReveal) >= 0) {
            return false;
        }
        if (held.folder !== undefined) {
            const path = scanController.currentPlaylistName(held.folder);
            const playlists = root.playlistsUnderFolder(path);
            if (playlists === null) {
                return false;
            }
            if (root.shownFolder !== path) {
                root.showFolder(path, playlists);
                return true;
            }
            if (JSON.stringify(playlists) !== JSON.stringify(root.shownFolderPlaylists)) {
                root.shownFolderPlaylists = playlists;
            }
            // A read of the stick put every track back in the list.
            scanController.showFolderTracks(root.folderRowsListed ? playlists : []);
            return true;
        }
        const name = scanController.currentPlaylistName(held.playlist);
        const index = scanController.playlistNames.indexOf(name);
        if (index < 0 || (name === root.ownRecordingsPlaylist && root.ownRecordingsListed)) {
            return false;
        }
        root.showingRecordings = false;
        root.leaveFolder();
        root.selectedPlaylistIndex = index + 1;
        root.shownPlaylist = name;
        root.summaryPlaylist = name;
        // A read of the stick dropped the filter.
        scanController.filterByPlaylist(name);
        return true;
    }
    // Search, "Sort by" and Zoom are the track list's: they fade out while
    // the summary page shows and back in with the list.
    property real listToolsOpacity: root.summaryPageShown ? 0 : 1
    Behavior on listToolsOpacity {
        NumberAnimation { duration: 180; easing.type: Easing.InOutQuad }
    }
    // The playlist's own name, as its sidebar row has it.
    readonly property string summaryPlaylistLabel: {
        const rows = scanController.playlistTreeRows;
        const found = rows.find(r => r.path === root.summaryPlaylist);
        return found ? found.name : root.summaryPlaylist;
    }
    function showPlaylistPage(index, name) {
        // A playlist the list does not have (index 0 is "All tracks"): the
        // page stays as it is rather than the pick going to the library.
        if (index < 1) {
            return;
        }
        root.selectPlaylist(index, name);
        // Not when the pick went elsewhere (Own Recordings' playlist is its
        // row, which has no page).
        if (root.shownPlaylist === name && !root.showingRecordings) {
            root.summaryPlaylist = name;
        }
    }
    // "Play All" on the summary page: the tracks in their own order (a
    // folder's playlists as the sidebar lists them, each in its own
    // order), whatever the list was sorted or narrowed by. The list is the
    // player's queue, so it is put in that order and its first track that
    // can play is started; the player moves on down the list by itself.
    // The page stays, and the details pane is not opened.
    // The list is touched only as far as it is not there yet: a search
    // already closed, an order already the playlist's and a folder's rows
    // already listed are left alone, and "Show All Tracks" afterwards
    // finds the rows listed (folderRowsListed). With nothing to play the
    // page says so and the list, its order and the queue stay as they are.
    property string playAllNote: ""
    property bool folderRowsListed: false
    function playAllOnPage() {
        if (scanController.busy) {
            return;
        }
        if (root.pageTracks.length === 0) {
            root.playAllNote = root.nothingToPlayText();
            return;
        }
        if (root.searchExpanded) {
            root.closeSearch();
        }
        if (root.sortField !== "playlist" || !root.sortAscending) {
            root.sortField = "playlist";
            root.sortAscending = true;
            root.applySort();
        }
        if (root.folderShown && !root.folderRowsListed) {
            scanController.showFolderTracks(root.shownFolderPlaylists);
            root.folderRowsListed = true;
        }
        const count = scanController.tracks.rowCount();
        for (let i = 0; i < count; ++i) {
            const row = scanController.tracks.trackAt(i);
            if (!row || row.unreadable === true || row.recording === true) {
                continue;
            }
            root.playAllNote = "";
            root.offerQueue();
            root.playbackController.load(root.format, root.currentPath(), row.sourceId, row.filePath, row.title,
                row.artist, row.artworkPath, row.cues);
            return;
        }
        root.playAllNote = root.nothingToPlayText();
    }
    // A cover on the summary page: that track plays, as a click on a row's
    // cover plays it. The page stays and the list is left as it is. The
    // row of the list has the cues; a track the list does not show
    // (a folder's rows are not listed yet) plays from what the page knows.
    function playTrackOnPage(sourceId) {
        const found = root.pageTracks.find(track => track.sourceId === sourceId);
        if (!found || found.streamingSource) {
            return;
        }
        const index = scanController.tracks.indexOfSourceId(sourceId);
        const listed = index >= 0 ? scanController.tracks.trackAt(index) : null;
        if (listed && (listed.unreadable === true || listed.recording === true)) {
            return;
        }
        const row = listed || found;
        if (listed) {
            root.offerQueue();
        }
        root.playbackController.load(root.format, root.currentPath(), row.sourceId, row.filePath, row.title,
            row.artist, row.artworkPath, row.cues || [], row.fallbackArtworkPath || "");
    }
    function nothingToPlayText() {
        return root.folderShown
            ? qsTr("Nothing to play. No playlist under this folder holds a track that is on the stick yet. "
                   + "Add tracks to one of them and save, then press Play All again.")
            : qsTr("Nothing to play. This playlist holds no track that is on the stick yet. "
                   + "Add tracks to it and save, then press Play All again.");
    }
    readonly property string folderReadOnlyText: qsTr("This is a folder. It shows all tracks in its subfolders and playlists, so the list cannot be changed here.")
    // The folder's own name, as its sidebar row has it.
    readonly property string folderLabel: {
        const rows = scanController.playlistTreeRows;
        const found = rows.find(r => r.path === root.shownFolder);
        return found ? found.name : root.shownFolder;
    }
    function showFolder(path, playlists) {
        const fromRecordings = root.showingRecordings;
        root.showingRecordings = false;
        root.selectedPlaylistIndex = 0;
        root.shownPlaylist = "";
        root.summaryPlaylist = "";
        root.shownFolder = path;
        root.shownView = "";
        root.summaryPageToKeep = null;
        root.viewToKeep = "";
        root.listLeft = null;
        root.shownFolderPlaylists = playlists;
        root.folderTracksLoaded = false;
        root.folderRowsListed = false;
        scanController.showFolderTracks([]);
        if (fromRecordings && !scanController.busy) {
            root.offerQueue();
        }
    }
    function loadFolderTracks() {
        root.folderTracksLoaded = true;
        // Play All has listed them already.
        if (!root.folderRowsListed) {
            scanController.showFolderTracks(root.shownFolderPlaylists);
            root.folderRowsListed = true;
        }
    }
    // Another list than a folder's or a view's is shown.
    function leaveFolder() {
        root.shownView = "";
        root.viewToKeep = "";
        root.listLeft = null;
        root.forgetFolder();
    }
    function forgetFolder() {
        root.shownFolder = "";
        root.shownFolderPlaylists = [];
        root.folderTracksLoaded = false;
        root.folderRowsListed = false;
    }

    // Own Recordings (Experimental, as the rest of Own Recordings): a
    // fixed row under "All tracks" while the stick holds a recording the
    // players left on it or a playlist "Own Recordings" (or an import
    // waits to make it). The row is that playlist: it lists the
    // playlist's tracks as any playlist, and after them the recordings
    // (ScanController.showRecordings()); the playlist is not listed a
    // second time. "Add to the library" on a recording saved as FLAC
    // imports the FLAC into it, made in every library that lacks it by
    // the same save. Off, the sidebar and
    // the list are as they were without it, the playlist an ordinary one.
    readonly property bool ownRecordingsEnabled: root.appSettingsController.experimentalFeaturesEnabled === true
    readonly property string ownRecordingsPlaylist: "Own Recordings"
    readonly property bool ownRecordingsPlaylistOnStick: scanController.playlistNames.indexOf(root.ownRecordingsPlaylist) >= 0
    readonly property bool ownRecordingsListed: root.ownRecordingsEnabled && (scanController.recordingCount > 0
        || root.ownRecordingsPlaylistOnStick || root.newPlaylistNames.indexOf(root.ownRecordingsPlaylist) >= 0)
    // The row shown is Own Recordings: shownPlaylist is its playlist then,
    // which every question about the playlist shown (a drop at a place,
    // "Remove from", a move) asks of, made or not yet. Kept across a new
    // read of the stick while the row is there (restoreSelectedPlaylist());
    // gone with it.
    property bool showingRecordings: false
    onOwnRecordingsListedChanged: {
        if (!root.ownRecordingsListed && root.showingRecordings) {
            root.restoreSelectedPlaylist();
        } else if (root.ownRecordingsListed && !root.showingRecordings
                   && root.shownPlaylist === root.ownRecordingsPlaylist) {
            // The playlist shown is the row now.
            root.showOwnRecordings();
        }
    }
    // What waits for Save about the row's playlist, which the row's menu
    // takes back and the ways into it heed: a delete of the stick
    // playlist (staged with Experimental off, say), and its making by a
    // track dragged onto the row or by the import that waits.
    readonly property bool ownRecordingsPendingDelete: root.playlistEditController.pendingRevision >= 0
        && root.playlistEditController.isPlaylistStaged(root.ownRecordingsPlaylist) === true
    // ...with its tracks ("Delete playlist and its tracks"): Keep takes both back.
    readonly property bool ownRecordingsPendingTracksDelete: root.ownRecordingsPendingDelete
        && ("isTracksDeleteStaged" in root.playlistEditController)
        && root.playlistEditController.isTracksDeleteStaged(root.ownRecordingsPlaylist) === true
    readonly property bool ownRecordingsMadeByDrag: root.playlistEditController.pendingRevision >= 0
        && root.playlistEditController.isNewPlaylistStaged(root.ownRecordingsPlaylist) === true
    readonly property bool ownRecordingsMadeByImport: root.trackImportController.stagedPlaylistIsNew === true
        && root.trackImportController.stagedPlaylist === root.ownRecordingsPlaylist
    // A rename staged from or to the row's playlist's name (with
    // Experimental off, say), as {from, to}; null for none. Save would
    // leave the playlist under two names if anything went into it now.
    readonly property var ownRecordingsRename: {
        if (root.playlistEditController.pendingRevision < 0 || !("pendingRenames" in root.playlistEditController)) {
            return null;
        }
        const renames = root.playlistEditController.pendingRenames;
        const name = root.ownRecordingsPlaylist;
        if (renames[name] !== undefined) {
            return {from: name, to: renames[name]};
        }
        const from = Object.keys(renames).find(key => renames[key] === name);
        return from !== undefined ? {from: from, to: name} : null;
    }
    // Why nothing can be added to the row's playlist now, "" when it can:
    // PlaylistEditController::addToPlaylistMakingItWhereMissing's rule, in
    // its words, for the import too.
    function ownRecordingsRefusal() {
        if (root.ownRecordingsPendingDelete) {
            return qsTr("\"%1\" is to be deleted when you Save. Keep it first (the row's menu), then add to it.")
                .arg(root.ownRecordingsPlaylist);
        }
        if (root.ownRecordingsRename !== null) {
            return qsTr("\"%1\" is to be renamed \"%2\" when you Save. Keep its name first (the row's menu), then "
                        + "add to it.").arg(root.ownRecordingsRename.from).arg(root.ownRecordingsRename.to);
        }
        // Tracks staged into it before, into the libraries that have it now
        // only (with Experimental off, say): made where missing now, the
        // others would have it without them.
        if (typeof root.playlistEditController.partialAdditionsRefusal === "function") {
            return root.playlistEditController.partialAdditionsRefusal(root.ownRecordingsPlaylist);
        }
        return "";
    }
    // Every way a track of the library goes into a playlist from Browse
    // (the drag card, the track menu's Add to): the row's playlist by its
    // one rule, made by the same save wherever a library lacks it and the
    // track then in it in every library; any other as it always was.
    // False when refused at once (said already).
    function addTrackToPlaylist(playlist, filePath, title, toIndex, moveFrom) {
        if (root.isOwnRecordings(playlist)) {
            return !root.refusesIntoOwnRecordings() && root.playlistEditController.addToPlaylistMakingItWhereMissing(
                root.rekordboxPath, root.enginePath, playlist, filePath, title, toIndex, moveFrom,
                root.playlistTitles(moveFrom));
        }
        return root.playlistEditController.addToPlaylist(root.rekordboxPath, root.enginePath, playlist, filePath, title,
                                                         toIndex, moveFrom, root.playlistTitles(playlist),
                                                         root.playlistTitles(moveFrom));
    }
    // The same for several (#564), at the end: one look at the stick, all
    // staged or none.
    function addTracksToPlaylist(playlist, tracks, moveFrom) {
        const given = root.asGiven(tracks);
        if (root.isOwnRecordings(playlist)) {
            return !root.refusesIntoOwnRecordings()
                && root.playlistEditController.addTracksToPlaylistMakingItWhereMissing(
                    root.rekordboxPath, root.enginePath, playlist, given, moveFrom, root.playlistTitles(moveFrom));
        }
        return root.playlistEditController.addTracksToPlaylist(root.rekordboxPath, root.enginePath, playlist, given,
                                                               moveFrom, root.playlistTitles(playlist),
                                                               root.playlistTitles(moveFrom));
    }
    // What the controller takes of a track.
    function asGiven(tracks) {
        return tracks.map(track => ({filePath: track.filePath, title: track.title}));
    }
    function isOwnRecordings(playlist) {
        return playlist === root.ownRecordingsPlaylist && root.ownRecordingsEnabled;
    }
    // Nothing goes into it now, and why is said.
    function refusesIntoOwnRecordings() {
        const refusal = root.ownRecordingsRefusal();
        // Made by the import that waits: the add would find it only
        // where it is already, and be left out of the others.
        const why = refusal.length > 0 ? refusal : root.ownRecordingsMadeByImport
            ? qsTr("\"%1\" is made by the import waiting for Save. Save first, then add tracks to it.")
                .arg(root.ownRecordingsPlaylist)
            : "";
        if (why.length > 0) {
            playlistEditMessage.show(why, true, qsTr("Not added"));
        }
        return why.length > 0;
    }
    // Those of the tracks that can be taken out of the playlist shown, and
    // those that leave it already: trackMenu.canRemove and trackMenu.staged,
    // for several.
    function removableTracks(tracks) {
        return root.takenFromShown(tracks).filter(track => !root.leavesShown(track));
    }
    function leavingTracks(tracks) {
        return root.takenFromShown(tracks).filter(track => root.leavesShown(track));
    }
    function leavesShown(track) {
        return root.playlistEditController.isRemovalStaged(root.shownPlaylist, track.filePath) === true
            && (track.pendingAddition !== true || root.leavesPlaylist(root.shownPlaylist, track.filePath));
    }
    // Those of the leaving tracks that Save takes out in other libraries
    // only: a move into a playlist the library shown does not have.
    function leavingElsewhere(tracks) {
        return tracks.filter(track => !root.leavesPlaylist(root.shownPlaylist, track.filePath));
    }
    function takenFromShown(tracks) {
        return root.shownPlaylist.length === 0 ? [] : tracks.filter(track => track.filePath.length > 0
            && (track.importChangeId ?? "").length === 0 && track.awaitingRead !== true && track.recording !== true
            && (track.playlistNames ?? []).indexOf(root.shownPlaylist) >= 0);
    }
    // Out of `playlist`. Tracks that are in it only because they are staged
    // to be added have that taken back.
    function removeTracks(playlist, tracks) {
        const given = root.asGiven(tracks);
        if (tracks.every(track => track.pendingAddition === true)) {
            root.playlistEditController.keepTracksOutOfPlaylist(playlist, given);
        } else {
            root.playlistEditController.removeTracksFromPlaylist(root.rekordboxPath, root.enginePath, playlist,
                                                                 given, root.playlistTitles(playlist));
        }
    }
    // Those of `tracks` that are not in `some`.
    function without(tracks, some) {
        const ids = new Set(some.map(track => track.sourceId));
        return tracks.filter(track => !ids.has(track.sourceId));
    }
    // What is left out of an action on the selected tracks: how many, and
    // why, in one sentence. "" when it is none.
    function leftOutText(tracks, left) {
        if (left.length === 0) {
            return "";
        }
        const counts = new Map();
        for (const track of left) {
            const why = track.recording === true ? qsTr("%1 only recorded on a player, not in the library")
                : (track.streamingSource ?? "").length > 0 || track.filePath.length === 0 ? qsTr("%1 with no file on the stick")
                : track.awaitingRead === true ? qsTr("%1 waiting to be read from the stick")
                : track.pendingImport === true ? qsTr("%1 waiting to be imported")
                : (track.importChangeId ?? "").length > 0 ? qsTr("%1 put there by the import that waits for Save")
                : track.unreadable === true ? qsTr("%1 waiting to be read from the stick")
                : root.shownPlaylist.length > 0 && root.leavesShown(track)
                ? (root.leavingElsewhere([track]).length > 0 ? qsTr("%1 leaving the playlist in other libraries already")
                                                             : qsTr("%1 leaving the playlist already"))
                : qsTr("%1 not in the playlist");
            counts.set(why, (counts.get(why) ?? 0) + 1);
        }
        const whys = Array.from(counts).map(([why, count]) => why.arg(count)).join(", ");
        return left.length === 1 ? qsTr("1 of the %1 selected tracks stays as it is: %2.").arg(tracks.length).arg(whys)
            : qsTr("%1 of the %2 selected tracks stay as they are: %3.").arg(left.length).arg(tracks.length).arg(whys);
    }
    readonly property var sidebarFixedRows: [{kind: "all", name: "All tracks"}]
        .concat(root.ownRecordingsListed
                ? [{kind: "recordings", name: "Own Recordings", playlist: root.ownRecordingsPlaylist}] : [])
    // What a recording's row is, and why it offers none of a track's edits.
    readonly property string recordingRowText: qsTr("A recording a player left on the stick. It is not in the "
                                                    + "library, so it has no cues, tags or analysis, and it goes "
                                                    + "into no playlist.")
    // ...and of one whose FLAC the library has: the WAV is a second copy.
    function recordingInLibraryText(title) {
        return qsTr("A recording a player left on the stick. Saved as FLAC, it is in the library as \"%1\", so "
                    + "this WAV is a second copy of it.").arg(title);
    }
    property var playlistEditController: PlaylistEditController { libraryShown: root.format }
    Connections {
        target: ("objectName" in root.playlistEditController) ? root.playlistEditController : null
        ignoreUnknownSignals: true
        function onPlaylistsSaved() {
            // A playlist this Save created is written last on the stick, so
            // the reread lists it last: reveal it there (#319).
            const created = root.createdBySave;
            root.createdBySave = "";
            root.rescan();
            // After rescan(), which drops any reveal still pending.
            root.playlistToReveal = created;
        }
        function onStagedEditsNotKept(file) {
            playlistEditMessage.show(qsTr("Seabass cannot keep a copy of your unsaved playlist edits on this computer, so they would be lost if it closed unexpectedly. Save to keep them. The file is %1.").arg(file),
                false, qsTr("Edits not backed up"), true);
        }
        function onErrorMessageChanged() {
            if (root.playlistEditController.errorMessage.length > 0) {
                // Seabass kept a track it could have deleted wrongly: that
                // is a decision, and nothing went wrong.
                const stays = root.playlistEditController.trackStays === true;
                playlistEditMessage.show(root.playlistEditController.errorMessage, !stays,
                                         stays ? qsTr("This track stays on the stick") : "");
                // Refused: nothing is coming to take the held place.
                root.settled();
                root.keyDelete = null;
                root.keyRemoval = null;
            }
        }
        // A create the name dialog asked for is staged (its lookup
        // confirmed the name): the track dropped with the name goes in now.
        // A name the stick already has is the create's own refusal and
        // takes no track.
        function onCreateStaged(playlist) {
            if (root.pendingNewPlaylistTrack === null || playlist !== root.pendingNewPlaylistName) {
                return;
            }
            const track = root.pendingNewPlaylistTrack;
            root.pendingNewPlaylistTrack = null;
            root.pendingNewPlaylistName = "";
            if (scanController.playlistNames.indexOf(playlist) >= 0) {
                return;
            }
            if (track.tracks !== undefined) {
                root.addTracksToPlaylist(playlist, track.tracks, "");
            } else {
                root.addTrackToPlaylist(playlist, track.filePath, track.title, -1, "");
            }
        }
        // The create's lookup refused the name: no createStaged is coming for
        // it, so whatever the accepted dialog left waiting (the dropped
        // track, the name) is let go of here -- a later create of the same
        // name through another path that shares this controller says so with
        // createStaged, and must find nothing held for it.
        function onCreateRefused(name) {
            if (name === root.pendingNewPlaylistName) {
                root.pendingNewPlaylistTrack = null;
                root.pendingNewPlaylistName = "";
            }
        }
        // Staged, leaving a library alone the person may have expected
        // it to reach (a folder of the playlist's name).
        function onStagedWithNote(message) {
            playlistEditMessage.show(message, false, qsTr("Not in every library"));
        }
        function onMovesTakenBack(message) {
            playlistEditMessage.show(message, false, qsTr("Not moved"));
        }
        // Staged beside one that differs only in capitals (#512).
        function onStagedBesideLookAlike(message) {
            playlistEditMessage.show(message, false, qsTr("One like it already"));
        }
        // The edit asked for at a place is staged: the list shows it there
        // (the page's pending* bindings answer the same signal), and the
        // held place can close. After them, not before.
        function onPendingChanged() {
            if (root.settleGap >= 0) {
                Qt.callLater(root.settled);
            }
            root.sayKeyDelete();
            root.sayKeyRemoval();
            // The real controller has no signal for its revision: this is
            // the one it sends.
            Qt.callLater(root.reviewPlaylistPopups);
        }
        // A staged delete or rename may leave a popup listing the wrong
        // playlist.
        function onPendingRevisionChanged() {
            Qt.callLater(root.reviewPlaylistPopups);
        }
    }

    // A move or an add asked for at a place in the list is staged off the
    // GUI thread (PlaylistEditController looks the playlist up first), so
    // the list shows it a moment after the release. Meanwhile the place
    // stays open, the faded copy in it (dropGap.heldIndex), so the rows
    // never go back to their old order before sliding to the new one.
    // Closed when the staging is shown, refused, or after a second at most.
    property int settleGap: -1
    property var settleTrack: null
    function settle(gapIndex) {
        root.settleGap = gapIndex;
        root.settleTrack = trackDrag;
        settleTimeout.restart();
    }
    function settled() {
        settleTimeout.stop();
        root.settleGap = -1;
        root.settleTrack = null;
    }
    Timer {
        id: settleTimeout
        interval: 1000
        onTriggered: root.settled()
    }
    MessagePopup {
        id: playlistEditMessage
        objectName: "playlistEditMessage"
    }

    // Track import (experimental): audio files and folders from the
    // computer, dropped on a playlist, on the track list or on the empty
    // part of the playlist list, or picked from a playlist's menu. Staged
    // into the same session; Save copies them to the stick and lists them
    // in every library on it.
    readonly property bool trackImportEnabled: root.appSettingsController.experimentalFeaturesEnabled === true
    // Switched off, it stages nothing new; what waits stays staged.
    property var originalAnalysisController: OriginalAnalysisController {}
    property var trackImportController: TrackImportController {}
    // An import's (or Analyse again's) Save copying in the background
    // (saveInBackground): the page stays usable, its progress is in the
    // import panel, and the edits wait. The session writes one change at a
    // time, so every item that would stage one is greyed out meanwhile and
    // says why (copyRefusal).
    readonly property bool copyingToStick: root.trackImportController.copying === true
    readonly property string copyRefusal: root.trackImportController.copyRefusal ?? ""
    // What the panel says for a moment once such a save landed whole:
    // "Imported 12 tracks". A save that did not shows its summary instead.
    property string copyDoneText: ""
    property int copiedTracks: 0
    property int copiedAnalyses: 0
    onCopyingToStickChanged: {
        if (root.copyingToStick) {
            root.copyDoneText = "";
            root.copiedTracks = root.trackImportController.copyTrackCount ?? 0;
            root.copiedAnalyses = root.trackImportController.copyAnalysisCount ?? 0;
        }
    }
    Timer {
        id: copyDoneTimer
        objectName: "copyDoneTimer"
        interval: 4000
        onTriggered: root.copyDoneText = ""
    }
    // The items greyed out while tracks are copied: one line at the top of
    // each edit menu says why (a disabled item takes no hover, so a
    // tooltip on it would never show).
    component CopyingNote: MenuItem {
        id: copyingNote
        objectName: "copyingNote"
        // What the menu still takes while the copy writes: said after why
        // the rest waits.
        property string stillTakes: ""
        visible: root.copyingToStick
        enabled: false
        height: visible ? implicitHeight : 0
        contentItem: Label {
            textFormat: Text.PlainText
            text: copyingNote.stillTakes.length > 0 ? root.copyRefusal + " " + copyingNote.stillTakes : root.copyRefusal
            wrapMode: Text.WordWrap
            color: Theme.textMuted
        }
        implicitWidth: Theme.scaled(320)
    }
    // The switch, for whichever controller the page has: one that is not
    // told stages nothing.
    Binding {
        target: root.trackImportController
        property: "experimentalEnabled"
        value: root.trackImportEnabled
        when: root.trackImportController !== null && ("experimentalEnabled" in root.trackImportController)
    }
    Connections {
        target: ("objectName" in root.trackImportController) ? root.trackImportController : null
        ignoreUnknownSignals: true
        function onTracksImported() {
            root.rescan();
        }
        function onErrorMessageChanged() {
            if (root.trackImportController.errorMessage.length > 0) {
                // Headed as what did not happen: Analyse again imports nothing.
                playlistEditMessage.show(root.trackImportController.errorMessage, true,
                                         root.trackImportController.errorSource === "reanalysis"
                                             ? qsTr("Not analysed again") : qsTr("Not imported"));
            }
        }
        function onNoRoomAsked() {
            importNoRoomDialog.noRoom = root.trackImportController.noRoom;
            importNoRoomDialog.open();
        }
        // The look for playlists (#461) is done: asked about when it found
        // any, said in the page's usual place when it was refused, and the
        // offer imported as before when there were none.
        function onPlaylistLookFinished() {
            if (root.playlistLookOffer.length === 0) {
                return;
            }
            const found = root.trackImportController.playlistImport;
            if (found && found.refusal.length > 0) {
                root.playlistLookOffer = [];
                playlistEditMessage.show(found.refusal, true, qsTr("Not imported"));
            } else if (found && found.count > 0) {
                playlistImportDialog.open();
            } else {
                root.importTracksOnly();
            }
        }
        // Tracks taken out of a waiting import left playlists of its
        // folder with none: said on its own, the import's result not
        // opened again.
        function onPlaylistsTakenBack(playlists, note) {
            if (root.takenBackNotes !== null) {
                root.takenBackNotes.push(note);
                return;
            }
            playlistEditMessage.show(note, false, qsTr("Import changed"));
        }
        function onResultReady() {
            importResultDialog.leftAside = root.playlistsLeftAside;
            root.playlistsLeftAside = "";
            importResultDialog.outcome = root.trackImportController.lastResult;
            importResultDialog.open();
        }
        function onReanalysisReady() {
            reanalysisResultDialog.outcome = root.trackImportController.lastReanalysis;
            reanalysisResultDialog.open();
        }
    }
    // Escape stops the import (or Analyse again) being prepared, as Escape
    // backs out of anything not yet committed (Clean Up's staging):
    // nothing is staged of it. Only an Escape nothing else takes: whatever
    // has the keyboard and does something with Escape itself (the drag
    // card asking what a drop should do, the comment being edited, the
    // open strip, a menu or a dialog over the page) keeps it, and so does
    // a text field, which is for typing. Whatever comes to have an Escape
    // of its own later keeps it too, with nothing to add here:
    //
    // - With the keyboard on the page, the key goes to the item that has
    //   it, and on up through the items it is in to the page, which
    //   takes it (Keys below) only when none of them did.
    // - With the keyboard on none of the page's items (on the window
    //   itself, or on the player bar), there is
    //   nothing on the page to take the key: the window's shortcut does.
    //   A menu or a dialog has the keyboard in the overlay, which keeps
    //   its own keys, so the shortcut stays off then.
    readonly property Item keyboardItem: root.Window.activeFocusItem
    readonly property bool typingInField: root.keyboardItem !== null && root.keyboardItem.hasOwnProperty("cursorPosition")
    function within(item, ancestor) {
        for (let at = item; at !== null && ancestor !== null; at = at.parent) {
            if (at === ancestor) {
                return true;
            }
        }
        return false;
    }
    // The look for a folder's playlists, before its dialog (#461): shown
    // on the import's strip, stopped as the import is.
    readonly property bool lookingForPlaylists: root.trackImportController.lookingForPlaylists === true
        && root.playlistLookOffer.length > 0 && !playlistImportDialog.visible
    readonly property bool importCancellableByEscape: (root.trackImportController.busy === true || root.lookingForPlaylists)
        && root.visible && (root.StackView.view === null || root.StackView.status === StackView.Active)
    function cancelImportOrLook() {
        if (root.lookingForPlaylists) {
            root.stopPlaylistLook();
        } else {
            root.trackImportController.cancel();
        }
    }
    // A drag under way goes first: it began on a row, which has the keyboard,
    // so its Escape comes here and not to the drag card.
    Keys.onEscapePressed: (event) => {
        if (root.dragging) {
            trackDrag.close();
            event.accepted = true;
            return;
        }
        event.accepted = root.importCancellableByEscape && !root.typingInField;
        if (event.accepted) {
            root.cancelImportOrLook();
        }
    }
    Shortcut {
        objectName: "cancelImportShortcut"
        sequences: [StandardKey.Cancel]
        enabled: root.importCancellableByEscape && !root.typingInField
            && !root.within(root.keyboardItem, root) && !root.within(root.keyboardItem, root.Overlay.overlay)
        onActivated: root.cancelImportOrLook()
    }
    // `files` into `playlist` ("" for none), which the save makes when
    // `create`; atIndex below 0 for its end. `titles`: the playlist's,
    // where the row it was asked on is known; else those of its one row.
    function importFiles(files, playlist, create, atIndex, titles) {
        // A folder's playlists being looked for, or asked about (#461):
        // what comes now would replace that folder or slip in beside it,
        // so it is refused with why, never dropped without a word.
        if (root.playlistLookOffer.length > 0) {
            playlistEditMessage.show(playlistImportDialog.visible
                ? qsTr("Answer the question about the playlists of the folder dropped before, then drop this again.")
                : qsTr("Seabass is still looking for playlists in the folder dropped before. Wait for it or cancel it, "
                       + "then drop this again."), true, qsTr("Not imported"));
            return;
        }
        // Own Recordings' playlist, whichever way the files came: made by
        // the same save in every library that lacks it, the files then in
        // it in all of them (TrackImportController::
        // importMakingPlaylistWhereMissing()). An import that waits for it
        // is joined, the files added last first.
        if (playlist === root.ownRecordingsPlaylist && root.ownRecordingsEnabled) {
            const refusal = root.ownRecordingsRefusal();
            if (refusal.length > 0) {
                playlistEditMessage.show(refusal, true, qsTr("Not imported"));
                return;
            }
            // Made with the tracks dragged onto the row: an import is
            // checked against the stick as it is, so it cannot join them.
            if (root.ownRecordingsMadeByDrag) {
                playlistEditMessage.show(qsTr("\"%1\" waits to be made by Save, with the tracks dragged onto it. Save "
                                              + "first, then add to it.").arg(playlist), true, qsTr("Not imported"));
                return;
            }
            root.trackImportController.importMakingPlaylistWhereMissing(root.rekordboxPath, root.enginePath, files,
                                                                        playlist, atIndex);
            return;
        }
        // More for the playlist an import that waits will make: the
        // controller joins the two.
        const joins = playlist.length > 0 && root.trackImportController.stagedPlaylistIsNew === true
            && root.trackImportController.stagedPlaylist === playlist;
        if (joins) {
            root.trackImportController.importFiles(root.rekordboxPath, root.enginePath, files, playlist, true, -1);
            return;
        }
        if (playlist.length > 0 && !create && root.newPlaylistNames.indexOf(playlist) >= 0) {
            playlistEditMessage.show(qsTr("\"%1\" is not on the stick yet. Save first, then import into it.").arg(playlist),
                                     true, qsTr("Not imported"));
            return;
        }
        // Into no playlist, a folder or a playlist file: its playlists are
        // looked for first (#461), and asked about when there are any.
        // Not while an import waits or runs: that one is joined or queued
        // as before, and said to have left the playlists aside (S7). A
        // look that is refused says why, and nothing is imported (S8).
        const looks = playlist.length === 0 && root.mayHoldPlaylists(files)
            && (root.trackImportController.playlistImport ?? null) !== null;
        const importInHand = root.trackImportController.busy === true || root.trackImportController.copying === true
            || root.trackImportController.importWaiting === true || (root.trackImportController.stagedCount ?? 0) > 0
            || (root.trackImportController.queue ?? []).length > 0;
        if (looks && !importInHand) {
            root.playlistLookOffer = files;
            if (!root.trackImportController.lookForPlaylists(root.rekordboxPath, root.enginePath, files)) {
                root.playlistLookOffer = [];
            }
            return;
        }
        if (looks) {
            const waits = root.trackImportController.busy !== true && root.trackImportController.copying !== true
                && (root.trackImportController.queue ?? []).length === 0;
            const aside = waits
                ? qsTr("This folder's playlists were not looked for, because an import was waiting. Save, then drop the "
                       + "folder again to import any it holds.")
                : qsTr("This folder's playlists were not looked for, because an import was running. Save once it is "
                       + "done, then drop the folder again to import any it holds.");
            if (waits) {
                // Joined to the import that waits: said with its result.
                root.playlistsLeftAside = aside;
            } else {
                playlistEditMessage.show(aside, false, qsTr("Playlists not looked for"));
            }
        }
        root.trackImportController.importFiles(root.rekordboxPath, root.enginePath, files, playlist, create, atIndex,
                                               create ? [] : (titles !== undefined ? titles : root.playlistTitles(playlist)));
    }
    // What was offered while its playlists are looked for and asked about.
    property var playlistLookOffer: []
    // Said with the next result: a folder joined to the import that
    // waited, its playlists not looked for.
    property string playlistsLeftAside: ""
    // The look in hand stopped by the person: the strip's Cancel, Escape.
    function stopPlaylistLook() {
        root.playlistLookOffer = [];
        root.trackImportController.cancelPlaylistLook();
    }
    // Tracks taken out of the import, several changes at once: the
    // playlists that go with them said once, together (review N1).
    property var takenBackNotes: null
    // A playlist file, or what may be a folder (not an audio file by its
    // name): worth a look for playlists.
    function mayHoldPlaylists(files) {
        const audio = (root.trackImportController.fileDialogFilter ? root.trackImportController.fileDialogFilter() : "")
            .toLowerCase().split(" ").map(pattern => pattern.replace(/^\*/, ""));
        return files.some(file => {
            const path = decodeURIComponent(String(file)).toLowerCase().replace(/\/+$/, "");
            const name = path.substring(path.lastIndexOf("/") + 1); // path-ok: a file path offered to the import
            if (/\.(m3u|m3u8|pls|xspf)$/.test(name)) {
                return true;
            }
            const dot = name.lastIndexOf(".");
            return dot < 0 || audio.indexOf(name.substring(dot)) < 0;
        });
    }
    // The offer without its playlists, as before the look.
    function importTracksOnly() {
        const files = root.playlistLookOffer;
        root.playlistLookOffer = [];
        root.trackImportController.cancelPlaylistLook();
        if (files.length > 0) {
            root.trackImportController.importFiles(root.rekordboxPath, root.enginePath, files, "", false, -1, []);
        }
    }
    PlaylistImportDialog {
        id: playlistImportDialog
        importModel: root.trackImportController.playlistImport ?? null
        // Refused (edits waiting, the stick changed): the dialog and its
        // answers stay, the refusal said over it.
        onImportWithPlaylists: {
            if (root.trackImportController.importWithPlaylists()) {
                root.playlistLookOffer = [];
                playlistImportDialog.close();
            }
        }
        onTracksOnly: root.importTracksOnly()
        onRejected: {
            root.playlistLookOffer = [];
            root.trackImportController.cancelPlaylistLook();
        }
    }
    // The dropped files go into a playlist still to be named.
    function importIntoNewPlaylist(files) {
        importPlaylistDialog.files = files;
        importPlaylistDialog.open();
    }
    // A dragged track let go on the "New Playlist..." row or the empty
    // part of the list: a new playlist with that track in it. The name
    // is asked the same way as the row's click asks, and the create and
    // the add go through the same staged path, written at Save with the
    // usual backup first (#343).
    property var pendingNewPlaylistTrack: null
    // The name the create dialog was last given, "" while none waits for
    // its create to be confirmed: the track above goes into that playlist
    // only then (the controller's createStaged).
    property string pendingNewPlaylistName: ""
    function trackDroppedOnNewPlaylistRow() {
        if (scanController.busy) {
            // Under the busy overlay the name dialog cannot be answered.
            playlistEditMessage.show(qsTr("The stick is still being read. Wait for it to finish, "
                                          + "then drop the track again."), true, qsTr("No new playlist"));
            return;
        }
        root.pendingNewPlaylistTrack = trackDrag.asMap();
        createPlaylistDialog.open();
    }
    FileDialog {
        id: importFileDialog
        objectName: "importFileDialog"
        property string playlist: ""
        property var titles: []
        title: qsTr("Import tracks")
        fileMode: FileDialog.OpenFiles
        nameFilters: [qsTr("Audio files (%1)").arg(root.trackImportController.fileDialogFilter()), qsTr("All files (*)")]
        onAccepted: root.importFiles(selectedFiles, importFileDialog.playlist, false, -1, importFileDialog.titles)
    }
    FolderDialog {
        id: importFolderDialog
        objectName: "importFolderDialog"
        property string playlist: ""
        property var titles: []
        title: qsTr("Import a folder of tracks")
        onAccepted: root.importFiles([selectedFolder], importFolderDialog.playlist, false, -1, importFolderDialog.titles)
    }
    SeabassDialog {
        id: importPlaylistDialog
        objectName: "importPlaylistDialog"
        property var files: []
        severity: SeabassDialog.Question
        title: qsTr("Import into a new playlist")
        headline: qsTr("The tracks go into a new playlist, made in every library on this stick.")
        detailText: qsTr("Nothing is copied until you Save.")
        standardButtons: Dialog.Ok | Dialog.Cancel
        onAboutToShow: importPlaylistNameField.text = root.trackImportController.suggestedPlaylistName(files)
        onOpened: Qt.callLater(() => {
            importPlaylistDialog.markFooterDefault(importPlaylistDialog.standardButton(Dialog.Ok));
            // Not over a name already being typed (#237).
            if (!importPlaylistDialog.bodyFocusPicked()) {
                importPlaylistNameField.forceActiveFocus();
                importPlaylistNameField.selectAll();
            }
        })
        Component.onCompleted: standardButton(Dialog.Ok).enabled = Qt.binding(
            () => importPlaylistNameField.text.trim().length > 0)
        TextField {
            id: importPlaylistNameField
            objectName: "importPlaylistNameField"
            Layout.fillWidth: true
            placeholderText: qsTr("Playlist name")
            onAccepted: {
                if (text.trim().length > 0) {
                    importPlaylistDialog.accept();
                }
            }
        }
        onAccepted: root.importFiles(importPlaylistDialog.files, importPlaylistNameField.text.trim(), true, -1)
    }
    // What an import came to: what waits for Save, and every file left
    // out with its reason.
    SeabassDialog {
        id: importResultDialog
        objectName: "importResultDialog"
        property var outcome: ({})
        // Closed however it was (OK, a button, Escape): the import queue
        // goes on. Held until then, so its next result takes no choice of
        // this one's away.
        onClosed: root.trackImportController.resultClosed()
        readonly property int staged: outcome.staged ?? 0
        readonly property var notImported: outcome.notImported ?? []
        readonly property int possibleDuplicates: outcome.possibleDuplicates ?? 0
        readonly property string playlist: outcome.playlist ?? ""
        // Left out because they are on the stick and where they were asked
        // to be: nothing went wrong with those, there was nothing to do.
        readonly property int onStick: notImported.filter(left => left.onStick === true).length
        readonly property bool allOnStick: notImported.length > 0 && onStick === notImported.length
        severity: staged + (outcome.addedToPlaylist ?? 0) > 0 || allOnStick ? SeabassDialog.Info : SeabassDialog.Warning
        title: qsTr("Import tracks")
        readonly property int added: outcome.addedToPlaylist ?? 0
        headline: staged === 0 && added > 0
            ? (added === 1 ? qsTr("1 track of the stick ready to go into \"%1\".").arg(playlist)
                          : qsTr("%n tracks of the stick ready to go into \"%1\".", "", added).arg(playlist))
            : staged === 0 && allOnStick
                ? (onStick === 1 ? qsTr("Nothing to import: 1 file on the stick already.")
                                 : qsTr("Nothing to import: %n files on the stick already.", "", onStick))
            : staged === 0 && onStick > 0
                ? (onStick === 1 ? qsTr("1 file on the stick already.")
                                 : qsTr("%n files on the stick already.", "", onStick)) + " "
                    + (notImported.length - onStick === 1 ? qsTr("1 other file not imported.")
                                                           : qsTr("%n other files not imported.", "", notImported.length - onStick))
            : staged === 0 ? qsTr("None of these files can be imported.")
            : playlist.length === 0
                ? (staged === 1 ? qsTr("1 track ready to import.") : qsTr("%n tracks ready to import.", "", staged))
            : (outcome.playlistIsNew
                ? (staged === 1 ? qsTr("1 track ready to import into the new playlist \"%1\".").arg(playlist)
                                : qsTr("%n tracks ready to import into the new playlist \"%1\".", "", staged).arg(playlist))
                : (staged === 1 ? qsTr("1 track ready to import into \"%1\".").arg(playlist)
                                : qsTr("%n tracks ready to import into \"%1\".", "", staged).arg(playlist)))
        // Import now: the tracks copied ahead are saved without a Save to
        // press. Seen once while this is open, so a save that has ended
        // is not told as one still to come.
        readonly property bool aheadAtWork: root.trackImportController.copyingAhead === true
                                            || root.trackImportController.aheadAwaitingAnswer === true
                                            || root.trackImportController.aheadSaving === true
        property bool aheadSeen: false
        onAheadAtWorkChanged: if (aheadAtWork && visible) aheadSeen = true
        readonly property bool aheadSaved: aheadSeen && !aheadAtWork
                                           && (root.trackImportController.stagedCount ?? 0) === 0
        // Of the staged, those that are on the stick already (#494).
        readonly property int inPlace: outcome.inPlace ?? 0
        detailText: (staged > 0
                ? (inPlace === staged
                    ? (staged === 1
                        ? qsTr("Its file is on the stick already and stays where it is: nothing is copied. Save lists it in "
                               + "every library on the stick.")
                        : qsTr("Their files are on the stick already and stay where they are: nothing is copied. Save lists "
                               + "them in every library on the stick."))
                // Waiting on the stick for the answer; while they are still
                // written out (the result opens before that ends) they are
                // told as being copied.
                : (aheadAtWork && root.trackImportController.aheadAwaitingAnswer === true
                   && root.trackImportController.aheadFlushing !== true
                    ? qsTr("They are copied ahead to the stick (%1 MB). Saved once you answer about the "
                           + "possible duplicates.")
                    : aheadAtWork
                    ? qsTr("They are being copied to the stick (%1 MB) and saved to every library on it, "
                           + "with no Save to press.")
                    : aheadSaved
                        ? qsTr("They are copied to the stick (%1 MB) and listed in every library on it.")
                        : qsTr("Save copies them to the stick (%1 MB) and lists them in every library on it."))
                        .arg(Math.ceil(outcome.megabytes ?? 0))
                        + (inPlace === 0 ? ""
                            : " " + (inPlace === 1 ? qsTr("1 of them is on the stick already and is not copied.")
                                                   : qsTr("%n of them are on the stick already and are not copied.", "", inPlace)))) + " "
                    + ((outcome.analysed ?? 0) === 0 ? qsTr("They have no beat grid or waveform yet.")
                        : (outcome.withGrid ?? 0) === staged
                            ? qsTr("Seabass analysed them with its own analysis, which is experimental: each has a beat grid and waveforms.")
                            : qsTr("Seabass analysed %1 of them with its own analysis, which is experimental: %2 with a beat grid.")
                                .arg(outcome.analysed).arg(outcome.withGrid ?? 0))
                : "")
            + ((outcome.followedGrids ?? []).length > 0
                ? "\n\n" + qsTr("The tempo of %n of them moves, so their grid follows it.", "",
                                 outcome.followedGrids.length) : "")
            + (staged > 0 && added > 0
                ? "\n\n" + qsTr("%n more are on the stick already and go into the playlist too.", "", added) : "")
            + ((outcome.note ?? "").length > 0 ? (staged + added > 0 ? "\n\n" : "") + outcome.note : "")
            // The folder's playlists (#461) that Save makes or adds to.
            + (importResultDialog.playlistsWritten.length > 0 && staged + added > 0
                ? "\n\n" + (importResultDialog.playlistsWritten.length === 1
                    ? qsTr("They go into the playlist \"%1\".").arg(importResultDialog.playlistsWritten[0])
                    : qsTr("They go into %n playlists: %1.", "", importResultDialog.playlistsWritten.length)
                        .arg(importResultDialog.playlistsWritten.join(", ")))
                : "")
            // Import now: the copy holds the stick until this is answered.
            + (possibleDuplicates > 0 && root.trackImportController.aheadAwaitingAnswer === true
                ? "\n\n" + ((root.trackImportController.aheadTotal ?? 0) === 1
                    ? qsTr("The track copied ahead is on the stick and waits for this answer: it is saved when "
                           + "you close this, with the possible duplicates if you import them too. Until then, "
                           + "other tasks cannot write to the stick.")
                    : qsTr("The %n tracks copied ahead are on the stick and wait for this answer: they are "
                           + "saved when you close this, with the possible duplicates if you import them too. "
                           + "Until then, other tasks cannot write to the stick.", "",
                           root.trackImportController.aheadTotal ?? 0))
                : "")
        // The files left out: their number, and which ones on request.
        property bool showNotImported: false
        // The folder's playlists (#461): those Save writes, the entries
        // that do not go in, and the playlists not made, each with why.
        readonly property var playlistsWritten: outcome.playlistsWritten ?? []
        readonly property var entriesLeftOut: outcome.entriesLeftOut ?? []
        readonly property var playlistsNotMade: outcome.playlistsNotMade ?? []
        // A folder joined to this import, its playlists not looked for.
        property string leftAside: ""
        property bool showEntriesLeftOut: false
        onAboutToShow: {
            aheadSeen = aheadAtWork;
            showEntriesLeftOut = false;
            showNotImported = false;
            showDamaged = false;
            showUnanalysed = false;
        }
        RowLayout {
            visible: importResultDialog.notImported.length > 0
            Layout.fillWidth: true
            spacing: Theme.rowSpacing
            SelectableText {
                objectName: "importNotImportedHeading"
                Layout.fillWidth: true
                wrapMode: TextEdit.WordWrap
                text: importResultDialog.notImported.length === 1 ? qsTr("1 file left out.")
                    : qsTr("%n files left out.", "", importResultDialog.notImported.length)
            }
            Button {
                objectName: "importNotImportedToggle"
                flat: true
                text: importResultDialog.showNotImported ? qsTr("Hide them") : qsTr("Show them")
                onClicked: importResultDialog.showNotImported = !importResultDialog.showNotImported
            }
        }
        // Imported what fits: the rest said up front, with sizes, and
        // where room is made.
        RowLayout {
            readonly property var noRoom: importResultDialog.outcome.noRoom ?? ({})
            visible: (noRoom.left ?? 0) > 0
            Layout.fillWidth: true
            spacing: Theme.rowSpacing
            SelectableText {
                objectName: "importNoRoomText"
                Layout.fillWidth: true
                wrapMode: TextEdit.WordWrap
                text: {
                    const noRoom = parent.noRoom;
                    const left = noRoom.left ?? 0;
                    const need = Theme.humanBytes(noRoom.needBytes ?? 0);
                    const free = Theme.humanBytes(noRoom.roomLeftBytes ?? 0);
                    return (left === 1
                            ? qsTr("1 track did not fit on the stick. It needs %1, and the stick has %2 left.")
                            : qsTr("%n tracks did not fit on the stick. They need %1, and the stick has %2 left.",
                                   "", left))
                        .arg(need).arg(free);
                }
            }
            Button {
                objectName: "importFreeUpSpaceButton"
                visible: root.rekordboxPath.length > 0 || root.enginePath.length > 0
                text: qsTr("Free up space")
                onClicked: {
                    importResultDialog.close();
                    root.freeUpSpaceRequested();
                }
            }
        }
        ScrollView {
            objectName: "importNotImportedScroll"
            visible: importResultDialog.notImported.length > 0 && importResultDialog.showNotImported
            Layout.fillWidth: true
            Layout.preferredHeight: Math.min(notImportedList.contentHeight, 200)
            clip: true
            ListView {
                id: notImportedList
                objectName: "importNotImportedList"
                model: importResultDialog.notImported
                delegate: Label {
                    textFormat: Text.PlainText
                    required property var modelData
                    width: ListView.view.width
                    wrapMode: Text.WordWrap
                    color: Theme.textMuted
                    text: modelData.name + ": " + modelData.why
                }
            }
        }
        Label {
            textFormat: Text.PlainText
            objectName: "importPlaylistsLeftAside"
            visible: importResultDialog.leftAside.length > 0
            Layout.fillWidth: true
            wrapMode: Text.WordWrap
            text: importResultDialog.leftAside
        }
        Label {
            textFormat: Text.PlainText
            objectName: "importPlaylistsNotMade"
            visible: importResultDialog.playlistsNotMade.length > 0
            Layout.fillWidth: true
            wrapMode: Text.WordWrap
            text: importResultDialog.playlistsNotMade
                .map(notMade => qsTr("\"%1\" is not made: %2").arg(notMade.playlist)
                    .arg(/[.!?]$/.test(notMade.why) ? notMade.why : notMade.why + ".")).join("\n")
        }
        RowLayout {
            visible: importResultDialog.entriesLeftOut.length > 0
            Layout.fillWidth: true
            spacing: Theme.rowSpacing
            SelectableText {
                objectName: "importEntriesLeftOutHeading"
                Layout.fillWidth: true
                wrapMode: TextEdit.WordWrap
                text: importResultDialog.entriesLeftOut.length === 1
                    ? qsTr("1 entry of the playlists does not go in.")
                    : qsTr("%n entries of the playlists do not go in.", "", importResultDialog.entriesLeftOut.length)
            }
            Button {
                objectName: "importEntriesLeftOutToggle"
                flat: true
                text: importResultDialog.showEntriesLeftOut ? qsTr("Hide them") : qsTr("Show them")
                onClicked: importResultDialog.showEntriesLeftOut = !importResultDialog.showEntriesLeftOut
            }
        }
        ScrollView {
            objectName: "importEntriesLeftOutScroll"
            visible: importResultDialog.entriesLeftOut.length > 0 && importResultDialog.showEntriesLeftOut
            Layout.fillWidth: true
            Layout.preferredHeight: Math.min(entriesLeftOutList.contentHeight, 200)
            clip: true
            ListView {
                id: entriesLeftOutList
                objectName: "importEntriesLeftOutList"
                model: importResultDialog.entriesLeftOut
                delegate: Label {
                    textFormat: Text.PlainText
                    required property var modelData
                    width: ListView.view.width
                    wrapMode: Text.WordWrap
                    color: Theme.textMuted
                    text: qsTr("%1 in \"%2\": %3").arg(modelData.name).arg(modelData.playlist).arg(modelData.why)
                }
            }
        }
        // The tracks analysed from the readable part of damaged audio:
        // their count in one note beside a toggle, each named with where
        // on request, as the list above.
        readonly property var damagedTracks: outcome.damagedTracks ?? []
        property bool showDamaged: false
        RowLayout {
            visible: importResultDialog.damagedTracks.length > 0
            Layout.fillWidth: true
            spacing: Theme.rowSpacing
            SelectableText {
                objectName: "importDamagedHeading"
                Layout.fillWidth: true
                wrapMode: TextEdit.WordWrap
                text: importResultDialog.outcome.damagedNote ?? ""
            }
            Button {
                objectName: "importDamagedToggle"
                flat: true
                text: importResultDialog.showDamaged ? qsTr("Hide them") : qsTr("Show them")
                onClicked: importResultDialog.showDamaged = !importResultDialog.showDamaged
            }
        }
        ScrollView {
            objectName: "importDamagedScroll"
            visible: importResultDialog.damagedTracks.length > 0 && importResultDialog.showDamaged
            Layout.fillWidth: true
            Layout.preferredHeight: Math.min(importDamagedList.contentHeight, 200)
            clip: true
            ListView {
                id: importDamagedList
                objectName: "importDamagedList"
                model: importResultDialog.damagedTracks
                delegate: Label {
                    textFormat: Text.PlainText
                    required property var modelData
                    width: ListView.view.width
                    wrapMode: Text.WordWrap
                    color: Theme.textMuted
                    text: modelData.name + ": " + modelData.why
                }
            }
        }
        // The tracks that go onto the stick without a beat grid: their
        // count beside a toggle, each named with why on request, as the
        // lists above, and where analysing again cannot help, why not.
        // Analyse again in the footer is for those it may help.
        readonly property var unanalysedTracks: outcome.unanalysedTracks ?? []
        readonly property bool againMayHelp: unanalysedTracks.some(track => track.againMayHelp === true)
        property bool showUnanalysed: false
        Label {
            textFormat: Text.PlainText
            objectName: "importUnanalysedNote"
            visible: (importResultDialog.outcome.unanalysedNote ?? "").length > 0
            Layout.fillWidth: true
            wrapMode: Text.WordWrap
            text: importResultDialog.outcome.unanalysedNote ?? ""
        }
        RowLayout {
            visible: importResultDialog.unanalysedTracks.length > 0
            Layout.fillWidth: true
            spacing: Theme.rowSpacing
            SelectableText {
                objectName: "importUnanalysedHeading"
                Layout.fillWidth: true
                wrapMode: TextEdit.WordWrap
                text: importResultDialog.unanalysedTracks.length === 1
                    ? qsTr("1 track goes onto the stick without a beat grid.")
                    : qsTr("%n tracks go onto the stick without a beat grid.", "",
                           importResultDialog.unanalysedTracks.length)
            }
            Button {
                objectName: "importUnanalysedToggle"
                flat: true
                text: importResultDialog.showUnanalysed ? qsTr("Hide them") : qsTr("Show them")
                onClicked: importResultDialog.showUnanalysed = !importResultDialog.showUnanalysed
            }
        }
        ScrollView {
            objectName: "importUnanalysedScroll"
            visible: importResultDialog.unanalysedTracks.length > 0 && importResultDialog.showUnanalysed
            Layout.fillWidth: true
            Layout.preferredHeight: Math.min(importUnanalysedList.contentHeight, 200)
            clip: true
            ListView {
                id: importUnanalysedList
                objectName: "importUnanalysedList"
                model: importResultDialog.unanalysedTracks
                delegate: Label {
                    textFormat: Text.PlainText
                    required property var modelData
                    width: ListView.view.width
                    wrapMode: Text.WordWrap
                    color: Theme.textMuted
                    text: modelData.name + ": " + modelData.why
                          + ((modelData.againCannotHelp ?? "").length > 0 ? "; " + modelData.againCannotHelp : "")
                }
            }
        }
        footer: DialogButtonBox {
            Button {
                objectName: "importAnalyseAgainButton"
                // For the tracks without a beat grid that it may help, before
                // the save. Not offered once Experimental is switched off: it
                // would be refused.
                visible: importResultDialog.againMayHelp && root.trackImportEnabled
                text: qsTr("Analyse again")
                DialogButtonBox.buttonRole: DialogButtonBox.ActionRole
                onClicked: {
                    // Asked before the dialog closes: closed first, the
                    // tracks copied ahead would be saved as the batch is
                    // now, while the new analysis prepares it again.
                    root.trackImportController.analyseUnanalysedAgain();
                    importResultDialog.close();
                }
            }
            Button {
                objectName: "importDuplicatesButton"
                // Not offered once Experimental is switched off: the
                // import it starts would be refused.
                visible: importResultDialog.possibleDuplicates > 0 && root.trackImportEnabled
                text: qsTr("Import possible duplicates too")
                DialogButtonBox.buttonRole: DialogButtonBox.ActionRole
                onClicked: {
                    // Taken in before the dialog closes: closed first, the
                    // tracks copied ahead would be saved without them.
                    root.trackImportController.importPossibleDuplicates();
                    importResultDialog.close();
                }
            }
            Button {
                objectName: "importTakeBackButton"
                visible: importResultDialog.staged + importResultDialog.added > 0
                text: qsTr("Discard import")
                DialogButtonBox.buttonRole: DialogButtonBox.DestructiveRole
                onClicked: {
                    root.trackImportController.dropStaged();
                    importResultDialog.close();
                }
            }
            Button {
                objectName: "importResultOkButton"
                text: qsTr("OK")
                highlighted: true
                DialogButtonBox.buttonRole: DialogButtonBox.AcceptRole
            }
        }
    }

    // What Analyse again came to: how many tracks wait for Save with a new
    // analysis, and how many were left as they are (counted, and named with
    // their reasons on request, as the import's dialog names its files).
    // Cue points that will move are said in counts, apart: those that
    // follow the new grid on their own (every move of their track under
    // the threshold) and those that wait for the person's choice, so a
    // change to the DJ's cue points is never made unsaid.
    SeabassDialog {
        id: reanalysisResultDialog
        objectName: "reanalysisResultDialog"
        property var outcome: ({})
        readonly property int analysed: outcome.analysed ?? 0
        readonly property int leftAlone: outcome.leftAlone ?? 0
        // What Take back asks by: a key, never shown.
        readonly property string playlist: outcome.playlist ?? ""
        // What the headline calls it: the playlist, or "All tracks" for the
        // whole library.
        readonly property string playlistName: (outcome.playlistName ?? "").length > 0
            ? outcome.playlistName : qsTr("All tracks")
        // One track's run, from its row's menu: its file's name; "" for a
        // playlist's or the whole library's.
        readonly property string track: outcome.track ?? ""
        readonly property int cuesToMove: outcome.cuesToMove ?? 0
        readonly property int autoCueTracks: outcome.autoCueTracks ?? 0
        readonly property int autoCues: outcome.autoCues ?? 0
        readonly property int askedCueTracks: outcome.askedCueTracks ?? 0
        readonly property int askedCues: outcome.askedCues ?? 0
        readonly property int thresholdMs: outcome.cueFollowThresholdMs ?? 0
        readonly property int gridChangedTooMuch: outcome.gridChangedTooMuch ?? 0
        // Tracks analysed again whose rekordbox rows name no analysis file (an import whose decode gave
        // nothing put them on the stick so): Engine's row takes the analysis, and theirs stay as they are.
        readonly property int pioneerWithoutFiles: (outcome.pioneerWithoutFiles ?? []).length
        severity: analysed > 0 ? SeabassDialog.Info : SeabassDialog.Warning
        title: qsTr("Analyse again")
        headline: analysed > 0
            ? (analysed === 1 ? qsTr("1 track analysed again.") : qsTr("%n tracks analysed again.", "", analysed))
            : track.length > 0 ? qsTr("\"%1\" could not be analysed again.").arg(track)
            : qsTr("No track of \"%1\" could be analysed again.").arg(playlistName)
        // The count of tracks left as they are goes beside their list where
        // the reasons came along, as the import's dialog has it.
        readonly property bool leftAloneCounted: leftAlone > 0 && leftAloneTracks.length === 0
        detailText: (leftAloneCounted
                ? (leftAlone === 1 ? qsTr("1 track left as it is.") : qsTr("%n tracks left as they are.", "", leftAlone))
                : "")
            + (analysed > 0 ? (leftAloneCounted ? " " : "") + qsTr("Nothing is written until you save.") : "")
            + (autoCues > 0
                ? "\n\n" + (autoCues === 1
                    ? qsTr("1 cue point or loop will follow the new grid on its own when you save, "
                           + "as it moves by less than %1 ms (tracks: %2).").arg(thresholdMs).arg(autoCueTracks)
                    : qsTr("%n cue points or loops will follow the new grid on their own when you save, "
                           + "as they move by less than %1 ms (tracks: %2).", "", autoCues)
                        .arg(thresholdMs).arg(autoCueTracks))
                : "")
            + (askedCues > 0
                ? "\n\n" + (thresholdMs > 0
                    ? (askedCueTracks === 1
                        ? qsTr("On 1 track cue points or loops would move by %1 ms or more. They stay where they "
                               + "are unless you choose to move them (cue points: %2).").arg(thresholdMs).arg(askedCues)
                        : qsTr("On %n tracks cue points or loops would move by %1 ms or more. They stay where they "
                               + "are unless you choose to move them (cue points: %2).", "", askedCueTracks)
                            .arg(thresholdMs).arg(askedCues))
                    : (askedCueTracks === 1
                        ? qsTr("On 1 track cue points or loops sat on a beat of the old grid, which the new one has "
                               + "elsewhere. They stay where they are unless you choose to move them (cue points: %1).")
                            .arg(askedCues)
                        : qsTr("On %n tracks cue points or loops sat on a beat of the old grid, which the new one has "
                               + "elsewhere. They stay where they are unless you choose to move them (cue points: %1).",
                               "", askedCueTracks).arg(askedCues)))
                : "")
            + (pioneerWithoutFiles > 0
                ? "\n\n" + (pioneerWithoutFiles === 1
                    ? qsTr("1 track has no analysis files in the Pioneer libraries (rekordbox and Device Library "
                           + "Plus). Analyse again cannot make them: import the track again to give it files.")
                    : qsTr("%n tracks have no analysis files in the Pioneer libraries (rekordbox and Device "
                           + "Library Plus). Analyse again cannot make them: import the tracks again to give them "
                           + "files.", "", pioneerWithoutFiles))
                : "")
            + (gridChangedTooMuch > 0
                ? "\n\n" + (gridChangedTooMuch === 1
                    ? qsTr("On 1 track the grid changed too much to carry cue points; it stays where it is.")
                    : qsTr("On %n tracks the grid changed too much to carry cue points; they stay where they are.",
                           "", gridChangedTooMuch))
                : "")
        // The tracks left as they are, with why, on request.
        readonly property var leftAloneTracks: outcome.leftAloneTracks ?? []
        property bool showLeftAlone: false
        onAboutToShow: {
            showLeftAlone = false;
            showDamaged = false;
        }
        RowLayout {
            visible: reanalysisResultDialog.leftAloneTracks.length > 0
            Layout.fillWidth: true
            spacing: Theme.rowSpacing
            SelectableText {
                objectName: "reanalysisLeftAloneHeading"
                Layout.fillWidth: true
                wrapMode: TextEdit.WordWrap
                text: reanalysisResultDialog.leftAloneTracks.length === 1 ? qsTr("1 track left as it is.")
                    : qsTr("%n tracks left as they are.", "", reanalysisResultDialog.leftAloneTracks.length)
            }
            Button {
                objectName: "reanalysisLeftAloneToggle"
                flat: true
                text: reanalysisResultDialog.showLeftAlone ? qsTr("Hide them") : qsTr("Show them")
                onClicked: reanalysisResultDialog.showLeftAlone = !reanalysisResultDialog.showLeftAlone
            }
        }
        ScrollView {
            objectName: "reanalysisLeftAloneScroll"
            visible: reanalysisResultDialog.leftAloneTracks.length > 0 && reanalysisResultDialog.showLeftAlone
            Layout.fillWidth: true
            Layout.preferredHeight: Math.min(reanalysisLeftAloneList.contentHeight, 200)
            clip: true
            ListView {
                id: reanalysisLeftAloneList
                objectName: "reanalysisLeftAloneList"
                model: reanalysisResultDialog.leftAloneTracks
                delegate: Label {
                    textFormat: Text.PlainText
                    required property var modelData
                    width: ListView.view.width
                    wrapMode: Text.WordWrap
                    color: Theme.textMuted
                    text: modelData.name + ": " + modelData.why
                }
            }
        }
        // Of those, the ones that only an analysis file that cannot be read
        // keeps out: offered, and asked about first (#362).
        readonly property int unreadableTracks: outcome.unreadableTracks ?? 0
        RowLayout {
            visible: reanalysisResultDialog.unreadableTracks > 0
            Layout.fillWidth: true
            spacing: Theme.rowSpacing
            SelectableText {
                objectName: "reanalysisUnreadableHeading"
                Layout.fillWidth: true
                wrapMode: TextEdit.WordWrap
                text: reanalysisResultDialog.unreadableTracks === 1
                    ? qsTr("1 of them has an analysis file that cannot be read. Seabass can make a new one.")
                    : qsTr("%n of them have an analysis file that cannot be read. Seabass can make new ones.", "",
                           reanalysisResultDialog.unreadableTracks)
            }
            Button {
                objectName: "reanalysisReplaceUnreadableButton"
                text: qsTr("Repair...")
                onClicked: {
                    replaceUnreadableDialog.tracks = reanalysisResultDialog.unreadableTracks;
                    reanalysisResultDialog.close();
                    replaceUnreadableDialog.open();
                }
            }
        }
        // The tracks analysed from the readable part of damaged audio:
        // their count in one note beside a toggle, each named with where
        // on request, as the list above.
        readonly property var damagedTracks: outcome.damagedTracks ?? []
        property bool showDamaged: false
        RowLayout {
            visible: reanalysisResultDialog.damagedTracks.length > 0
            Layout.fillWidth: true
            spacing: Theme.rowSpacing
            SelectableText {
                objectName: "reanalysisDamagedHeading"
                Layout.fillWidth: true
                wrapMode: TextEdit.WordWrap
                text: reanalysisResultDialog.outcome.damagedNote ?? ""
            }
            Button {
                objectName: "reanalysisDamagedToggle"
                flat: true
                text: reanalysisResultDialog.showDamaged ? qsTr("Hide them") : qsTr("Show them")
                onClicked: reanalysisResultDialog.showDamaged = !reanalysisResultDialog.showDamaged
            }
        }
        ScrollView {
            objectName: "reanalysisDamagedScroll"
            visible: reanalysisResultDialog.damagedTracks.length > 0 && reanalysisResultDialog.showDamaged
            Layout.fillWidth: true
            Layout.preferredHeight: Math.min(reanalysisDamagedList.contentHeight, 200)
            clip: true
            ListView {
                id: reanalysisDamagedList
                objectName: "reanalysisDamagedList"
                model: reanalysisResultDialog.damagedTracks
                delegate: Label {
                    textFormat: Text.PlainText
                    required property var modelData
                    width: ListView.view.width
                    wrapMode: Text.WordWrap
                    color: Theme.textMuted
                    text: modelData.name + ": " + modelData.why
                }
            }
        }
        footer: DialogButtonBox {
            Button {
                objectName: "reanalysisReviewCuesButton"
                visible: reanalysisResultDialog.cuesToMove > 0
                text: qsTr("Review the cue points...")
                DialogButtonBox.buttonRole: DialogButtonBox.ActionRole
                onClicked: {
                    reanalysisResultDialog.close();
                    cueReviewDialog.open();
                }
            }
            Button {
                objectName: "reanalysisTakeBackButton"
                visible: reanalysisResultDialog.analysed > 0
                text: qsTr("Discard new analysis")
                DialogButtonBox.buttonRole: DialogButtonBox.DestructiveRole
                onClicked: {
                    root.trackImportController.dropReanalysis(reanalysisResultDialog.playlist);
                    reanalysisResultDialog.close();
                }
            }
            Button {
                objectName: "reanalysisResultOkButton"
                text: qsTr("OK")
                highlighted: true
                DialogButtonBox.buttonRole: DialogButtonBox.AcceptRole
            }
        }
    }

    // Asked before an import when not every track fits on the stick
    // (#359): nothing is staged or copied until the answer. Import nothing
    // is the default, and what Escape and Free up space do. Free space is
    // counted after the room Seabass keeps for saving the libraries.
    SeabassDialog {
        id: importNoRoomDialog
        objectName: "importNoRoomDialog"
        property var noRoom: ({})
        // Import what fits pressed: answered as that once closed; closed
        // any other way, nothing is imported.
        property bool whatFits: false
        readonly property int fit: noRoom.fit ?? 0
        readonly property int tooMany: noRoom.left ?? 0
        // Tracks of the stick that importing what fits adds to the
        // playlist: with none that fit, all it does.
        readonly property int onStick: noRoom.onStick ?? 0
        readonly property bool anythingFits: noRoom.anythingFits === true
        readonly property string need: Theme.humanBytes(noRoom.needBytes ?? 0)
        readonly property string free: Theme.humanBytes(noRoom.roomLeftBytes ?? 0)
        readonly property string stickName: root.stickLabel.length > 0 ? root.stickLabel : qsTr("the stick")
        readonly property bool canFreeUp: root.rekordboxPath.length > 0 || root.enginePath.length > 0
        severity: SeabassDialog.Warning
        title: qsTr("Import tracks")
        headline: fit > 0 || onStick > 0 ? qsTr("Not everything fits on %1.").arg(stickName)
            : tooMany === 1 ? qsTr("The track does not fit on %1.").arg(stickName)
            : qsTr("None of the tracks fit on %1.").arg(stickName)
        detailText: (fit > 0
                ? qsTr("%1 of %2 tracks fit.").arg(fit).arg(fit + tooMany) + " "
                    + (tooMany === 1
                        ? qsTr("The other one needs %1, and the stick has %2 left after the ones that fit.")
                        : qsTr("The other %n need %1, and the stick has %2 left after the ones that fit.", "", tooMany))
                        .arg(need).arg(free)
                : onStick > 0
                ? (tooMany === 1 ? qsTr("1 track does not fit. It needs %1, and the stick has %2 free.")
                              : qsTr("%n tracks do not fit. They need %1, and the stick has %2 free.", "", tooMany))
                    .arg(need).arg(free)
                : (tooMany === 1 ? qsTr("It needs %1, and the stick has %2 free.")
                              : qsTr("The %n tracks need %1, and the stick has %2 free.", "", tooMany))
                    .arg(need).arg(free))
            + (onStick === 1 ? " " + qsTr("1 track is on the stick already.")
               : onStick > 1 ? " " + qsTr("%n tracks are on the stick already.", "", onStick) : "")
            + " " + qsTr("Seabass also keeps %1 free on it for saving the libraries.")
                .arg(Theme.humanBytes(noRoom.reserveBytes ?? 0))
            + "\n\n" + (!anythingFits ? ""
                : fit > 0 && onStick > 0
                ? qsTr("Import what fits imports the tracks that fit, adds the ones on the stick already to the "
                       + "playlist, and leaves the others out.") + " "
                : fit > 0
                ? qsTr("Import what fits imports the tracks that fit and leaves the others out.") + " "
                : qsTr("Import what fits adds the tracks on the stick already to the playlist and imports "
                       + "nothing else.") + " ")
            + qsTr("Import nothing leaves everything as it was.")
            + (canFreeUp ? " " + qsTr("Free up space shows what can go from the stick to make room.") : "")
        onAboutToShow: whatFits = false
        onAccepted: whatFits = anythingFits
        onClosed: {
            if (whatFits) {
                whatFits = false;
                root.trackImportController.importWhatFits();
            } else {
                root.trackImportController.importNothing();
            }
        }
        footer: DialogButtonBox {
            Button {
                objectName: "importNoRoomFreeUpButton"
                visible: importNoRoomDialog.canFreeUp
                text: qsTr("Free up space")
                DialogButtonBox.buttonRole: DialogButtonBox.ActionRole
                onClicked: {
                    importNoRoomDialog.close();
                    root.freeUpSpaceRequested();
                }
            }
            Button {
                objectName: "importNoRoomWhatFitsButton"
                visible: importNoRoomDialog.anythingFits
                text: qsTr("Import what fits")
                DialogButtonBox.buttonRole: DialogButtonBox.AcceptRole
            }
            Button {
                objectName: "importNoRoomNothingButton"
                text: qsTr("Import nothing")
                highlighted: true
                DialogButtonBox.buttonRole: DialogButtonBox.RejectRole
            }
        }
    }

    ReplaceUnreadableDialog {
        id: replaceUnreadableDialog
        objectName: "replaceUnreadableDialog"
        onAccepted: root.trackImportController.replaceUnreadableAnalyses()
    }

    RestoreOriginalAnalysisDialog {
        controller: root.originalAnalysisController
    }

    // Analyse again's cue review: each track whose cues sat on the old
    // grid, each such cue where it is and where the new grid would take
    // it, and a switch per track. Nothing moves for a track whose switch
    // is off. The tracks whose every move is under the threshold come
    // last, in a section of their own by the size of their moves; their
    // switches started on, and say what each will do now. A threshold set
    // here applies only when "Apply to all" is pressed, so turning the
    // spin box moves nothing, and it leaves alone a switch the person set:
    // the line under the buttons says how many kept such a choice. Move
    // all and Move none are the person's choice for every track. While a
    // save writes, nothing here can be changed.
    SeabassDialog {
        id: cueReviewDialog
        objectName: "cueReviewDialog"
        readonly property var tracks: root.trackImportController.cueReview ?? []
        readonly property var tooDifferent: root.trackImportController.cueReviewTooDifferent ?? []
        readonly property int thresholdMs: root.trackImportController.cueFollowThresholdMs ?? 0
        // Under the threshold is what the controller compares: the
        // largest move, not rounded.
        function onTheirOwn(track) {
            return (track.largestMoveMs ?? 0) < cueReviewDialog.thresholdMs;
        }
        readonly property var askedTracks: tracks.filter(track => !onTheirOwn(track))
        readonly property var ownTracks: tracks.filter(track => onTheirOwn(track))
        // Closed until asked for: each of its cues has a picture, and a
        // long playlist can have many tracks in it.
        property bool ownTracksOpen: false
        // How many tracks the last Apply to all left as the person set
        // them, against the threshold; 0 once anything else is chosen.
        property int keptByHand: 0
        readonly property bool locked: root.trackImportController.saveWriting ?? false
        onAboutToShow: {
            ownTracksOpen = false;
            keptByHand = 0;
            thresholdSpin.value = thresholdMs;
        }
        severity: SeabassDialog.Question
        title: qsTr("Cue points on the old grid")
        headline: qsTr("Move cue points onto the new grid?")
        detailText: qsTr("These cue points and loops sat on a beat of the old grid. Switched on for a track, its cue "
                         + "points move to the same beat of the new grid when you save. Nothing moves for a track whose "
                         + "switch is off.")
        width: Math.min(root.width - 2 * Theme.pageMargin, Theme.scaled(900))
        SelectableText {
            objectName: "cueReviewLegend"
            Layout.fillWidth: true
            wrapMode: TextEdit.WordWrap
            color: Theme.textMuted
            text: qsTr("In each picture: dashed grey lines are the old grid, solid lines the new grid. The open marker "
                       + "labelled old is where the cue is now, the filled marker labelled new where it would go. "
                       + "A loop's ends are marked the same way, labelled old end and new end.")
        }
        RowLayout {
            Layout.fillWidth: true
            spacing: Theme.rowSpacing
            Label {
                textFormat: Text.PlainText
                objectName: "cueReviewThresholdLabel"
                Layout.fillWidth: true
                wrapMode: Text.WordWrap
                text: qsTr("Move cue points on their own when they move by less than")
            }
            SpinBox {
                id: thresholdSpin
                objectName: "cueReviewThresholdSpin"
                editable: true
                from: 0
                to: 100
                stepSize: 1
                value: cueReviewDialog.thresholdMs
                textFromValue: (value, locale) => qsTr("%1 ms").arg(value)
                valueFromText: (text, locale) => {
                    const ms = parseInt(text, 10);
                    return isNaN(ms) ? thresholdSpin.value : ms;
                }
            }
            Button {
                objectName: "cueReviewApplyThreshold"
                text: qsTr("Apply to all")
                enabled: !cueReviewDialog.locked
                onClicked: {
                    const kept = root.trackImportController.applyCueThreshold(thresholdSpin.value);
                    cueReviewDialog.keptByHand = kept > 0 ? kept : 0;
                }
            }
            Button {
                objectName: "cueReviewAllOn"
                text: qsTr("Move all")
                enabled: !cueReviewDialog.locked
                onClicked: {
                    cueReviewDialog.keptByHand = 0;
                    root.trackImportController.setMoveCuesForAll(true);
                }
            }
            Button {
                objectName: "cueReviewAllOff"
                text: qsTr("Move none")
                enabled: !cueReviewDialog.locked
                onClicked: {
                    cueReviewDialog.keptByHand = 0;
                    root.trackImportController.setMoveCuesForAll(false);
                }
            }
        }
        SelectableText {
            objectName: "cueReviewKeptByHand"
            visible: cueReviewDialog.keptByHand > 0
            Layout.fillWidth: true
            wrapMode: TextEdit.WordWrap
            color: Theme.textMuted
            text: cueReviewDialog.keptByHand === 1 ? qsTr("1 track kept the choice you made by hand.")
                : qsTr("%n tracks kept the choice you made by hand.", "", cueReviewDialog.keptByHand)
        }
        // One track of the review: its cover, its title, by how much its
        // cues move, its switch, and each cue with both times and a
        // picture.
        Component {
            id: cueReviewTrackDelegate
            ColumnLayout {
                id: reviewTrack
                required property var modelData
                // The id and the cover in the library this page browses
                // (the ids of the libraries are not one space), and the
                // other library's cover as the fallback, as Browse's rows
                // have it.
                readonly property string libraryId: (modelData.sourceIds ?? {})[root.format] ?? ""
                readonly property string libraryCover: (modelData.artworkPaths ?? {})[root.format] ?? ""
                readonly property string otherCover: {
                    const covers = modelData.artworkPaths ?? {};
                    for (const library in covers) {
                        if (library !== root.format && covers[library] !== "") {
                            return covers[library];
                        }
                    }
                    return "";
                }
                Layout.fillWidth: true
                spacing: Theme.tightSpacing
                RowLayout {
                    Layout.fillWidth: true
                    spacing: Theme.rowSpacing
                    // The track's cover, the one Browse shows for the same
                    // track, through the same provider, with the play key
                    // on hover as every other track row has (#304).
                    PlayableCover {
                        objectName: "cueReviewCover"
                        Layout.preferredWidth: Theme.iconSizeNormal
                        Layout.preferredHeight: Theme.iconSizeNormal
                        source: reviewTrack.libraryCover !== "" ? reviewTrack.libraryCover : reviewTrack.otherCover
                        fallbackSource: reviewTrack.libraryCover !== "" ? reviewTrack.otherCover : ""
                        playbackController: root.playbackController
                        // A track the browsed library does not list has no id:
                        // it plays as a file, and with no format it is never
                        // the current track (the rows would all share "").
                        playSource: reviewTrack.libraryId === "" ? ({format: "", libraryPath: "", sourceId: ""})
                            : ({format: root.format, libraryPath: root.currentPath(), sourceId: reviewTrack.libraryId})
                        playFilePath: reviewTrack.modelData.filePath ?? ""
                        trackFilePath: reviewTrack.modelData.filePath ?? ""
                        unavailableText: qsTr("No audio file for this track on the stick")
                        onPlayRequested: {
                            if (reviewTrack.libraryId === "") {
                                root.playbackController.loadFile(root.format, root.currentPath(),
                                    reviewTrack.modelData.filePath ?? "", reviewTrack.modelData.title ?? "",
                                    reviewTrack.modelData.artist ?? "");
                                return;
                            }
                            root.playbackController.load(root.format, root.currentPath(),
                                reviewTrack.libraryId, reviewTrack.modelData.filePath ?? "",
                                reviewTrack.modelData.title ?? "", reviewTrack.modelData.artist ?? "",
                                reviewTrack.libraryCover !== "" ? reviewTrack.libraryCover : reviewTrack.otherCover, []);
                        }
                    }
                    Label {
                        textFormat: Text.PlainText
                        objectName: "cueReviewTrackTitle"
                        Layout.fillWidth: true
                        elide: Text.ElideRight
                        font.bold: true
                        text: reviewTrack.modelData.title
                    }
                }
                Label {
                    textFormat: Text.PlainText
                    objectName: "cueReviewTrackShift"
                    Layout.fillWidth: true
                    wrapMode: Text.WordWrap
                    color: Theme.textMuted
                    readonly property real oldBpm: reviewTrack.modelData.oldBpm ?? 0
                    readonly property real newBpm: reviewTrack.modelData.newBpm ?? 0
                    // Whole ms, rounded down: a move under the threshold
                    // never reads as the threshold itself.
                    text: qsTr("The cue points move by up to %1 ms.")
                            .arg(Math.floor(reviewTrack.modelData.largestMoveMs ?? 0))
                        + (oldBpm > 0 && Math.abs(oldBpm - newBpm) >= 0.01
                            ? " " + qsTr("Tempo %1 BPM before, %2 BPM now.").arg(oldBpm.toFixed(2))
                                .arg(newBpm.toFixed(2)) : "")
                }
                Switch {
                    // A screen reader ticks it as a click does (see SeabassCheckBox).
                    Accessible.onToggleAction: click()
                    Accessible.onPressAction: click()
                    id: moveCuesSwitch
                    objectName: "moveCuesSwitch"
                    text: qsTr("Move these cue points onto the new grid")
                    // As the controller has it now, not as the list was
                    // made: a section made later (the closed one opened,
                    // the threshold applied) shows the choices since.
                    checked: root.trackImportController.movesCues(reviewTrack.modelData.id)
                    enabled: !cueReviewDialog.locked
                    onToggled: root.trackImportController.setMoveCues(reviewTrack.modelData.id, checked)
                    // Only this switch follows a choice: the list and its
                    // pictures stay as they are, and so does where it is
                    // scrolled to.
                    Connections {
                        target: root.trackImportController
                        ignoreUnknownSignals: true
                        function onMoveCuesChanged(changeId, move) {
                            if (changeId === reviewTrack.modelData.id) {
                                moveCuesSwitch.checked = move;
                            }
                        }
                    }
                }
                Repeater {
                    model: reviewTrack.modelData.rows
                    delegate: ColumnLayout {
                        id: reviewRow
                        required property var modelData
                        Layout.fillWidth: true
                        spacing: Theme.tightSpacing / 2
                        RowLayout {
                            Layout.fillWidth: true
                            spacing: Theme.tightSpacing
                            Rectangle {
                                visible: (reviewRow.modelData.color ?? "").length > 0
                                implicitWidth: Theme.scaled(10)
                                implicitHeight: Theme.scaled(10)
                                radius: Theme.scaled(2)
                                color: visible ? reviewRow.modelData.color : "transparent"
                            }
                            Label {
                                textFormat: Text.PlainText
                                objectName: "cueReviewRowLabel"
                                text: reviewRow.modelData.label
                                    + ((reviewRow.modelData.name ?? "").length > 0 ? ", " + reviewRow.modelData.name : "")
                            }
                            Label {
                                textFormat: Text.PlainText
                                objectName: "cueReviewRowTimes"
                                Layout.fillWidth: true
                                elide: Text.ElideRight
                                color: Theme.textMuted
                                readonly property int diff: reviewRow.modelData.diffMs
                                text: qsTr("%1 now, %2 on the new grid (%3 ms)").arg(reviewRow.modelData.oldText)
                                        .arg(reviewRow.modelData.newText).arg((diff > 0 ? "+" : "") + diff)
                                    + (reviewRow.modelData.isLoop
                                        ? ", " + qsTr("ends %1 now, %2 on the new grid").arg(reviewRow.modelData.oldEndText)
                                            .arg(reviewRow.modelData.newEndText) : "")
                            }
                        }
                        ReanalysisCueStrip {
                            objectName: "cueReviewStrip"
                            Layout.fillWidth: true
                            strip: reviewRow.modelData.strip
                        }
                    }
                }
                Label {
                    textFormat: Text.PlainText
                    objectName: "cueReviewOffBeat"
                    visible: (reviewTrack.modelData.offBeat ?? 0) > 0
                    Layout.fillWidth: true
                    wrapMode: Text.WordWrap
                    color: Theme.textMuted
                    text: (reviewTrack.modelData.offBeat ?? 0) === 1
                        ? qsTr("1 cue point not on a beat stays where it is.")
                        : qsTr("%n cue points not on a beat stay where they are.", "", reviewTrack.modelData.offBeat ?? 0)
                }
                // Cue points only Engine holds that cannot follow (#260).
                Label {
                    textFormat: Text.PlainText
                    objectName: "cueReviewEngineStays"
                    readonly property var stays: reviewTrack.modelData.engineStays ?? []
                    visible: stays.length > 0
                    Layout.fillWidth: true
                    wrapMode: Text.WordWrap
                    color: Theme.textMuted
                    text: qsTr("Only in Engine, and staying where they are: %1").arg(stays.join("; "))
                }
            }
        }
        ScrollView {
            id: cueReviewScroll
            objectName: "cueReviewScroll"
            Layout.fillWidth: true
            // What the window has left under the buttons above it, so the
            // dialog has no scroll bar of its own. Where that is too little
            // to read a track in, all of it, and the dialog scrolls instead.
            readonly property real roomLeft: cueReviewDialog.bodyRoom - cueReviewDialog.extraContentTop - y
            Layout.preferredHeight: roomLeft >= Theme.scaled(120) ? Math.min(cueReviewColumn.implicitHeight, roomLeft)
                                                                 : cueReviewColumn.implicitHeight
            clip: true
            contentWidth: availableWidth
            ColumnLayout {
                id: cueReviewColumn
                width: parent.width
                spacing: Theme.rowSpacing * 2
                // The tracks by the size of their moves, not by their
                // switches: each switch says what its track will do.
                Label {
                    textFormat: Text.PlainText
                    objectName: "cueReviewAskedHeading"
                    visible: cueReviewDialog.thresholdMs > 0 && cueReviewDialog.askedTracks.length > 0
                    Layout.fillWidth: true
                    wrapMode: Text.WordWrap
                    font.bold: true
                    text: cueReviewDialog.askedTracks.length === 1
                        ? qsTr("Moves of %1 ms or more: 1 track").arg(cueReviewDialog.thresholdMs)
                        : qsTr("Moves of %1 ms or more: %n tracks", "", cueReviewDialog.askedTracks.length)
                            .arg(cueReviewDialog.thresholdMs)
                }
                Repeater {
                    objectName: "cueReviewTracks"
                    model: cueReviewDialog.askedTracks
                    delegate: cueReviewTrackDelegate
                }
                ColumnLayout {
                    visible: cueReviewDialog.ownTracks.length > 0
                    Layout.fillWidth: true
                    spacing: Theme.rowSpacing * 2
                    AbstractButton {
                        id: ownTracksHeading
                        objectName: "cueReviewOwnHeading"
                        Layout.fillWidth: true
                        // Opened from the keyboard as any button is.
                        focusPolicy: Qt.StrongFocus
                        onClicked: cueReviewDialog.ownTracksOpen = !cueReviewDialog.ownTracksOpen
                        text: cueReviewDialog.ownTracks.length === 1
                            ? qsTr("Moves of less than %1 ms: 1 track").arg(cueReviewDialog.thresholdMs)
                            : qsTr("Moves of less than %1 ms: %n tracks", "", cueReviewDialog.ownTracks.length)
                                .arg(cueReviewDialog.thresholdMs)
                        Accessible.name: text
                        contentItem: RowLayout {
                            spacing: Theme.tightSpacing
                            SeabassIcon {
                                iconName: cueReviewDialog.ownTracksOpen ? "arrow-down" : "arrow-right"
                                size: Theme.iconSizeSmall * 0.5
                                color: Theme.textMuted
                            }
                            Label {
                                textFormat: Text.PlainText
                                Layout.fillWidth: true
                                wrapMode: Text.WordWrap
                                font.bold: true
                                text: ownTracksHeading.text
                            }
                        }
                    }
                    Repeater {
                        objectName: "cueReviewOwnTracks"
                        // Made only when opened.
                        model: cueReviewDialog.ownTracksOpen ? cueReviewDialog.ownTracks : []
                        delegate: cueReviewTrackDelegate
                    }
                }
                ColumnLayout {
                    visible: cueReviewDialog.tooDifferent.length > 0
                    Layout.fillWidth: true
                    spacing: Theme.tightSpacing
                    Label {
                        textFormat: Text.PlainText
                        objectName: "cueReviewTooDifferentHeading"
                        Layout.fillWidth: true
                        wrapMode: Text.WordWrap
                        text: qsTr("On these tracks the grid changed too much to carry cue points; they stay where they are.")
                    }
                    Label {
                        textFormat: Text.PlainText
                        objectName: "cueReviewTooDifferentList"
                        Layout.fillWidth: true
                        wrapMode: Text.WordWrap
                        color: Theme.textMuted
                        text: cueReviewDialog.tooDifferent.join("\n")
                    }
                }
            }
        }
        footer: DialogButtonBox {
            Button {
                objectName: "cueReviewDoneButton"
                text: qsTr("Done")
                highlighted: true
                DialogButtonBox.buttonRole: DialogButtonBox.AcceptRole
            }
        }
    }

    Menu {
        id: folderMenu
        objectName: "folderMenu"
        // No opening animation, as playlistMenu: Fluent's grows the menu from a third of its height and
        // can leave it there, the entries below the top clipped (Qt 6.8.3).
        enter: Transition {}
        property string path: ""
        property string folderName: ""
        property var playlists: []
        // The folder's titles from the top level, as the controller takes
        // a folder; set as the menu opens.
        property var titles: []
        // Staged to be created (not on the stick yet): the menu takes the
        // create back.
        property bool isNew: false
        // Holds playlists or folders: deleting it asks first.
        property bool hasContent: false
        readonly property string titlesPath: titles.join("/")
        // Staged to be renamed: the name the stick has, which Keep gives back.
        readonly property string oldName: root.playlistEditController.pendingRevision >= 0 && titles.length > 0
            && ("pendingRenames" in root.playlistEditController)
            ? root.oldPlaylistName(titlesPath) : ""
        readonly property bool staged: !isNew && titles.length > 0
            && root.playlistEditController.pendingRevision >= 0
            && ("isFolderDeleteStaged" in root.playlistEditController)
            && root.playlistEditController.isFolderDeleteStaged(titlesPath)
        MenuItem {
            objectName: "openFolderPopupItem"
            text: qsTr("Open playlist as popup")
            onTriggered: root.openFolderPopup(folderMenu.path, folderMenu.folderName, folderMenu.playlists)
        }
        // A new name for the folder in every library on the stick (#405);
        // nothing is written before Save, and Keep takes it back.
        MenuItem {
            objectName: "renameFolderItem"
            enabled: !root.copyingToStick && folderMenu.titles.length > 0 && !folderMenu.isNew && !folderMenu.staged
                && folderMenu.oldName.length === 0
            visible: "renameFolder" in root.playlistEditController
            height: visible ? implicitHeight : 0
            text: qsTr("Rename folder...")
            onTriggered: {
                renameFolderDialog.titles = folderMenu.titles;
                renameFolderDialog.open();
            }
        }
        MenuItem {
            objectName: "keepFolderNameItem"
            enabled: !root.copyingToStick
            visible: folderMenu.oldName.length > 0
            height: visible ? implicitHeight : 0
            text: qsTr("Keep the name \"%1\"").arg(folderMenu.oldName)
            onTriggered: root.playlistEditController.keepPlaylistName(folderMenu.titlesPath)
        }
        // An empty folder goes without a question, one holding playlists
        // or folders asks first (deleteFolderDialog); nothing is written
        // before Save, and this same item then takes it back.
        MenuItem {
            objectName: "deleteFolderItem"
            enabled: !root.copyingToStick && folderMenu.titles.length > 0
            visible: "deleteFolder" in root.playlistEditController
            height: visible ? implicitHeight : 0
            text: folderMenu.isNew ? qsTr("Don't create this folder")
                : folderMenu.staged ? qsTr("Keep this folder")
                : folderMenu.hasContent ? qsTr("Delete folder...")
                : qsTr("Delete folder")
            onTriggered: {
                const controller = root.playlistEditController;
                if (folderMenu.isNew) {
                    controller.dropNewFolder(folderMenu.titlesPath);
                } else if (folderMenu.staged) {
                    controller.keepFolder(folderMenu.titlesPath);
                } else {
                    controller.planFolderDelete(root.rekordboxPath, root.enginePath, folderMenu.titles);
                }
            }
        }
    }

    // What deleting a folder comes to, as the controller read it from
    // every library on the stick (folderDeletePlanned): the playlists and
    // folders that go with it. Tracks stay. OK stages it; nothing is
    // written before Save.
    SeabassDialog {
        id: deleteFolderDialog
        objectName: "deleteFolderDialog"
        property var titles: []
        // What the folder held as this dialog says it: the delete is
        // refused if that changed before OK.
        property var contents: []
        property string folderName: ""
        property int playlists: 0
        property int subfolders: 0
        severity: SeabassDialog.Warning
        title: qsTr("Delete folder")
        messageObjectName: "deleteFolderHeadline"
        detailObjectName: "deleteFolderDetail"
        headline: {
            const what = playlists === 0 ? ""
                : playlists === 1 ? qsTr("its playlist") : qsTr("its %1 playlists").arg(playlists);
            const folders = subfolders === 0 ? ""
                : subfolders === 1 ? qsTr("1 folder") : qsTr("%1 folders").arg(subfolders);
            const list = what.length > 0 && folders.length > 0 ? qsTr("%1 and %2").arg(what).arg(folders)
                : what.length > 0 ? what
                : subfolders === 1 ? qsTr("the folder inside it") : qsTr("the %1 folders inside it").arg(subfolders);
            return qsTr("Delete the folder \"%1\" and %2?").arg(folderName).arg(list);
        }
        detailText: qsTr("The tracks stay on the stick and are still listed under All tracks. Nothing changes until you Save.")
        standardButtons: Dialog.Ok | Dialog.Cancel
        onAccepted: root.playlistEditController.deleteFolder(root.rekordboxPath, root.enginePath,
                                                             deleteFolderDialog.titles, deleteFolderDialog.contents)
    }

    Menu {
        id: playlistMenu
        objectName: "playlistMenu"
        // No opening animation: the FluentWinUI3 Menu of Qt 6.8.3 grows its
        // height from a third to the full size, and with the export entries
        // taken in and out it stayed at the third: the entries below the
        // top were clipped and a click on them closed the menu with nothing
        // asked for (tst_ExportPlaylist under the fluent style).
        enter: Transition {}
        property string playlist: ""
        // The row the menu is for, by its place in the list's treeRows (-1:
        // none known): two rows may show one path.
        property int treeIndex: -1
        // Its titles: which of the two it is (#324).
        readonly property var titles: root.playlistTitles(playlist, treeIndex)
        // Its genre batch (#370 R4-S3): named by its name in the scan,
        // which a staged rename leaves as it is. Empty where another
        // playlist had the same name in the scan, renamed since or not:
        // Browse lists their tracks as one (R5-S3).
        readonly property string scannedName: playlist.length === 0 ? "" : scanController.playlistNameInScan(playlist)
        readonly property string genreBatch: playlist.length === 0
            || playlistSidebarList.treeRows.filter(r => !r.folder
                                                   && scanController.playlistNameInScan(r.path) === scannedName).length > 1
            ? "" : "playlist:" + scannedName
        readonly property bool staged: root.playlistEditController.pendingRevision >= 0
            && playlist.length > 0 && root.playlistEditController.isPlaylistStaged(playlist)
        // Staged to go with its tracks ("Delete playlist and its tracks").
        readonly property bool tracksStaged: staged && ("isTracksDeleteStaged" in root.playlistEditController)
            && root.playlistEditController.isTracksDeleteStaged(playlist)
        // One staged to be created: the menu takes the create back.
        readonly property bool isNew: root.playlistEditController.pendingRevision >= 0
            && playlist.length > 0 && root.playlistEditController.isNewPlaylistStaged(playlist)
        // Staged to be renamed: the name the stick has, which Keep gives back.
        readonly property string oldName: root.playlistEditController.pendingRevision >= 0 && playlist.length > 0
            && ("pendingRenames" in root.playlistEditController)
            ? root.oldPlaylistName(playlist) : ""
        // Tracks waiting to be imported into this playlist.
        readonly property int importing: root.trackImportController.pendingRevision >= 0 && playlist.length > 0
            ? root.trackImportController.trackCountChange(playlist) : 0
        // The sticks the playlist can be exported to, read as the menu
        // opens.
        property var exportTargets: []
        // With none: why, a line for each stick that is in.
        property string exportRefusals: ""
        onAboutToShow: {
            const sticks = root.exportSticks();
            playlistMenu.exportRefusals = sticks.filter(other => other.refusal.length > 0)
                .map(other => other.refusal).join("\n");
            playlistMenu.exportTargets = sticks.filter(other => other.refusal.length === 0);
            playlistMenu.syncCompareMenu();
        }
        // Tracks of this playlist waiting for Save with a new analysis.
        readonly property int reanalysing: root.trackImportController.pendingRevision >= 0 && playlist.length > 0
            && ("reanalysisCount" in root.trackImportController)
            ? root.trackImportController.reanalysisCount(playlist, titles) : 0
        // Each of the items up to the separator is enabled only while it
        // is shown: the keys of a menu pass over a disabled item, not over
        // one that is merely hidden, and Return would trigger it.
        CopyingNote {
            // Not the items' visible: a closed menu's items are never visible.
            stillTakes: root.trackImportEnabled && !playlistMenu.isNew && !playlistMenu.staged
                ? qsTr("Import tracks and Import a folder still take files: they wait in the import panel and start after the copy.")
                : ""
        }
        MenuItem {
            id: openPopupItem
            objectName: "openPlaylistPopupItem"
            visible: playlistMenu.playlist.length > 0 && !playlistMenu.isNew && !playlistMenu.staged
            enabled: visible
            height: visible ? implicitHeight : 0
            text: qsTr("Open playlist as popup")
            onTriggered: root.openPlaylistPopup(playlistMenu.playlist)
        }
        // "Compare to..." (#396): the stick's other playlists as its tree,
        // each folder a submenu of its own; one picked opens Compare
        // Playlists with this playlist as A and that one as B. Built as
        // the menu opens (syncCompareMenu), and only for a playlist the
        // stick has with tracks in it, while it has another one.
        Menu {
            id: compareMenu
            objectName: "compareToMenu"
            title: qsTr("Compare to...")
            // No opening animation, as playlistMenu (Fluent's clips it).
            enter: Transition {}
        }
        // The playlists of this menu's tree as the stick has them (a
        // staged move or new folder is not on it yet): {name, path (as
        // shown), key (the stick's name for it), playlist, enabled,
        // children}. The
        // menu's own playlist is left out, and so is a folder with no
        // other playlist under it. One without tracks is shown greyed
        // out: Compare Playlists only lists playlists with tracks.
        function compareTree() {
            const list = playlistSidebarList;
            const rows = list.stickRows;
            const shown = playlistMenu.treeIndex >= 0 && playlistMenu.treeIndex < list.treeRows.length
                ? list.treeRows[playlistMenu.treeIndex] : undefined;
            // By its place on the stick: two rows may share a path (#324).
            const own = shown !== undefined && shown.path === playlistMenu.playlist && shown.stickIndex !== undefined
                ? shown.stickIndex : rows.findIndex(r => r.path === playlistMenu.playlist && r.playlist);
            playlistMenu.compareOwnKey = own >= 0 ? playlistMenu.stickNameOf(rows[own])
                                              : playlistMenu.stickNameOf({path: playlistMenu.playlist});
            const counts = scanController.playlistTrackCounts || {};
            const roots = [];
            const stack = [];
            for (let i = 0; i < rows.length; ++i) {
                const row = rows[i];
                const node = {name: row.name, path: row.path, key: playlistMenu.stickNameOf(row),
                              playlist: row.playlist === true && i !== own,
                              enabled: (counts[row.path] ?? 0) > 0, children: []};
                stack.length = Math.min(stack.length, row.depth);
                (stack.length > 0 ? stack[stack.length - 1].children : roots).push(node);
                stack.push(node);
            }
            const prune = nodes => nodes.filter(node => {
                node.children = prune(node.children);
                return node.playlist || node.children.length > 0;
            });
            return prune(roots);
        }
        // Its entries by where they stand in the tree, made once and then
        // only shown, hidden and moved, never taken out or destroyed (the
        // styles' menu lists keep the entries they have shown: see
        // addToMenu).
        property var compareEntries: new Map()
        // The stick's name for the playlist the menu is for (compareTree).
        property string compareOwnKey: ""
        // The name the stick has for a row of the tree: its key, the path
        // it was scanned under, which a staged rename of it or of a folder
        // above it leaves as it is while the path shown follows the new
        // names (ScanController's aliases go by the tree, #324). A list
        // without a tree keys a row by its shown name: then only the
        // playlist's own rename is known.
        function stickNameOf(row) {
            if (row.key !== undefined && row.key !== row.path) {
                return row.key;
            }
            const old = ("pendingRenames" in root.playlistEditController) ? root.oldPlaylistName(row.path) : "";
            return old.length > 0 ? old : row.path;
        }
        function syncCompareMenu() {
            const offered = playlistMenu.playlist.length > 0 && !playlistMenu.isNew && !playlistMenu.staged
                && ((scanController.playlistTrackCounts || {})[playlistMenu.playlist] ?? 0) > 0;
            const tree = offered ? playlistMenu.compareTree() : [];
            playlistMenu.syncCompareLevel(compareMenu, tree, "");
            const item = playlistMenu.wrapperOf(playlistMenu, compareMenu);
            const pickable = tree.some(node => playlistMenu.anyEnabled(node));
            playlistMenu.showEntry(item, pickable, pickable);
        }
        function anyEnabled(node) {
            return (node.playlist && node.enabled) || node.children.some(child => playlistMenu.anyEnabled(child));
        }
        // The item a menu shows for one of its submenus.
        function wrapperOf(menu, submenu) {
            for (let i = 0; i < menu.count; ++i) {
                if (menu.menuAt(i) === submenu) {
                    return menu.itemAt(i);
                }
            }
            return null;
        }
        // Shown and enabled, or hidden: a hidden entry is disabled too, so
        // the menu's keys pass over it. One shown is greyed out when
        // there is nothing to pick in it.
        function showEntry(item, shown, pickable) {
            item.visible = shown;
            item.enabled = shown && pickable;
            item.height = shown ? item.implicitHeight : 0;
        }
        function syncCompareLevel(menu, nodes, prefix) {
            const wanted = [];
            const seen = new Map();
            for (const node of nodes) {
                // A playlist that holds others (Engine's) is a submenu of
                // its own, itself the first entry in it.
                const folder = node.children.length > 0;
                const kind = (folder ? "f:" : "p:") + node.name;
                const twin = seen.get(kind) ?? 0;
                seen.set(kind, twin + 1);
                const key = prefix + "\u001f" + kind + "#" + twin;
                let entry = playlistMenu.compareEntries.get(key);
                if (entry === undefined) {
                    if (folder) {
                        entry = compareFolderComponent.createObject(compareEntryHome, {title: node.name});
                        menu.addMenu(entry);
                    } else {
                        entry = compareEntryComponent.createObject(compareEntryHome, {text: node.name});
                        menu.addItem(entry);
                    }
                    playlistMenu.compareEntries.set(key, entry);
                }
                let item = entry;
                let pickable = node.enabled;
                if (folder) {
                    const inside = node.playlist
                        ? [{name: node.name, path: node.path, key: node.key, playlist: true, enabled: node.enabled,
                            children: []}]
                            .concat(node.children)
                        : node.children;
                    playlistMenu.syncCompareLevel(entry, inside, key);
                    item = playlistMenu.wrapperOf(menu, entry);
                    pickable = inside.some(child => playlistMenu.anyEnabled(child));
                } else {
                    entry.playlist = node.path;
                    entry.stickName = node.key;
                }
                wanted.push({item: item, pickable: pickable});
            }
            for (let i = 0; i < wanted.length; ++i) {
                let at = -1;
                for (let j = 0; j < menu.count; ++j) {
                    if (menu.itemAt(j) === wanted[i].item) {
                        at = j;
                        break;
                    }
                }
                if (at !== i) {
                    menu.moveItem(at, i);
                }
                playlistMenu.showEntry(wanted[i].item, true, wanted[i].pickable);
            }
            for (let i = wanted.length; i < menu.count; ++i) {
                playlistMenu.showEntry(menu.itemAt(i), false, false);
            }
            // As wide as its longest name needs: a playlist is told from
            // another by its name, never cut off.
            menu.width = Math.min(root.width, wanted.reduce((widest, entry) => Math.max(widest,
                entry.item.implicitWidth + menu.leftPadding + menu.rightPadding), menu.implicitWidth));
        }
        MenuSeparator {
            objectName: "playlistPopupSeparator"
            visible: openPopupItem.visible
            height: visible ? implicitHeight : 0
        }
        MenuItem {
            id: importTracksItem
            objectName: "importTracksItem"
            visible: root.trackImportEnabled && !playlistMenu.isNew && !playlistMenu.staged
            // While a copy writes the offer waits its turn in the queue.
            enabled: visible
            height: visible ? implicitHeight : 0
            text: qsTr("Import tracks...")
            onTriggered: {
                importFileDialog.playlist = playlistMenu.playlist;
                importFileDialog.titles = root.playlistTitles(playlistMenu.playlist, playlistMenu.treeIndex);
                importFileDialog.open();
            }
        }
        MenuItem {
            id: importFolderItem
            objectName: "importFolderItem"
            visible: root.trackImportEnabled && !playlistMenu.isNew && !playlistMenu.staged
            // While a copy writes the offer waits its turn in the queue.
            enabled: visible
            height: visible ? implicitHeight : 0
            text: qsTr("Import a folder...")
            onTriggered: {
                importFolderDialog.playlist = playlistMenu.playlist;
                importFolderDialog.titles = root.playlistTitles(playlistMenu.playlist, playlistMenu.treeIndex);
                importFolderDialog.open();
            }
        }
        // Where the exports are offered: not for a new or staged playlist,
        // nor with track import off.
        readonly property bool exportOffered: root.trackImportEnabled && !playlistMenu.isNew && !playlistMenu.staged
        // With no stick to export to: greyed out, saying why. A disabled
        // item gets no hover of its own, so the handler sits on the slot
        // around it (as BackBreadcrumb's).
        Item {
            id: exportPlaylistSlot
            visible: playlistMenu.exportOffered && playlistMenu.exportTargets.length === 0
            implicitWidth: exportPlaylistItem.implicitWidth
            height: visible ? exportPlaylistItem.implicitHeight : 0
            MenuItem {
                id: exportPlaylistItem
                objectName: "exportPlaylistItem"
                anchors.fill: parent
                enabled: false
                text: qsTr("Export to another stick...")
                ToolTip.visible: exportPlaylistHover.hovered
                ToolTip.delay: 400
                ToolTip.text: playlistMenu.exportRefusals.length > 0 ? playlistMenu.exportRefusals
                    : qsTr("Plug in a second stick to use this feature")
            }
            HoverHandler {
                id: exportPlaylistHover
            }
        }
        // One entry per other stick, "Export to <stick>", straight to it.
        // Made in a hidden Item, as the Add To entries are (a Menu is no
        // Item: an entry made under it alone has no place in the scene),
        // taken out with takeItem and kept hidden, never destroyed.
        Item {
            id: exportEntryHome
            visible: false
        }
        Component {
            id: exportEntryComponent
            MenuItem {
                property var target: ({})
                objectName: "exportTo_" + target.key
                enabled: !root.copyingToStick
                text: qsTr("Export to %1").arg(target.name)
                onTriggered: root.exportPlaylistRequested(playlistMenu.playlist, target.label, target.rekordboxPath,
                                                          target.enginePath, target.name, target.libraryId)
            }
        }
        // By the stick's key, never its label: two sticks may share one.
        property var exportEntries: new Map()
        // The style's width, or what the widest of them needs: where a
        // stick is mounted is what tells it from another, never cut off.
        property real exportWidth: 0
        width: Math.min(root.width, Math.max(implicitWidth, exportWidth))
        property var exportParked: new Map()
        function indexOfEntry(item) {
            for (let i = 0; i < playlistMenu.count; ++i) {
                if (playlistMenu.itemAt(i) === item) {
                    return i;
                }
            }
            return -1;
        }
        function syncExportEntries() {
            const targets = playlistMenu.exportOffered ? playlistMenu.exportTargets : [];
            const wanted = new Set(targets.map(t => t.key));
            for (const [key, item] of Array.from(playlistMenu.exportEntries)) {
                if (wanted.has(key)) {
                    continue;
                }
                playlistMenu.takeItem(playlistMenu.indexOfEntry(item));
                item.visible = false;
                playlistMenu.exportParked.set(key, item);
                playlistMenu.exportEntries.delete(key);
            }
            const first = playlistMenu.indexOfEntry(exportPlaylistSlot) + 1;
            for (let i = 0; i < targets.length; ++i) {
                const target = targets[i];
                let item = playlistMenu.exportEntries.get(target.key);
                if (item === undefined) {
                    item = playlistMenu.exportParked.get(target.key);
                    if (item !== undefined) {
                        playlistMenu.exportParked.delete(target.key);
                        item.visible = true;
                        item.target = target;
                    } else {
                        item = exportEntryComponent.createObject(exportEntryHome, {target: target});
                    }
                    playlistMenu.exportEntries.set(target.key, item);
                    playlistMenu.insertItem(first + i, item);
                    continue;
                }
                item.target = target;
                const at = playlistMenu.indexOfEntry(item);
                if (at !== first + i) {
                    playlistMenu.moveItem(at, first + i);
                }
            }
            playlistMenu.exportWidth = targets.reduce((widest, target) => Math.max(widest,
                playlistMenu.exportEntries.get(target.key).implicitWidth + playlistMenu.leftPadding
                + playlistMenu.rightPadding), 0);
        }
        onExportTargetsChanged: playlistMenu.syncExportEntries()
        onExportOfferedChanged: playlistMenu.syncExportEntries()
        MenuItem {
            id: takeBackImportItem
            objectName: "takeBackImportItem"
            visible: playlistMenu.importing > 0
            enabled: visible && !root.copyingToStick
            height: visible ? implicitHeight : 0
            text: playlistMenu.importing === 1 ? qsTr("Don't import the 1 track")
                : qsTr("Don't import the %n tracks", "", playlistMenu.importing)
            onTriggered: root.trackImportController.dropStaged()
        }
        MenuItem {
            id: analyseAgainItem
            objectName: "playlistAnalyseAgainItem"
            visible: root.trackImportEnabled && !playlistMenu.isNew && !playlistMenu.staged
            height: visible ? implicitHeight : 0
            enabled: visible && root.trackImportController.busy !== true && !root.copyingToStick
            text: qsTr("Analyse again")
            onTriggered: root.trackImportController.analyseAgain(root.rekordboxPath, root.enginePath, playlistMenu.playlist,
                                                                  playlistMenu.titles)
        }
        MenuItem {
            id: takeBackReanalysisItem
            objectName: "takeBackReanalysisItem"
            visible: playlistMenu.reanalysing > 0
            enabled: visible && !root.copyingToStick
            height: visible ? implicitHeight : 0
            text: playlistMenu.reanalysing === 1 ? qsTr("Don't analyse the 1 track again")
                : qsTr("Don't analyse the %n tracks again", "", playlistMenu.reanalysing)
            onTriggered: root.trackImportController.dropReanalysis(playlistMenu.playlist, playlistMenu.titles)
        }
        // The way back from Analyse again: offered whenever something is
        // kept for the playlist's tracks, also with the feature switched off.
        RestoreOriginalAnalysisMenuItem {
            id: restoreAnalysisItem
            experimental: root.trackImportEnabled
            // Only with something kept, the switch on or off: it is the
            // way back from Analyse again. Decided when the menu opens.
            visible: kept > 0 && !playlistMenu.isNew && !playlistMenu.staged
            height: visible ? implicitHeight : 0
            controller: root.originalAnalysisController
            rekordboxPath: root.rekordboxPath
            enginePath: root.enginePath
            playlist: playlistMenu.playlist
            titles: playlistMenu.titles
        }
        // Under the items above whenever one of them is shown.
        MenuSeparator {
            objectName: "playlistImportSeparator"
            visible: importTracksItem.visible || importFolderItem.visible || exportPlaylistItem.visible
                || (playlistMenu.exportOffered && playlistMenu.exportTargets.length > 0)
                || takeBackImportItem.visible
                || analyseAgainItem.visible || takeBackReanalysisItem.visible || restoreAnalysisItem.visible
            height: visible ? implicitHeight : 0
        }
        // One genre for the playlist's tracks (#370), and the way back
        // from it while it waits for Save: one item for the whole batch.
        MenuItem {
            objectName: "setPlaylistGenreItem"
            visible: root.hasTrackEditing && ("genreBatchPlan" in root.trackEditController)
                && playlistMenu.playlist.length > 0 && !playlistMenu.isNew && !playlistMenu.staged
            enabled: visible && !root.copyingToStick
            height: visible ? implicitHeight : 0
            text: qsTr("Set genre...")
            onTriggered: root.openSetGenre(
                playlistMenu.genreBatch.length > 0 ? scanController.playlistTracks(playlistMenu.playlist) : [],
                playlistMenu.genreBatch,
                qsTr("in the playlist \u201C%1\u201D").arg(scanController.playlistOwnName(playlistMenu.playlist)), false,
                playlistMenu.genreBatch.length > 0 ? ""
                    : qsTr("Seabass can't tell this playlist from another one of the same name, so it does not set "
                           + "their genre. Give one of them another name in rekordbox and export the stick again."))
        }
        MenuItem {
            objectName: "takeBackPlaylistGenreItem"
            readonly property int count: root.hasTrackEditing && ("genreBatchCount" in root.trackEditController)
                && root.trackEditController.pendingRevision >= 0 && playlistMenu.playlist.length > 0
                && playlistMenu.genreBatch.length > 0
                ? root.trackEditController.genreBatchCount(playlistMenu.genreBatch) : 0
            visible: count > 0
            enabled: visible && !root.copyingToStick
            height: visible ? implicitHeight : 0
            text: count === 1 ? qsTr("Don't set the genre of the 1 track")
                : qsTr("Don't set the genre of the %n tracks", "", count)
            onTriggered: root.takeBackGenreBatch(playlistMenu.genreBatch)
        }
        MenuItem {
            objectName: "renamePlaylistItem"
            enabled: !root.copyingToStick
            text: qsTr("Rename playlist...")
            onTriggered: {
                renamePlaylistDialog.playlist = playlistMenu.playlist;
                renamePlaylistDialog.titles = root.playlistTitles(playlistMenu.playlist, playlistMenu.treeIndex);
                renamePlaylistDialog.open();
            }
        }
        MenuItem {
            objectName: "keepPlaylistNameItem"
            enabled: !root.copyingToStick
            visible: playlistMenu.oldName.length > 0
            height: visible ? implicitHeight : 0
            text: qsTr("Keep the name \"%1\"").arg(playlistMenu.oldName)
            onTriggered: root.playlistEditController.keepPlaylistName(playlistMenu.playlist)
        }
        // Delete asks nothing: it only marks the playlist, nothing is
        // written before Save, and this same item then takes it back
        // (with its tracks, when it was to take those along).
        MenuItem {
            objectName: "deletePlaylistItem"
            enabled: !root.copyingToStick
            text: playlistMenu.isNew ? qsTr("Don't create this playlist")
                : playlistMenu.staged ? (playlistMenu.tracksStaged ? qsTr("Keep this playlist and its tracks")
                                                                   : qsTr("Keep this playlist"))
                : qsTr("Delete playlist")
            onTriggered: {
                if (playlistMenu.isNew) {
                    root.playlistEditController.dropNewPlaylist(playlistMenu.playlist);
                } else if (playlistMenu.staged) {
                    root.playlistEditController.keepPlaylist(playlistMenu.playlist);
                } else {
                    root.playlistEditController.deletePlaylist(root.rekordboxPath, root.enginePath, playlistMenu.playlist,
                        root.playlistTitles(playlistMenu.playlist, playlistMenu.treeIndex));
                }
            }
        }
        // The playlist and the tracks only it holds. This one does ask:
        // files go, and what goes is read from every library on the stick
        // first (deleteWithTracksDialog).
        MenuItem {
            objectName: "deletePlaylistWithTracksItem"
            enabled: !root.copyingToStick
            visible: !playlistMenu.isNew && !playlistMenu.staged
                && ("planDeleteWithTracks" in root.playlistEditController)
            height: visible ? implicitHeight : 0
            text: qsTr("Delete playlist and its tracks...")
            onTriggered: root.playlistEditController.planDeleteWithTracks(root.rekordboxPath, root.enginePath,
                playlistMenu.playlist, root.playlistTitles(playlistMenu.playlist, playlistMenu.treeIndex))
        }
    }

    // What deleting a playlist with its tracks comes to, as the controller
    // read it from every library on the stick (deleteWithTracksPlanned):
    // the libraries the playlist goes from, the tracks that go with it,
    // and the ones another playlist keeps. OK stages it; nothing is
    // written before Save.
    SeabassDialog {
        id: deleteWithTracksDialog
        objectName: "deleteWithTracksDialog"
        property string playlist: ""
        // Its titles as asked with, so what is staged is what was asked.
        property var titles: []
        property var libraries: []
        // How many tracks go, and their files as asked with (#652).
        property int going: 0
        property var files: []
        property int staying: 0
        // Stay because the stick cannot tell which file is meant (#473).
        property int unsure: 0
        // Of those, the ones with two files there: none is missing.
        property int twoFiles: 0
        // And those whose file this Mac cannot open (#477).
        property int cannotOpen: 0
        property int withoutFile: 0
        property int megabytes: 0
        // Where it stays (a folder of its name, or an Engine playlist
        // holding others), in the controller's words, or "".
        property string leftAlone: ""
        // That Engine's playlists did not read, in the controller's words, or "".
        property string engineUnread: ""
        function names(list) {
            return list.length <= 1 ? list.join("") : list.slice(0, -1).join(", ") + " and " + list[list.length - 1];
        }
        severity: SeabassDialog.Warning
        title: qsTr("Delete playlist and its tracks")
        messageObjectName: "deleteWithTracksHeadline"
        detailObjectName: "deleteWithTracksDetail"
        headline: going === 0 ? qsTr("Delete \"%1\"? None of its tracks would go with it.").arg(playlist)
            : staying + unsure > 0 ? qsTr("Delete \"%1\" and %2 of its %3 tracks from this stick?").arg(playlist).arg(going)
                .arg(going + staying + unsure)
            : going === 1 ? qsTr("Delete \"%1\" and its track from this stick?").arg(playlist)
            : qsTr("Delete \"%1\" and its %2 tracks from this stick?").arg(playlist).arg(going)
        detailText: {
            const lines = [qsTr("The playlist is deleted from %1.").arg(names(libraries))];
            if (leftAlone.length > 0) {
                lines.push(leftAlone);
            }
            if (engineUnread.length > 0) {
                lines.push(engineUnread);
            }
            if (going > 0) {
                const size = megabytes > 0 ? qsTr(" (%1 MB)").arg(megabytes) : "";
                lines.push(going === 1
                    ? qsTr("Its track is taken out of every library on the stick, and the file%1 is listed for Free Up Space to delete.").arg(size)
                    : qsTr("%1 tracks are taken out of every library on the stick, and their files%2 are listed for Free Up Space to delete.")
                        .arg(going).arg(size));
            }
            if (staying > 0) {
                lines.push(staying === 1 ? qsTr("1 track stays on the stick: another playlist holds it.")
                                         : qsTr("%1 tracks stay on the stick: other playlists hold them.").arg(staying));
            }
            if (cannotOpen > 0) {
                lines.push(cannotOpen === 1
                    ? qsTr("1 track stays on the stick: this Mac cannot open its file, although its folder lists it. Library Health names it.")
                    : qsTr("%1 tracks stay on the stick: this Mac cannot open their files, although their folders list them. Library Health names them.")
                        .arg(cannotOpen));
            }
            const missing = unsure - twoFiles - cannotOpen;
            if (missing > 0) {
                lines.push(missing === 1
                    ? qsTr("1 track stays on the stick: there may be more than one file of its name, with other accents or capitals, and Seabass cannot tell which one each library means. To delete it too, copy a missing file back to its folder or settle it in Library Health, then check the stick again.")
                    : qsTr("%1 tracks stay on the stick: there may be more than one file of their names, with other accents or capitals, and Seabass cannot tell which one each library means. To delete them too, copy missing files back to their folder or settle them in Library Health, then check the stick again.")
                        .arg(missing));
            }
            if (withoutFile > 0) {
                lines.push(withoutFile === 1 ? qsTr("1 streaming track has no file here to delete.")
                                             : qsTr("%1 streaming tracks have no file here to delete.").arg(withoutFile));
            }
            lines.push(qsTr("Nothing changes until you Save."));
            // Last, and on lines of their own: the order of the steps matters.
            // A Mac cannot tell the two apart itself (paths::RenameTwinWhere).
            const where = Qt.platform.os === "osx" ? qsTr("on a Windows or Linux computer") : qsTr("on your computer");
            const steps = twoFiles === 0 ? ""
                : twoFiles === 1
                    ? qsTr("1 track stays: two files on the stick have almost the same name, and Seabass cannot tell which one it means.\n1. Rename or remove one of them %1.\n2. Check the stick again, settle what Library Health lists as missing, and Save.\n3. Then delete the track.").arg(where)
                    : qsTr("%1 tracks stay: for each, two files on the stick have almost the same name, and Seabass cannot tell which one it means.\n1. Rename or remove one of the two %2.\n2. Check the stick again, settle what Library Health lists as missing, and Save.\n3. Then delete the tracks.")
                        .arg(twoFiles).arg(where);
            return lines.join(" ") + (steps.length > 0 ? "\n" + steps : "");
        }
        standardButtons: Dialog.Ok | Dialog.Cancel
        // With the tracks agreed to: another one or more than that by the
        // time it is staged, and the controller refuses and says so.
        onAccepted: root.playlistEditController.deletePlaylistWithTracks(root.rekordboxPath, root.enginePath,
                                                                         deleteWithTracksDialog.playlist,
                                                                         deleteWithTracksDialog.going,
                                                                         deleteWithTracksDialog.titles,
                                                                         deleteWithTracksDialog.files)
    }

    // "..., and out of the playlists": five are named, the rest counted.
    function outOfPlaylistsText(playlists) {
        const namedAtMost = 5;
        const n = playlists.length;
        if (n === 0) {
            return "";
        }
        if (n === 1) {
            return qsTr(" and out of the playlist \"%1\"").arg(playlists[0]);
        }
        const names = playlists.slice(0, namedAtMost).join(", ");
        return n > namedAtMost ? qsTr(" and out of %1 playlists: %3 and %2 more").arg(n).arg(n - namedAtMost).arg(names)
                               : qsTr(" and out of %1 playlists: %2").arg(n).arg(names);
    }
    // What deleting one track comes to, as the controller read it from
    // every library on the stick (deleteTrackPlanned). Delete stages it.
    MessageDialog {
        id: deleteTrackDialog
        objectName: "deleteTrackDialog"
        property var plan: ({})
        readonly property string outOf: root.outOfPlaylistsText(plan.playlists ?? [])
        severity: SeabassDialog.Warning
        title: qsTr("Delete track from the stick")
        messageObjectName: "deleteTrackHeadline"
        detailObjectName: "deleteTrackDetail"
        headline: qsTr("Delete \"%1\" from this stick?").arg(plan.title ?? "")
        detailText: [
            qsTr("It is taken out of %1%2.").arg(deleteWithTracksDialog.names(plan.libraries ?? [])).arg(outOf),
            plan.engineUnread ?? "",
            ((plan.megabytes ?? 0) > 0 ? qsTr("Its file (%1 MB)").arg(plan.megabytes) : qsTr("Its file"))
                + ((plan.twin ?? false)
                    ? qsTr(" stays for now: another track has almost the same file name, and Free Up Space keeps both files while that track is on the stick.")
                    : qsTr(" stays until you run Free Up Space.")),
            qsTr("If rekordbox still has the track, its next export can bring it back."),
            qsTr("Nothing changes until you Save.")
        ].filter(text => text.length > 0).join(" ")
        acceptText: qsTr("Delete")
        destructive: true
        acceptObjectName: "deleteTrackButton"
        rejectObjectName: "deleteTrackCancelButton"
        onAccepted: {
            root.keyDelete = root.keyDeletePlanned === plan.filePath ? {filePath: plan.filePath, title: plan.title} : null;
            root.keyDeletePlanned = "";
            if (!root.playlistEditController.deleteTrack(root.rekordboxPath, root.enginePath, plan.filePath,
                                                         plan.title, plan.named ?? [])) {
                root.keyDelete = null;
            }
        }
        onRejected: root.keyDeletePlanned = ""
    }

    // The same for several (deleteTracksPlanned). Those that cannot go are
    // named before the answer, with why.
    MessageDialog {
        id: deleteTracksDialog
        objectName: "deleteTracksDialog"
        property var plan: ({})
        readonly property var going: plan.tracks ?? []
        readonly property var leftOut: [...Array.from((plan.asked ?? {}).leftOut ?? []), ...Array.from(plan.leftOut ?? [])]
        readonly property int total: going.length + leftOut.length
        readonly property bool one: going.length === 1
        readonly property string filesText: {
            const megabytes = plan.megabytes ?? 0;
            const unknown = plan.sizesUnknown ?? 0;
            const size = megabytes === 0 ? "" : unknown > 0 ? qsTr(" (at least %1 MB)").arg(megabytes)
                                                            : qsTr(" (%1 MB)").arg(megabytes);
            return (one ? qsTr("Its file%1 stays until you run Free Up Space.")
                        : qsTr("Their files%1 stay until you run Free Up Space.")).arg(size);
        }
        readonly property string twinsText: {
            const twins = plan.twins ?? 0;
            return twins === 0 ? ""
                : twins === 1 ? qsTr("Free Up Space keeps one of the files for now: another track has almost the same file name.")
                : qsTr("Free Up Space keeps %1 of the files for now: other tracks have almost the same file names.").arg(twins);
        }
        // Both of almost one name chosen: neither keeps the other's file.
        readonly property string twinsGoingText: {
            const going = plan.twinsGoing ?? 0;
            return going === 0 ? ""
                : going === 1 ? qsTr("One file has almost the same name as that of a track you chose to delete before: both files go with Free Up Space.")
                : going === 2 ? qsTr("Two of the files have almost the same name: both files go with Free Up Space.")
                : qsTr("%1 of the files have almost the same names as others of them: all these files go with Free Up Space.").arg(going);
        }
        readonly property string doublesText: {
            const doubles = plan.doubles ?? 0;
            return doubles === 0 ? "" : doubles === 1 ? qsTr("One more selected row is a file that is counted already.")
                : qsTr("%1 more selected rows are files that are counted already.").arg(doubles);
        }
        readonly property int namedAtMost: 10
        readonly property string leftOutText: {
            if (leftOut.length === 0) {
                return "";
            }
            const lines = leftOut.slice(0, namedAtMost).map(track => "\"" + track.title + "\": " + track.why);
            if (leftOut.length > namedAtMost) {
                lines.push(qsTr("and %1 more").arg(leftOut.length - namedAtMost));
            }
            return "\n\n" + qsTr("Not deleted:") + "\n" + lines.join("\n");
        }
        severity: SeabassDialog.Warning
        title: qsTr("Delete tracks from the stick")
        messageObjectName: "deleteTracksHeadline"
        detailObjectName: "deleteTracksDetail"
        headline: leftOut.length > 0 ? qsTr("Delete %1 of the %2 selected tracks from this stick?").arg(going.length).arg(total)
            : one ? qsTr("Delete \"%1\" from this stick?").arg(going[0].title)
            : qsTr("Delete %1 tracks from this stick?").arg(going.length)
        detailText: [
            (one ? qsTr("It is taken out of %1%2.") : qsTr("They are taken out of %1%2."))
                .arg(deleteWithTracksDialog.names(plan.libraries ?? [])).arg(root.outOfPlaylistsText(plan.playlists ?? [])),
            plan.engineUnread ?? "", filesText, twinsText, twinsGoingText, doublesText,
            one ? qsTr("If rekordbox still has the track, its next export can bring it back.")
                : qsTr("If rekordbox still has the tracks, its next export can bring them back."),
            one ? qsTr("Nothing changes until you Save.")
                : qsTr("Nothing changes until you Save. Then they are deleted in one go: Cancel keeps all of them or none, and "
                       + "Undo Last Save brings all of them back.")
        ].filter(text => text.length > 0).join(" ") + leftOutText
        acceptText: qsTr("Delete")
        destructive: true
        acceptObjectName: "deleteTracksButton"
        rejectObjectName: "deleteTracksCancelButton"
        onAccepted: {
            root.keyDelete = (plan.asked ?? {}).byKey === true
                ? {filePath: going[0].filePath, title: going[0].title, count: going.length} : null;
            if (!root.playlistEditController.deleteTracks(root.rekordboxPath, root.enginePath, going)) {
                root.keyDelete = null;
            }
        }
    }
    // Why the track cannot be deleted from the stick, in a few words, or "".
    // What else is staged and what the stick says is the controller's to tell.
    function whyNotDeleted(track) {
        return track.recording === true ? qsTr("a recording, not a track of the library")
            : (track.streamingSource ?? "").length > 0 || track.filePath.length === 0 ? qsTr("no file on the stick")
            : track.pendingImport === true ? qsTr("not imported yet")
            : track.awaitingRead === true ? qsTr("not read from the stick yet")
            : "";
    }
    // Several tracks to delete from the stick: asked by deleteTracksDialog
    // once the stick was read. `byKey`: said on the window's card once staged.
    function askToDelete(tracks, byKey) {
        const leftOut = tracks.filter(track => root.whyNotDeleted(track).length > 0)
            .map(track => ({title: track.title, why: root.whyNotDeleted(track)}));
        root.playlistEditController.planDeleteTracks(
            root.rekordboxPath, root.enginePath, root.asGiven(tracks.filter(track => root.whyNotDeleted(track).length === 0)),
            {leftOut: leftOut, byKey: byKey});
    }

    // Why none of the tracks can be taken out of the playlist shown.
    function nothingRemovableText(tracks) {
        const playlist = root.shownPlaylist;
        const one = tracks.length === 1;
        if (tracks.every(track => track.recording === true)) {
            return one ? qsTr("This is a recording, not a track of the library. Its menu has what can be done with it.")
                : qsTr("These are recordings, not tracks of the library. The menu of each has what can be done with it.");
        }
        const leaving = root.leavingTracks(tracks);
        if (leaving.length === 0) {
            return qsTr("Seabass cannot take these tracks out of \"%1\": they still wait to be imported or to be read "
                        + "from the stick again, or have no file on it. Open their menu to see what can be done with them.")
                .arg(playlist);
        }
        if (leaving.length < tracks.length) {
            return root.leftOutText(tracks, tracks) + " " + qsTr("Open their menu to see what can be done with them.");
        }
        const elsewhere = root.leavingElsewhere(leaving).length;
        if (elsewhere > 0) {
            return one ? qsTr("This track is taken out of \"%1\" when you Save, but only in other libraries of the stick, "
                              + "not in the one shown here. To take it out here too, choose \"Keep\" in its menu, then "
                              + "remove it.").arg(playlist)
                : qsTr("These tracks are taken out of \"%2\" when you Save, but %1 of them only in other libraries of the "
                       + "stick, not in the one shown here. To take them out here too, choose \"Keep\" in their menu, "
                       + "then remove them.").arg(elsewhere).arg(playlist);
        }
        return (one ? qsTr("This track is taken out of \"%1\" when you Save. To keep it, choose \"Keep\" in its menu.")
                    : qsTr("These tracks are taken out of \"%1\" when you Save. To keep them, choose \"Keep\" in their menu."))
            .arg(playlist);
    }
    // The Delete key on the selected tracks (#564). In a playlist it asks
    // whether they leave it or the stick, unless that was answered for good
    // (Preferences); a delete from the stick then still has its own question
    // above. With no playlist shown there is only that one. What cannot be
    // done is said, never the other thing done instead.
    // Ignored while such a question is open or the stick is read for it: the
    // next would take its place, and the answer meant for one get the other.
    function deleteSelected() {
        if (root.playlistEditController.preparesDeleteQuestion() || deleteTrackDialog.visible || deleteTracksDialog.visible
                || deleteKeyDialog.visible) {
            return;
        }
        const tracks = scanController.tracks.selectedTracks();
        if (tracks.length === 0) {
            return;
        }
        if (root.copyingToStick) {
            playlistEditMessage.show(root.copyRefusal, false, qsTr("Not now"));
            return;
        }
        if (root.shownPlaylist.length === 0) {
            root.deleteFromStickByKey(tracks);
            return;
        }
        const playlist = root.shownPlaylist;
        const removable = root.removableTracks(tracks);
        if (removable.length === 0) {
            playlistEditMessage.show(root.nothingRemovableText(tracks), false, qsTr("Nothing removed"));
            return;
        }
        const action = root.appSettingsController.deleteKeyAction ?? "ask";
        if (action === "remove") {
            root.keyRemoval = {playlist: playlist, tracks: removable,
                               leftOut: root.leftOutText(tracks, root.without(tracks, removable))};
            root.removeTracks(playlist, removable);
        } else if (action === "delete") {
            root.deleteFromStickByKey(tracks);
        } else {
            deleteKeyDialog.ask(playlist, tracks, removable);
        }
    }
    function deleteFromStickByKey(tracks) {
        const track = tracks[0];
        const edits = root.playlistEditController;
        if (tracks.length > 1) {
            const some = tracks.filter(track => root.whyNotDeleted(track).length === 0);
            const refusal = some.length === 0
                ? qsTr("None of these tracks can be deleted: they have no file on the stick, or are not read from it yet. "
                       + "Open their menu to see what can be done with them.")
                : some.every(track => edits.isTrackChosenForDelete(track.filePath))
                ? qsTr("These tracks are deleted from the stick when you Save. To keep them, choose \"Keep\" in their "
                       + "menu.")
                : "";
            if (refusal.length > 0) {
                playlistEditMessage.show(refusal, false, qsTr("Nothing deleted"));
            } else {
                root.askToDelete(tracks, true);
            }
            return;
        }
        const why = track.recording === true
            ? qsTr("This is a recording, not a track of the library. Its menu has what can be done with it.")
            : track.streamingSource.length > 0 || track.filePath.length === 0
            ? qsTr("This track has no file on the stick that could be deleted. A streaming track is taken off the "
                   + "stick in rekordbox or on the player.")
            : track.pendingImport === true || track.awaitingRead === true
            ? qsTr("This track is not read from the stick yet. If it still waits for Save, its menu can take it "
                   + "out of the import; otherwise try again once the stick has been read.")
            : edits.isTrackChosenForDelete(track.filePath)
            ? qsTr("This track is deleted from the stick when you Save. To keep it, choose \"Keep on Stick\" in its menu.")
            : edits.isTrackDeleteStaged(track.filePath)
            ? qsTr("This track is deleted with its playlist when you Save. To keep it, keep the playlist in the "
                   + "playlist's menu.")
            : "";
        if (why.length > 0) {
            playlistEditMessage.show(why, false, qsTr("Nothing deleted"));
            return;
        }
        root.keyDeletePlanned = track.filePath;
        if (!edits.planDeleteTrack(root.rekordboxPath, root.enginePath, track.filePath, track.title)) {
            root.keyDeletePlanned = "";
        }
    }
    // The file the key's question is about, and the track it was answered
    // for: said once it is staged, which is a look at the stick later.
    property string keyDeletePlanned: ""
    property var keyDelete: null
    function sayKeyDelete() {
        const track = root.keyDelete;
        if (track !== null && root.playlistEditController.isTrackChosenForDelete(track.filePath)) {
            root.keyDelete = null;
            // What the key did, staged and not saved: on the window's card
            // (#546), without a stick to name.
            WindowToast.say(root, (track.count ?? 1) > 1
                ? qsTr("%1 tracks are deleted from the stick when you Save. Until then \"Keep\" in their menu, or "
                       + "Discard, takes that back.").arg(track.count)
                : qsTr("\"%1\" is deleted from the stick when you Save. Until then \"Keep on Stick\" in its "
                       + "menu, or Discard, takes that back.").arg(track.title));
        }
    }
    // What the key's removal leaves out, said without a question before it:
    // once it is staged, a look at the stick later, and not if it is refused.
    property var keyRemoval: null
    function sayKeyRemoval() {
        const removal = root.keyRemoval;
        const edits = root.playlistEditController;
        // Out by a removal, or by its add taken back.
        if (removal !== null
            && removal.tracks.every(track => track.pendingAddition === true
                                    ? edits.isAdditionStaged(removal.playlist, track.filePath) !== true
                                    : edits.isRemovalStaged(removal.playlist, track.filePath) === true)) {
            root.keyRemoval = null;
            // What stays as it is did not happen: a warning on the
            // window's card (#546).
            if (removal.leftOut.length > 0) {
                WindowToast.say(root, removal.leftOut, {kind: "warning"});
            }
        }
    }
    MessageDialog {
        id: deleteKeyDialog
        objectName: "deleteKeyDialog"
        // The one it asks about, whatever is shown by the answer.
        property string playlist: ""
        property var tracks: []
        property var removable: []
        property string leftOut: ""
        // How many of them a delete from the stick is for, as far as is
        // known before the stick is looked at.
        property int deletable: 0
        readonly property bool one: tracks.length === 1
        function ask(playlist, tracks, removable) {
            deleteKeyDialog.playlist = playlist;
            deleteKeyDialog.leftOut = root.leftOutText(tracks, root.without(tracks, removable));
            deleteKeyDialog.tracks = tracks;
            deleteKeyDialog.removable = removable;
            deleteKeyDialog.deletable = tracks.filter(track => root.whyNotDeleted(track).length === 0
                && !root.playlistEditController.isTrackDeleteStaged(track.filePath)).length;
            deleteKeyDialog.dontAskChecked = false;
            deleteKeyDialog.open();
        }
        function remember(action) {
            if (deleteKeyDialog.dontAskChecked) {
                root.appSettingsController.deleteKeyAction = action;
            }
        }
        severity: SeabassDialog.Question
        title: qsTr("Remove or delete?")
        headline: one ? qsTr("Take this track out of \"%1\", or delete it from the stick?").arg(playlist)
            : removable.length === tracks.length
            ? (deletable === 0 ? qsTr("Take these %1 tracks out of \"%2\"?").arg(tracks.length).arg(playlist)
                : deletable === tracks.length
                ? qsTr("Take these %1 tracks out of \"%2\", or delete them from the stick?").arg(tracks.length).arg(playlist)
                : qsTr("Take these %1 tracks out of \"%3\", or delete %2 of them from the stick?")
                    .arg(tracks.length).arg(deletable).arg(playlist))
            : deletable > 0 && deletable < tracks.length
            ? qsTr("Take %1 of the %2 selected tracks out of \"%4\", or delete %3 of the %2 from the stick?")
                .arg(removable.length).arg(tracks.length).arg(deletable).arg(playlist)
            : (deletable === 0 ? qsTr("Take %1 of the %2 selected tracks out of \"%3\"?")
                : qsTr("Take %1 of the %2 selected tracks out of \"%3\", or delete all %2 from the stick?"))
                .arg(removable.length).arg(tracks.length).arg(playlist)
        detailText: (leftOut.length > 0 ? leftOut + " " : "")
            + (one ? qsTr("Out of the playlist, it stays on the stick.")
                   : qsTr("Out of the playlist, they stay on the stick."))
            + " " + qsTr("Nothing changes until you Save. The answer can be changed in Preferences.")
        acceptText: qsTr("Remove from playlist")
        alternateText: qsTr("Delete from stick...")
        // For one, why it cannot go is said.
        alternateEnabled: one || deletable > 0
        acceptObjectName: "deleteKeyRemoveButton"
        alternateObjectName: "deleteKeyFromStickButton"
        rejectObjectName: "deleteKeyCancelButton"
        dontAskVisible: true
        onAccepted: {
            deleteKeyDialog.remember("remove");
            root.removeTracks(deleteKeyDialog.playlist, deleteKeyDialog.removable);
        }
        onAlternateRequested: {
            deleteKeyDialog.remember("delete");
            root.deleteFromStickByKey(deleteKeyDialog.tracks);
        }
    }

    // The playlist dialogs wear SeabassDialog's frame, which is what
    // insets their buttons from the edge: a plain Dialog left them flush
    // against the frame's right and bottom border.
    //
    // A new name for a playlist (its last segment), given in every library
    // on the stick on Save.
    SeabassDialog {
        id: renamePlaylistDialog
        objectName: "renamePlaylistDialog"
        // Assigned, as SeabassDialog's selectFooterButton does; set here
        // because OK is still disabled when the name is empty, and that
        // helper passes over a disabled button.
        property string playlist: ""
        // Its titles from the top level, which say where its folders end
        // (a title may hold a "/").
        property var titles: []
        severity: SeabassDialog.Question
        title: qsTr("Rename playlist")
        headline: qsTr("It is renamed in every library on this stick.")
        detailText: qsTr("Nothing changes until you Save.")
        standardButtons: Dialog.Ok | Dialog.Cancel
        // The playlist's own title, from its node: the text after the
        // last "/" is wrong for a title that holds one (#328).
        onAboutToShow: renamePlaylistNameField.text = scanController.playlistOwnName(playlist)
        // Later than SeabassDialog's own onOpened, which hands focus to a
        // footer button: here the name is what is being asked for. OK is
        // marked as the default, because Return in the field is OK.
        onOpened: Qt.callLater(() => {
            renamePlaylistDialog.markFooterDefault(renamePlaylistDialog.standardButton(Dialog.Ok));
            // Not over a name already being typed (#237).
            if (!renamePlaylistDialog.bodyFocusPicked()) {
                renamePlaylistNameField.forceActiveFocus();
                renamePlaylistNameField.selectAll();
            }
        })
        Component.onCompleted: standardButton(Dialog.Ok).enabled = Qt.binding(
            () => renamePlaylistNameField.text.trim().length > 0)
        TextField {
            id: renamePlaylistNameField
            objectName: "renamePlaylistNameField"
            Layout.fillWidth: true
            placeholderText: qsTr("Playlist name")
            onAccepted: {
                if (text.trim().length > 0) {
                    renamePlaylistDialog.accept();
                }
            }
        }
        onAccepted: root.playlistEditController.renamePlaylist(root.rekordboxPath, root.enginePath,
                                                               renamePlaylistDialog.playlist, renamePlaylistNameField.text,
                                                               renamePlaylistDialog.titles)
    }

    // A new name for a folder (its last title), given in every library on
    // the stick on Save (#405): rekordbox's and OneLibrary's folder, and
    // Engine's playlist that holds the others.
    SeabassDialog {
        id: renameFolderDialog
        objectName: "renameFolderDialog"
        // Its titles from the top level; the last is its own name.
        property var titles: []
        severity: SeabassDialog.Question
        title: qsTr("Rename folder")
        headline: qsTr("It is renamed in every library on this stick, with everything in it.")
        detailText: qsTr("Nothing changes until you Save.")
        standardButtons: Dialog.Ok | Dialog.Cancel
        onAboutToShow: renameFolderNameField.text = titles.length > 0 ? titles[titles.length - 1] : ""
        onOpened: Qt.callLater(() => {
            renameFolderDialog.markFooterDefault(renameFolderDialog.standardButton(Dialog.Ok));
            if (!renameFolderDialog.bodyFocusPicked()) {
                renameFolderNameField.forceActiveFocus();
                renameFolderNameField.selectAll();
            }
        })
        Component.onCompleted: standardButton(Dialog.Ok).enabled = Qt.binding(
            () => renameFolderNameField.text.trim().length > 0)
        TextField {
            id: renameFolderNameField
            objectName: "renameFolderNameField"
            Layout.fillWidth: true
            placeholderText: qsTr("Folder name")
            onAccepted: {
                if (text.trim().length > 0) {
                    renameFolderDialog.accept();
                }
            }
        }
        onAccepted: root.playlistEditController.renameFolder(root.rekordboxPath, root.enginePath,
                                                             renameFolderDialog.titles, renameFolderNameField.text)
    }

    // The name the stick has for a playlist listed under a staged new one,
    // or "" when none is staged for it.
    function oldPlaylistName(shown) {
        const renames = root.playlistEditController.pendingRenames;
        for (const from in renames) {
            if (renames[from] === shown) {
                return from;
            }
        }
        return "";
    }

    // An add to a playlist some library on the stick has without the
    // track (rekordbox exported it, Engine has not been synced since): the
    // add would leave that library alone and its player show the playlist
    // short, so it waits for an answer. Nothing is staged meanwhile.
    SeabassDialog {
        id: missingLibrariesDialog
        objectName: "missingLibrariesDialog"
        property string playlist: ""
        property string filePath: ""
        property string trackTitle: ""
        property var missing: []
        property var added: []
        // The libraries with a folder of the playlist's name, which takes
        // no tracks: left out as well.
        property var folders: []
        // Several tracks at once (additionsNeedLibraries), one question for
        // them all; null for one track.
        property var batch: null
        // Of a move: where the tracks stay in the playlist they come from,
        // because the one they go to is not there.
        property string stays: ""
        // How many can go anywhere, and how many of those everywhere.
        readonly property int addable: batch === null ? 1 : batch.tracks - batch.nowhere
        readonly property int everywhere: batch === null ? 0 : batch.everywhere
        readonly property bool engineMissing: missing.indexOf(FormatLabels.label("engine")) >= 0
        readonly property bool pioneerMissing: missing.indexOf("rekordbox") >= 0 || missing.indexOf("OneLibrary") >= 0
        readonly property bool pioneerLeftOut: pioneerMissing || folders.indexOf("rekordbox") >= 0
            || folders.indexOf("OneLibrary") >= 0
        readonly property bool engineLeftOut: engineMissing || folders.indexOf(FormatLabels.label("engine")) >= 0
        severity: SeabassDialog.Warning
        title: qsTr("Not in every library")
        headline: missingLibrariesDialog.text
        messageObjectName: "missingLibrariesText"
        closePolicy: Popup.CloseOnEscape
        function names(list) {
            return list.length <= 1 ? list.join("") : list.slice(0, -1).join(", ") + " and " + list[list.length - 1];
        }
        readonly property string batchText: {
            if (batch === null) {
                return "";
            }
            const lines = [];
            const lacking = batch.lacking;
            if (lacking > 0 && batch.alike && added.length > 0) {
                lines.push((lacking === 1
                    ? qsTr("%1 of the %2 tracks is not in %3, so it would be added to \"%4\" in %5 only.")
                    : qsTr("%1 of the %2 tracks are not in %3, so they would be added to \"%4\" in %5 only."))
                        .arg(lacking).arg(batch.tracks).arg(names(missing)).arg(playlist).arg(names(added)));
            } else if (lacking > batch.nowhere) {
                lines.push(qsTr("%1 of the %2 tracks are not in every library (%3), so each would be added to \"%4\" "
                                + "only in the libraries that have it.")
                               .arg(lacking).arg(batch.tracks).arg(names(missing)).arg(playlist));
            }
            if (batch.nowhere > 0) {
                lines.push((batch.nowhere === 1
                    ? qsTr("%1 of the %2 tracks is in no library that has \"%3\", so it cannot be added.")
                    : qsTr("%1 of the %2 tracks are in no library that has \"%3\", so they cannot be added."))
                        .arg(batch.nowhere).arg(batch.tracks).arg(playlist));
            }
            if (folders.length > 0) {
                lines.push(lacking > 0
                    ? qsTr("In %1, \"%2\" is a folder, not a playlist, so none of the tracks is added there.")
                          .arg(names(folders)).arg(playlist)
                    : qsTr("In %1, \"%2\" is a folder, not a playlist, so the tracks would be added to the playlist "
                           + "\"%2\" in %3 only.")
                          .arg(names(folders)).arg(playlist).arg(names(added)));
            }
            return lines.join(" ");
        }
        readonly property string text: (batch === null ? trackText : batchText) + (stays.length > 0 ? " " + stays : "")
        readonly property string trackText: {
            const players = engineLeftOut && pioneerLeftOut ? qsTr("Denon and Pioneer players")
                : engineLeftOut ? qsTr("a Denon player") : qsTr("a Pioneer player");
            const lines = [];
            if (missing.length > 0) {
                lines.push(qsTr("\"%1\" is not in the %2 %3 on this stick, so it would be added to \"%4\" in %5 only, "
                                + "and %6 would not see it there.")
                               .arg(trackTitle).arg(names(missing)).arg(missing.length === 1 ? qsTr("library") : qsTr("libraries"))
                               .arg(playlist).arg(names(added)).arg(players));
            }
            if (folders.length > 0) {
                lines.push(missing.length > 0
                    ? qsTr("In %1, \"%2\" is a folder, not a playlist, so it is not added there either.")
                          .arg(names(folders)).arg(playlist)
                    : qsTr("In %1, \"%2\" is a folder, not a playlist, so \"%3\" would be added to the playlist "
                           + "\"%2\" in %4 only, and %5 would not see it there.")
                          .arg(names(folders)).arg(playlist).arg(trackTitle).arg(names(added)).arg(players));
            }
            if (engineMissing) {
                lines.push(qsTr("Run Sync after %1 Export first to bring the track into the %2.")
                    .arg(FormatLabels.rekordbox).arg(FormatLabels.engineDjLibrary));
            }
            if (pioneerMissing) {
                lines.push(qsTr("Export the track to this stick from rekordbox first to bring it into %1.")
                           .arg(names(missing.filter(n => n !== FormatLabels.label("engine")))));
            }
            return lines.join(" ");
        }
        // No default marked: SeabassDialog takes the last, Don't add.
        footer: DialogButtonBox {
            Button {
                objectName: "openSyncButton"
                visible: missingLibrariesDialog.engineMissing
                text: qsTr("Open Sync")
                DialogButtonBox.buttonRole: DialogButtonBox.ActionRole
                onClicked: {
                    // The page is left: this ask and every one waiting
                    // behind it are answered "Don't add", none opens later.
                    missingLibrariesDialog.waitingAsks = [];
                    missingLibrariesDialog.drop();
                    root.playlistEditController.dropWaitingAdditions();
                    root.openRekordboxExportSyncRequested();
                }
            }
            Button {
                objectName: "addAnywayButton"
                // Not where it would add no more than the next one.
                visible: missingLibrariesDialog.addable > missingLibrariesDialog.everywhere
                text: missingLibrariesDialog.batch === null
                    ? qsTr("Add anyway") : qsTr("Add all %1 anyway").arg(missingLibrariesDialog.addable)
                DialogButtonBox.buttonRole: DialogButtonBox.AcceptRole
            }
            Button {
                objectName: "addEverywhereButton"
                visible: missingLibrariesDialog.everywhere > 0
                text: qsTr("Add only the %1 in every library").arg(missingLibrariesDialog.everywhere)
                DialogButtonBox.buttonRole: DialogButtonBox.ActionRole
                onClicked: {
                    if (!missingLibrariesDialog.answered) {
                        missingLibrariesDialog.answered = true;
                        root.playlistEditController.addOnlyThoseEverywhere(missingLibrariesDialog.batch.ask);
                    }
                    missingLibrariesDialog.close();
                }
            }
            Button {
                objectName: "dontAddButton"
                text: qsTr("Don't add")
                DialogButtonBox.buttonRole: DialogButtonBox.RejectRole
            }
        }
        // Answered once: whichever closes it first says what happens.
        property bool answered: false
        onAboutToShow: answered = false
        function drop() {
            if (!answered) {
                answered = true;
                if (batch !== null) {
                    root.playlistEditController.dropAdditions(batch.ask);
                } else {
                    root.playlistEditController.dropAddition(playlist, filePath);
                }
            }
            close();
        }
        onAccepted: {
            if (!answered) {
                answered = true;
                if (batch !== null) {
                    root.playlistEditController.addAllAnyway(batch.ask);
                } else {
                    root.playlistEditController.addAnyway(playlist, filePath);
                }
            }
        }
        onRejected: drop()
        // Asks that come while one is open (two kept adds replayed after a
        // restart may both ask) wait their turn: each is answered, none is
        // lost.
        property var waitingAsks: []
        function askNext() {
            if (visible || waitingAsks.length === 0) {
                return;
            }
            // Not over a page being left, or one under another.
            if (root.StackView.view !== null && root.StackView.status !== StackView.Active) {
                return;
            }
            const next = waitingAsks[0];
            waitingAsks = waitingAsks.slice(1);
            playlist = next.playlist;
            filePath = next.filePath;
            trackTitle = next.title;
            missing = next.missing;
            added = next.added;
            folders = next.folders;
            batch = next.batch ?? null;
            stays = next.stays ?? "";
            open();
        }
        onClosed: Qt.callLater(askNext)
        // The asks are void (the session discarded, another stick or
        // controller): none waits, and the open one closes unanswered.
        function forgetAsks() {
            waitingAsks = [];
            if (visible) {
                answered = true;
                close();
            }
        }
    }
    onPlaylistEditControllerChanged: missingLibrariesDialog.forgetAsks()
    // Another stick: the controller drops its asks too, or one it still
    // holds would keep the same track's next ask for that playlist from
    // being asked (while the session stays the same).
    function forgetAsksOfThisStick() {
        missingLibrariesDialog.forgetAsks();
        // Another stick: its playlists are not the ones the popups list.
        root.closePlaylistPopups();
        if (root.playlistEditController && ("dropWaitingAdditions" in root.playlistEditController)) {
            root.playlistEditController.dropWaitingAdditions();
        }
    }
    onRekordboxPathChanged: {
        forgetAsksOfThisStick();
        Qt.callLater(root.openCuePads);
    }
    onEnginePathChanged: {
        forgetAsksOfThisStick();
        Qt.callLater(root.openCuePads);
    }
    // Back on top: an ask that came while another page was over this one.
    StackView.onActivated: missingLibrariesDialog.askNext()
    Connections {
        target: root.playlistEditController
        ignoreUnknownSignals: true
        function onAdditionNeedsLibraries(playlist, filePath, title, missing, toIndex, added, folders) {
            missingLibrariesDialog.waitingAsks = missingLibrariesDialog.waitingAsks.concat([{
                playlist: playlist, filePath: filePath, title: title, missing: missing, added: added ?? [],
                folders: folders ?? [], stays: ("stayingNote" in root.playlistEditController)
                    ? root.playlistEditController.stayingNote(playlist, filePath) : ""}]);
            missingLibrariesDialog.askNext();
        }
        function onAdditionsNeedLibraries(question) {
            missingLibrariesDialog.waitingAsks = missingLibrariesDialog.waitingAsks.concat([{
                playlist: question.playlist, filePath: "", title: "", missing: question.missingLibraries,
                added: question.addedLibraries, folders: question.folderLibraries, batch: question,
                stays: question.stays}]);
            missingLibrariesDialog.askNext();
        }
        function onDeleteWithTracksPlanned(plan) {
            deleteWithTracksDialog.playlist = plan.playlist;
            deleteWithTracksDialog.titles = plan.titles ?? [];
            deleteWithTracksDialog.libraries = plan.libraries ?? [];
            deleteWithTracksDialog.going = plan.going ?? 0;
            deleteWithTracksDialog.files = plan.files ?? [];
            deleteWithTracksDialog.staying = plan.staying ?? 0;
            deleteWithTracksDialog.unsure = plan.unsure ?? 0;
            deleteWithTracksDialog.twoFiles = plan.twoFiles ?? 0;
            deleteWithTracksDialog.cannotOpen = plan.cannotOpen ?? 0;
            deleteWithTracksDialog.withoutFile = plan.withoutFile ?? 0;
            deleteWithTracksDialog.megabytes = plan.megabytes ?? 0;
            deleteWithTracksDialog.leftAlone = plan.leftAlone ?? "";
            deleteWithTracksDialog.engineUnread = plan.engineUnread ?? "";
            deleteWithTracksDialog.open();
        }
        function onDeleteTracksPlanned(plan) {
            deleteTracksDialog.plan = plan;
            deleteTracksDialog.open();
        }
        function onDeleteTrackPlanned(plan) {
            deleteTrackDialog.plan = plan;
            deleteTrackDialog.open();
        }
        function onFolderDeletePlanned(plan) {
            const playlists = plan.playlists ?? 0;
            const subfolders = plan.subfolders ?? 0;
            // Empty: nothing to ask, it only marks the folder.
            if (playlists === 0 && subfolders === 0) {
                root.playlistEditController.deleteFolder(root.rekordboxPath, root.enginePath, plan.titles,
                                                         plan.contents ?? []);
                return;
            }
            deleteFolderDialog.titles = plan.titles;
            deleteFolderDialog.contents = plan.contents ?? [];
            deleteFolderDialog.folderName = plan.name;
            deleteFolderDialog.playlists = playlists;
            deleteFolderDialog.subfolders = subfolders;
            deleteFolderDialog.open();
        }
        function onWaitingAdditionsDropped() {
            missingLibrariesDialog.forgetAsks();
        }
    }

    // Playlist edits a crash, a kill or a power cut left staged (Seabass
    // keeps them on this machine while they are, see StagedEditsStore):
    // offered back once the page has its stick and its session. Not while
    // anything is staged into the session or a save is writing: the
    // question waits until the session is clean (the Connections below),
    // so another page's batch saved from here does not leave this one to
    // be overwritten by the first new edit. Nothing is staged until it is
    // answered.
    property bool leftOverEditsChecked: false
    function offerLeftOverEdits() {
        const controller = root.playlistEditController;
        const session = editHost.session;
        if (session === null || typeof controller.leftOverEdits !== "function") {
            return;
        }
        if (session.dirty || session.writing) {
            return;
        }
        const offer = controller.leftOverEdits(root.rekordboxPath, root.enginePath);
        if (offer.count > 0) {
            leftOverEditsDialog.count = offer.count;
            leftOverEditsDialog.stick = offer.stickLabel.length > 0 ? offer.stickLabel : root.stickLabel;
            leftOverEditsDialog.open();
        }
        root.leftOverEditsChecked = true;
    }
    Connections {
        target: editHost.session
        ignoreUnknownSignals: true
        // dirty notifies through pendingChanged, writing through stateChanged.
        // Without a root the page is going: the session lets go of its lock.
        function onPendingChanged() {
            if (root && !root.leftOverEditsChecked) {
                root.offerLeftOverEdits();
            }
        }
        function onStateChanged() {
            if (root && !root.leftOverEditsChecked) {
                root.offerLeftOverEdits();
            }
        }
    }
    SeabassDialog {
        id: leftOverEditsDialog
        objectName: "leftOverEditsDialog"
        property int count: 0
        property string stick: ""
        severity: SeabassDialog.Question
        title: qsTr("Unsaved playlist edits")
        headline: leftOverEditsDialog.text
        messageObjectName: "leftOverEditsText"
        // Answered, never dismissed: Discard drops a batch that may have
        // taken half an hour, and Keep stages it.
        closePolicy: Popup.NoAutoClose
        readonly property string text: (count === 1
            ? qsTr("Seabass last ran with 1 playlist edit staged for %1 and had not saved it. Keep editing it?").arg(stick)
            : qsTr("Seabass last ran with %1 playlist edits staged for %2 and had not saved them. Keep editing them?")
                .arg(count).arg(stick))
        // Keep is the default (highlighted, so SeabassDialog focuses it):
        // the key that answers takes it.
        footer: DialogButtonBox {
            Button {
                objectName: "keepLeftOverEditsButton"
                text: qsTr("Keep")
                highlighted: true
                DialogButtonBox.buttonRole: DialogButtonBox.AcceptRole
            }
            Button {
                objectName: "discardLeftOverEditsButton"
                text: qsTr("Discard")
                DialogButtonBox.buttonRole: DialogButtonBox.DestructiveRole
                onClicked: {
                    root.playlistEditController.discardLeftOverEdits(root.rekordboxPath, root.enginePath);
                    leftOverEditsDialog.close();
                }
            }
        }
        onAccepted: root.playlistEditController.keepLeftOverEdits(root.rekordboxPath, root.enginePath)
    }

    // The list's last row: a name for a new, empty playlist, made in every
    // library on the stick on Save.
    SeabassDialog {
        id: createPlaylistDialog
        objectName: "createPlaylistDialog"
        // Assigned, as SeabassDialog's selectFooterButton does; set here
        // because OK is still disabled when the name is empty, and that
        // helper passes over a disabled button.
        severity: SeabassDialog.Question
        title: qsTr("New Playlist")
        headline: qsTr("It is made in every library on this stick.")
        detailText: qsTr("Nothing changes until you Save.")
        standardButtons: Dialog.Ok | Dialog.Cancel
        onAboutToShow: newPlaylistNameField.text = ""
        // Later than SeabassDialog's own onOpened, as in the rename dialog.
        onOpened: Qt.callLater(() => {
            createPlaylistDialog.markFooterDefault(createPlaylistDialog.standardButton(Dialog.Ok));
            newPlaylistNameField.forceActiveFocus();
        })
        Component.onCompleted: standardButton(Dialog.Ok).enabled = Qt.binding(
            () => newPlaylistNameField.text.trim().length > 0)
        TextField {
            id: newPlaylistNameField
            objectName: "newPlaylistNameField"
            Layout.fillWidth: true
            placeholderText: qsTr("Playlist name")
            onAccepted: {
                if (text.trim().length > 0) {
                    createPlaylistDialog.accept();
                }
            }
        }
        onAccepted: {
            // Trimmed where the page reads the field: the controller takes
            // a name trimmed, so the create and the add that may follow must
            // both see the same spelling, or the add goes to a playlist
            // the create never made.
            const name = newPlaylistNameField.text.trim();
            // Set before the call: the create is staged only once its
            // lookup confirms the name (createStaged, which a stand-in may
            // say at once), and the dropped track waits for that, so a name
            // the lookup refuses stages no add into a playlist that does
            // not exist; the refusal (createRefused) clears the two here
            // again, so no later create of the name finds them waiting.
            root.pendingNewPlaylistName = name;
            if (!root.playlistEditController.createPlaylist(root.rekordboxPath, root.enginePath, name)) {
                root.pendingNewPlaylistTrack = null;
                root.pendingNewPlaylistName = "";
            }
        }
        // Cancelled: no name, so no playlist and no track staged with
        // one from an earlier drop.
        onRejected: {
            root.pendingNewPlaylistTrack = null;
            root.pendingNewPlaylistName = "";
        }
    }

    function openCreatePlaylistDialog() {
        // The row's own click stages no track.
        root.pendingNewPlaylistTrack = null;
        root.pendingNewPlaylistName = "";
        createPlaylistDialog.open();
    }

    // The list's "New Folder...": a name for an empty folder, made on Save:
    // inside the folder picked in the list (last there), else at the top
    // level. A refusal (a name taken, a playlist or move already staged)
    // comes as the controller's text, shown as a create's.
    SeabassDialog {
        id: newFolderDialog
        objectName: "newFolderDialog"
        // The titles of the folder it goes into, from the top level; empty
        // for the top level. Taken when the dialog opens.
        property var parentTitles: []
        // The row dropped on the list's "New Folder...", to be moved into
        // the new folder; empty for a plain click on the row.
        property var moveTitles: []
        severity: SeabassDialog.Question
        title: qsTr("New Folder")
        headline: newFolderDialog.parentTitles.length > 0
            ? qsTr("New folder in \"%1\"").arg(newFolderDialog.parentTitles.join("/"))
            : qsTr("It is made at the top of the playlist list, in every library on this stick.")
        detailText: newFolderDialog.parentTitles.length > 0
            ? qsTr("It is made last in that folder, in every library on this stick. Nothing changes until you Save.")
            : qsTr("Nothing changes until you Save. Drag playlists onto it to fill it.")
        standardButtons: Dialog.Ok | Dialog.Cancel
        onAboutToShow: newFolderNameField.text = ""
        onOpened: Qt.callLater(() => {
            newFolderDialog.markFooterDefault(newFolderDialog.standardButton(Dialog.Ok));
            newFolderNameField.forceActiveFocus();
        })
        Component.onCompleted: standardButton(Dialog.Ok).enabled = Qt.binding(
            () => newFolderNameField.text.trim().length > 0)
        TextField {
            id: newFolderNameField
            objectName: "newFolderNameField"
            Layout.fillWidth: true
            placeholderText: qsTr("Folder name")
            onAccepted: {
                if (text.trim().length > 0) {
                    newFolderDialog.accept();
                }
            }
        }
        onAccepted: {
            if (newFolderDialog.moveTitles.length > 0) {
                root.playlistEditController.createFolderHolding(root.rekordboxPath, root.enginePath,
                                                               newFolderNameField.text, newFolderDialog.parentTitles,
                                                               newFolderDialog.moveTitles);
            } else {
                root.playlistEditController.createFolder(root.rekordboxPath, root.enginePath,
                                                         newFolderNameField.text, newFolderDialog.parentTitles);
            }
        }
    }

    // The titles from the top level of the folder row at `path` in the
    // sidebar's tree (a moved one keeps its path), or none when the list
    // has no such folder. The first of two folders of one path: to act on
    // one, go by its row (openFolderMenu).
    function folderTitles(path) {
        const rows = playlistSidebarList.treeRows;
        const at = path.length > 0 ? rows.findIndex(r => r.path === path && r.folder) : -1;
        return at >= 0 ? playlistSidebarList.titlesAt(rows, at) : [];
    }

    // The titles from the top level of the playlist row at `path` in the
    // sidebar's tree: the row at treeIndex when that is the one, else the
    // one row at that path; none when the list has no such playlist, or
    // two rows show the path and no row was named (#324). A row with a
    // move staged is where it stands on the stick until Save, as its
    // path is: titled from there, not from the folder it is shown in.
    function playlistTitles(path, treeIndex) {
        const rows = playlistSidebarList.treeRows;
        if (path.length === 0) {
            return [];
        }
        let at = -1;
        if (treeIndex !== undefined && treeIndex >= 0 && treeIndex < rows.length
            && rows[treeIndex].path === path && !rows[treeIndex].folder) {
            at = treeIndex;
        } else {
            at = rows.findIndex(r => r.path === path && !r.folder);
            if (at >= 0 && rows.findIndex((r, i) => i > at && r.path === path && !r.folder) >= 0) {
                return [];
            }
        }
        if (at < 0) {
            return [];
        }
        const there = rows[at].stickIndex;  // never by key: twins share one
        return there === undefined ? playlistSidebarList.titlesAt(rows, at)
                                   : playlistSidebarList.titlesAt(playlistSidebarList.stickRows, there);
    }

    function openNewFolderDialog() {
        // Two folders of that path: not known which is shown, so at the top.
        const twins = playlistSidebarList.treeRows.filter(r => r.folder && r.path === root.shownFolder).length > 1;
        newFolderDialog.parentTitles = twins ? [] : root.folderTitles(root.shownFolder);
        newFolderDialog.moveTitles = [];
        newFolderDialog.open();
    }

    // A row was dropped on the list's "New Folder...": the same dialog,
    // with the dragged row waiting to be moved into the new folder.
    function openNewFolderDialogForMove(titles, parentTitles) {
        newFolderDialog.parentTitles = parentTitles;
        newFolderDialog.moveTitles = titles;
        newFolderDialog.open();
    }

    Menu {
        id: trackMenu
        objectName: "trackMenu"
        // No opening animation, as playlistMenu: Fluent's grows the menu from a third of its height and
        // can leave it there, the entries below the top clipped (Qt 6.8.3).
        enter: Transition {}
        // The row it was opened for: its delegate carries filePath, title,
        // streamingSource and what Merge and Find need.
        property var row: null
        onClosed: row = null
        readonly property string filePath: row ? row.filePath : ""
        readonly property bool streaming: row ? row.streamingSource.length > 0 : false
        // A row of the track import's staged batch: a new track (not on
        // the stick yet) or the stick's own, put into the playlist by it.
        readonly property string importChangeId: row && row.importChangeId ? row.importChangeId : ""
        readonly property bool pendingImport: row !== null && row.pendingImport === true
        // Only for a track in the playlist shown: a Matching result opens
        // this menu too, and need not be in it. A row of the import's
        // batch is taken back by its own entry below.
        readonly property bool canRemove: root.shownPlaylist.length > 0 && filePath.length > 0
            && importChangeId.length === 0
            && (!row || !row.playlistNames || row.playlistNames.indexOf(root.shownPlaylist) >= 0)
        readonly property bool staged: canRemove && root.playlistEditController.pendingRevision >= 0
            && root.playlistEditController.isRemovalStaged(root.shownPlaylist, filePath)
        // In the playlist shown only because it is staged to be added.
        readonly property bool pendingAddition: canRemove && row !== null && row.pendingAddition === true
        // At a place in the playlist shown that a staged move gives it.
        readonly property bool pendingMove: canRemove && row !== null && row.pendingMove === true
        // Adding to a playlist: the playlists this stick
        // has and the ones staged to be created, but not the one shown,
        // which already holds the track.
        readonly property bool canAdd: filePath.length > 0 && !streaming && !pendingImport
        readonly property var addTargets: canAdd
            ? root.addTargetsFor(scanController.playlistNames, root.newPlaylistNames,
                                 row && row.playlistNames ? row.playlistNames : [], root.shownPlaylist) : []
        // The playlist a track was last added to, when this stick has it.
        readonly property string lastAdd: ("lastAddPlaylist" in root.playlistEditController)
            && addTargets.indexOf(root.playlistEditController.lastAddPlaylist) >= 0
            ? root.playlistEditController.lastAddPlaylist : ""
        function addedTo(playlist) {
            return root.playlistEditController.pendingRevision >= 0
                && root.playlistEditController.isAdditionStaged(playlist, filePath);
        }
        // Staged to move there: taking it back keeps it where it was too.
        function movedTo(playlist) {
            return root.playlistEditController.pendingRevision >= 0 && ("isMovedInto" in root.playlistEditController)
                && root.playlistEditController.isMovedInto(playlist, filePath);
        }
        function takeBackText(playlist) {
            return (movedTo(playlist) ? qsTr("Don't move to \"%1\"") : qsTr("Don't add to \"%1\"")).arg(playlist);
        }
        // The playlist holds the track already in every library (#410):
        // adding it would add nothing. The row's memberships are the
        // library shown only, so this is known only of a stick with one
        // library; with more, another may lack it, and Add to fills it
        // there. One the track is staged out of takes it again.
        function holds(playlist) {
            return root.librariesOnStick === 1
                && row !== null && row.playlistNames !== undefined && row.playlistNames !== null
                && row.playlistNames.indexOf(playlist) >= 0
                && !(root.playlistEditController.pendingRevision >= 0
                     && root.playlistEditController.isRemovalStaged(playlist, filePath));
        }
        function toggleAdd(playlist) {
            if (addedTo(playlist)) {
                root.playlistEditController.keepOutOfPlaylist(playlist, filePath);
            } else {
                root.addTrackToPlaylist(playlist, filePath, row.title, -1, "");
            }
        }
        // Analyse this track: offered under the same switch as the
        // playlist's Analyse again; to be picked only for a row whose file
        // is on the stick (trackAnalyseItem).
        readonly property bool canAnalyse: root.trackImportEnabled
        // The submenu only while it has somewhere to add to.
        onAboutToShow: {
            // Taken out, not removed: removeMenu() destroys the submenu,
            // so it could not come back, and leaving the page crashed
            // (Qt 6.8.3).
            const addToAt = trackMenu.indexOfMenu(addToMenu);
            const wantsAddTo = canAdd && addTargets.length > 0;
            if (wantsAddTo && addToAt < 0) {
                trackMenu.addMenu(addToMenu);
            } else if (!wantsAddTo && addToAt >= 0) {
                trackMenu.takeMenu(addToAt);
            }
            // Track Analysis only while one of its entries would show:
            // Restore decides for this opening first. Asked by their own
            // conditions, as an entry of a closed submenu is never visible.
            // In its place after Find matching tracks; taken out, not
            // destroyed, so it can come back.
            restoreTrackAnalysisItem.prepare();
            const analysisAt = trackMenu.indexOfMenu(trackAnalysisMenu);
            const wantsAnalysis = trackMenu.canAnalyse || restoreTrackAnalysisItem.whose.length > 0;
            if (wantsAnalysis && analysisAt < 0) {
                trackMenu.insertMenu(trackMenu.indexOfItem(findMatchingItem) + 1, trackAnalysisMenu);
            } else if (!wantsAnalysis && analysisAt >= 0) {
                trackMenu.takeMenu(analysisAt);
            }
        }
        function indexOfItem(target) {
            for (let i = 0; i < count; ++i) {
                if (itemAt(i) === target) {
                    return i;
                }
            }
            return -1;
        }
        function indexOfMenu(menu) {
            for (let i = 0; i < count; ++i) {
                const item = itemAt(i);
                if (item && item.subMenu === menu) {
                    return i;
                }
            }
            return -1;
        }
        CopyingNote {}
        // What the row's arrow does, by name. It writes nothing, so it is
        // there while tracks are copied to the stick too.
        MenuItem {
            objectName: "trackDetailsItem"
            readonly property bool shown: trackMenu.row !== null && root.showsDetailsOf(trackMenu.row)
            readonly property var detailsRow: trackMenu.row !== null ? root.detailsRowOf(trackMenu.row) : null
            enabled: detailsRow !== null && root.hasDetails(detailsRow)
            text: trackMenu.pendingImport ? qsTr("Track Details (after saving)")
                : shown ? qsTr("Close Track Details")
                : enabled || trackMenu.row === null ? qsTr("Track Details")
                : detailsRow === null ? qsTr("Track Details (no longer in this library)")
                : qsTr("Track Details (once the stick has been read again)")
            onTriggered: root.toggleDetails(trackMenu.row)
        }
        MenuSeparator { objectName: "trackDetailsSeparator" }
        MenuItem {
            objectName: "mergeTrackItem"
            enabled: root.format !== "onelibrary" && !trackMenu.streaming && !trackMenu.pendingImport
            text: trackMenu.streaming ? qsTr("Merge with another track... (streaming track, no local file)")
                : trackMenu.pendingImport ? qsTr("Merge with another track... (after saving)")
                : root.format === "onelibrary" ? qsTr("Merge with another track... (not on OneLibrary yet)")
                : qsTr("Merge with another track...")
            onTriggered: mergePickerPopup.showFor(trackMenu.row)
            // The menu says nothing of what merging is for.
            hoverEnabled: true
            ToolTip.visible: hovered
            ToolTip.delay: 400
            ToolTip.text: qsTr("For a track that is on the stick twice: keeps the better copy and moves the other copy's cues and playlists onto it. The other copy leaves the library, and its file is listed for Free Up Space to delete.")
        }
        MenuItem {
            id: findMatchingItem
            objectName: "findMatchingItem"
            enabled: !trackMenu.pendingImport
            text: trackMenu.pendingImport ? qsTr("Find matching tracks (after saving)") : qsTr("Find matching tracks")
            onTriggered: root.toggleAnchor(trackMenu.row)
        }
        // One genre for this track (#564), by the dialog a playlist's
        // "Set genre..." opens, and the way back from it. A track the
        // stick lists but Seabass does not edit is told why in the dialog.
        MenuItem {
            objectName: "setTrackGenreItem"
            readonly property bool offered: root.hasTrackEditing && ("genreBatchPlan" in root.trackEditController)
            readonly property var detailsRow: trackMenu.row !== null ? root.detailsRowOf(trackMenu.row) : null
            // Read again once the stick is (indexReading).
            readonly property bool unlisted: offered && trackMenu.filePath.length > 0
                && !root.trackEditController.indexReading
                && root.trackEditController.trackInfo(trackMenu.filePath).unlisted === true
            readonly property string whyNot: trackMenu.row === null ? ""
                : trackMenu.streaming ? qsTr("streaming track, no local file")
                : trackMenu.pendingImport ? qsTr("after saving")
                : detailsRow === null ? qsTr("no longer in this library")
                : unlisted ? qsTr("no library on the stick lists it")
                : detailsRow.unreadable === true ? qsTr("once the stick has been read again")
                : trackMenu.filePath.length === 0 ? qsTr("no local file") : ""
            visible: offered
            height: visible ? implicitHeight : 0
            enabled: visible && whyNot.length === 0 && !root.copyingToStick
            text: whyNot.length > 0 ? qsTr("Set Genre... (%1)").arg(whyNot) : qsTr("Set Genre...")
            onTriggered: root.openSetTrackGenre(trackMenu.row)
        }
        MenuItem {
            objectName: "takeBackTrackGenreItem"
            readonly property int count: root.hasTrackEditing && ("genreBatchCount" in root.trackEditController)
                && root.trackEditController.pendingRevision >= 0 && trackMenu.filePath.length > 0
                ? root.trackEditController.genreBatchCount(root.trackGenreBatch(trackMenu.filePath)) : 0
            visible: count > 0
            enabled: visible && !root.copyingToStick
            height: visible ? implicitHeight : 0
            text: qsTr("Don't Set the Genre")
            onTriggered: root.takeBackGenreBatch(root.trackGenreBatch(trackMenu.filePath))
        }
        // A new track's playlists are the import's: "Add to" waits for
        // the save, said rather than left out.
        MenuItem {
            objectName: "addToAfterSaveItem"
            visible: trackMenu.pendingImport
            height: visible ? implicitHeight : 0
            enabled: false
            text: qsTr("Add to... (after saving)")
        }
        MenuSeparator {
            visible: trackMenu.canRemove || dontImportItem.visible || deleteTrackItem.visible
            height: visible ? implicitHeight : 0
        }
        // Takes this one row out of the import's batch; the last row takes
        // the batch back whole.
        MenuItem {
            id: dontImportItem
            objectName: "dontImportItem"
            enabled: !root.copyingToStick
            // Not for a row the last save wrote, shown until the stick is
            // read again: nothing of it waits any more.
            visible: trackMenu.importChangeId.length > 0
                && (root.stagedImport.rows ?? []).some(row => row.changeId === trackMenu.importChangeId)
            height: visible ? implicitHeight : 0
            text: trackMenu.row ? root.dontImportText(trackMenu.row) : ""
            onTriggered: root.dropStagedRow(trackMenu.importChangeId)
        }
        MenuItem {
            objectName: "removeFromPlaylistItem"
            enabled: !root.copyingToStick
            visible: trackMenu.canRemove
            height: visible ? implicitHeight : 0
            text: trackMenu.pendingAddition ? trackMenu.takeBackText(root.shownPlaylist)
                : trackMenu.staged ? qsTr("Keep in \"%1\"").arg(root.shownPlaylist)
                : qsTr("Remove from \"%1\"").arg(root.shownPlaylist)
            onTriggered: {
                if (trackMenu.pendingAddition) {
                    root.playlistEditController.keepOutOfPlaylist(root.shownPlaylist, trackMenu.filePath);
                } else if (trackMenu.staged) {
                    root.playlistEditController.keepInPlaylist(root.shownPlaylist, trackMenu.filePath);
                } else {
                    root.playlistEditController.removeFromPlaylist(root.rekordboxPath, root.enginePath, root.shownPlaylist,
                                                                   trackMenu.filePath, trackMenu.row.title,
                                                                   root.playlistTitles(root.shownPlaylist));
                }
            }
        }
        MenuItem {
            objectName: "keepPositionItem"
            enabled: !root.copyingToStick
            visible: trackMenu.pendingMove
            height: visible ? implicitHeight : 0
            text: qsTr("Keep at its place in \"%1\"").arg(root.shownPlaylist)
            onTriggered: root.playlistEditController.keepPositionInPlaylist(root.shownPlaylist, trackMenu.filePath)
        }
        // Out of every library on the stick. Asks first
        // (deleteTrackDialog); staged, this same item takes it back.
        MenuItem {
            id: deleteTrackItem
            objectName: "deleteTrackItem"
            readonly property bool offered: "planDeleteTrack" in root.playlistEditController
            readonly property bool chosen: offered && root.playlistEditController.pendingRevision >= 0
                && root.playlistEditController.isTrackChosenForDelete(trackMenu.filePath)
            // With a playlist that is deleted with its tracks.
            readonly property bool goesAlready: offered && !chosen && root.playlistEditController.pendingRevision >= 0
                && root.playlistEditController.isTrackDeleteStaged(trackMenu.filePath)
            enabled: !root.copyingToStick && !trackMenu.streaming && !trackMenu.pendingImport && !goesAlready
            visible: offered && (trackMenu.filePath.length > 0 || trackMenu.streaming)
            height: visible ? implicitHeight : 0
            text: chosen ? qsTr("Keep on Stick")
                : trackMenu.streaming ? qsTr("Delete from Stick... (streaming track, no local file)")
                : trackMenu.pendingImport ? qsTr("Delete from Stick... (after saving)")
                : goesAlready ? qsTr("Delete from Stick... (goes with its playlist)")
                : qsTr("Delete from Stick...")
            onTriggered: {
                if (chosen) {
                    root.playlistEditController.keepTrack(trackMenu.filePath);
                } else {
                    root.playlistEditController.planDeleteTrack(root.rekordboxPath, root.enginePath, trackMenu.filePath,
                                                                trackMenu.row.title);
                }
            }
        }
        MenuSeparator {
            visible: trackMenu.canAdd && !trackMenu.canRemove
            height: visible ? implicitHeight : 0
        }
        MenuItem {
            objectName: "addToLastPlaylistItem"
            readonly property bool held: trackMenu.lastAdd.length > 0 && trackMenu.holds(trackMenu.lastAdd)
            enabled: !root.copyingToStick && !held
            visible: trackMenu.lastAdd.length > 0
            height: visible ? implicitHeight : 0
            text: held ? qsTr("Add to \"%1\" (already in it)").arg(trackMenu.lastAdd)
                : trackMenu.addedTo(trackMenu.lastAdd) ? trackMenu.takeBackText(trackMenu.lastAdd)
                                                       : qsTr("Add to \"%1\"").arg(trackMenu.lastAdd)
            onTriggered: trackMenu.toggleAdd(trackMenu.lastAdd)
        }
    }

    // The row menu's "Track Analysis": Analyse again for this one track,
    // as the playlist menu's does for a playlist (the same run, dialogs
    // and change), and the way back from it. Put into the row menu while
    // one of its entries shows (trackMenu's onAboutToShow): a submenu
    // cannot be hidden.
    Menu {
        id: trackAnalysisMenu
        objectName: "trackAnalysisMenu"
        // No opening animation, as playlistMenu: Fluent's grows the menu from a third of its height and
        // can leave it there, the entries below the top clipped (Qt 6.8.3).
        enter: Transition {}
        title: qsTr("Track Analysis")
        MenuItem {
            id: trackAnalyseItem
            objectName: "trackAnalyseAgainItem"
            visible: trackMenu.canAnalyse
            height: visible ? implicitHeight : 0
            enabled: visible && root.trackImportController.busy !== true && !trackMenu.streaming
                && !trackMenu.pendingImport && trackMenu.filePath.length > 0
            text: trackMenu.streaming ? qsTr("Analyse this track (streaming track, no local file)")
                : trackMenu.pendingImport ? qsTr("Analyse this track (after saving)")
                : qsTr("Analyse this track")
            onTriggered: root.trackImportController.analyseTrackAgain(root.rekordboxPath, root.enginePath,
                                                                      trackMenu.filePath)
        }
        // The way back from Analyse again for this one track, where
        // something of it is kept (Experimental, as Analyse again is).
        RestoreTrackAnalysisMenuItem {
            id: restoreTrackAnalysisItem
            controller: root.originalAnalysisController
            rekordboxPath: root.rekordboxPath
            enginePath: root.enginePath
            filePath: trackMenu.pendingImport || trackMenu.streaming ? "" : trackMenu.filePath
            experimental: root.trackImportEnabled
        }
    }

    // The row menu's last entry: every playlist to add the track to, a
    // tick on the ones it is staged into (picking one again takes it back).
    //
    // The entries are kept, one per playlist name, and the list is
    // brought in line with the targets by moving, adding and taking out
    // entries, never by making it afresh. An Instantiator over the
    // targets made every entry anew on every change and destroyed the
    // old ones, and under org.kde.breeze and org.kde.desktop the menu's
    // own ListView keeps the entries it has scrolled past and does not
    // hear that they went: the next wheel read a destroyed one (the
    // 2026-10-17 Browse crash, the shape 31d3c5d6 ended for the Matching
    // list; tst_ScanPageStorm's Add To round found this one under those
    // styles, where Basic, the storm lane's style, never holds an entry).
    // An entry whose playlist is gone from the targets is taken out of
    // the menu and kept, hidden, for as long as the page lives: a few
    // items at most, and nothing a list still holds is ever destroyed.
    // Where a new entry is made: an Item in the scene, hidden. The
    // Menu is no Item, and an entry made under it alone is a visual
    // object with no place in the scene (Qt warns). insertItem moves
    // it into the menu's own content; it is never destroyed.
    Item {
        id: addToEntryHome
        visible: false
    }
    // "Compare to..."'s entries are made here, as the Add To entries are
    // (playlistMenu.syncCompareLevel), and never destroyed.
    Item {
        id: compareEntryHome
        visible: false
    }
    Component {
        id: compareEntryComponent
        MenuItem {
            // The playlist as the sidebar shows it.
            property string playlist: ""
            objectName: "compareTo_" + playlist
            // ...and the stick's name for it.
            property string stickName: ""
            onTriggered: root.playlistCompareRequested(root.format, playlistMenu.compareOwnKey, stickName)
        }
    }
    Component {
        id: compareFolderComponent
        Menu {
            objectName: "compareFolder_" + title
            // No opening animation, as playlistMenu (Fluent's clips it).
            enter: Transition {}
        }
    }
    Menu {
        id: addToMenu
        objectName: "addToMenu"
        // No opening animation, as playlistMenu: Fluent's grows the menu from a third of its height and
        // can leave it there, the entries below the top clipped (Qt 6.8.3).
        enter: Transition {}
        title: qsTr("Add to...")

        // playlist name -> its MenuItem: in the menu (entries) or taken
        // out of it and kept hidden (parked), to go back in when its
        // playlist is a target again.
        //
        // Maps, not plain objects: every close of the row menu moves every
        // name from one to the other and every open moves it back, and a
        // plain object given and stripped of the same names over and over
        // runs into a Qt 6.11.1 bug (QTBUG-147153, fixed in 6.11.2): at
        // the 255th such change the object's class is rebuilt, and a name
        // added again is written at its old slot, past the object's end,
        // over whatever the JS heap holds there. The 2026-11-10 crash in
        // tst_ScanPageStorm's Add To round was the collector later freeing
        // a pointer that write had put in a neighbouring object.
        property var entries: new Map()
        property var parked: new Map()

        Component {
            id: addToEntryComponent
            MenuItem {
                property string playlist: ""
                objectName: "addTo_" + playlist
                // Held already: listed, greyed, saying why (#410).
                readonly property bool held: trackMenu.holds(playlist)
                enabled: !root.copyingToStick && !held
                text: held ? qsTr("%1 (already in it)").arg(playlist)
                    : trackMenu.movedTo(playlist) ? qsTr("%1 (moved to it)").arg(playlist) : playlist
                checkable: true
                checked: trackMenu.filePath.length > 0 && trackMenu.addedTo(playlist)
                onTriggered: {
                    trackMenu.toggleAdd(playlist);
                    // A click flips `checked` itself; the staging says.
                    checked = Qt.binding(() => trackMenu.filePath.length > 0 && trackMenu.addedTo(playlist));
                }
            }
        }

        function syncEntries() {
            const targets = trackMenu.addTargets;
            const wanted = new Set(targets);
            // Out: the entries whose playlist is no longer a target.
            // takeItem, never removeItem: removeItem destroys the item,
            // which is the one thing this must not do.
            for (const [name, item] of Array.from(addToMenu.entries)) {
                if (wanted.has(name)) {
                    continue;
                }
                addToMenu.takeItem(addToMenu.indexOfEntry(item));
                item.visible = false;
                addToMenu.parked.set(name, item);
                addToMenu.entries.delete(name);
            }
            // In and in order: each target's entry at the target's index.
            for (let i = 0; i < targets.length; ++i) {
                const name = targets[i];
                let item = addToMenu.entries.get(name);
                if (item === undefined) {
                    item = addToMenu.parked.get(name);
                    if (item !== undefined) {
                        addToMenu.parked.delete(name);
                        item.visible = true;
                    } else {
                        item = addToEntryComponent.createObject(addToEntryHome, {playlist: name});
                    }
                    addToMenu.entries.set(name, item);
                    addToMenu.insertItem(i, item);
                    continue;
                }
                const at = addToMenu.indexOfEntry(item);
                if (at !== i) {
                    addToMenu.moveItem(at, i);
                }
            }
        }
        function indexOfEntry(item) {
            for (let i = 0; i < addToMenu.count; ++i) {
                if (addToMenu.itemAt(i) === item) {
                    return i;
                }
            }
            return -1;
        }
        Connections {
            target: trackMenu
            function onAddTargetsChanged() { addToMenu.syncEntries(); }
        }
        Component.onCompleted: addToMenu.syncEntries()
    }

    // The playlists a track can be added to: every one but the playlist
    // shown when the track is in it (inPlaylists: the row's own
    // memberships). A Browse row of the playlist shown is in it; a
    // Matching result is found while looking at the playlist it is wanted
    // in, so for it the shown playlist is a target like any other. The
    // new playlists first: they are what is being put together, and a
    // stick's full list runs past the bottom of the window, where a last
    // entry is out of reach.
    function addTargetsFor(stickPlaylists, newPlaylists, inPlaylists, shown) {
        return newPlaylists.concat(stickPlaylists.filter(n => newPlaylists.indexOf(n) < 0))
            .filter(n => n !== shown || inPlaylists.indexOf(n) < 0);
    }

    // The import's own playlists are in newPlaylists too (the session's
    // import creates, #547), so a name can come twice: once only.
    readonly property var newPlaylistNames: (("newPlaylists" in root.playlistEditController)
            ? root.playlistEditController.newPlaylists : [])
        .concat(root.trackImportController.stagedPlaylistIsNew === true ? [root.trackImportController.stagedPlaylist] : [])
        .filter((n, i, all) => all.indexOf(n) === i)
    // The playlist staged to be created last, taken when a save starts
    // (aboutToSave), so a create taken back or discarded before it, or a
    // save of other edits, reveals nothing; the reread after this save
    // reveals it (#319).
    property string createdBySave: ""
    Connections {
        target: ("objectName" in root.playlistEditController) ? root.playlistEditController : null
        ignoreUnknownSignals: true
        function onAboutToSave() {
            const names = root.newPlaylistNames;
            // The playlist shown, when it is one of the new ones (an import of
            // several shows its first, #547); else the one staged last.
            root.createdBySave = names.indexOf(root.shownPlaylist) >= 0
                ? root.shownPlaylist : (names.length > 0 ? names[names.length - 1] : "");
            root.playlistToKeep = root.playlistAfterSave();
        }
        // A save that wrote nothing, or another stick: no reveal to keep.
        function onSaveWroteNothing() {
            root.createdBySave = "";
        }
    }
    // The playlist shown when a Save starts, as {titles, path, remember, scope}:
    // titles are its node's titles from the top level down once the save
    // is written (null for a playlist the tree does not list yet, a new
    // one: then path, its name), path is "" for All tracks, and remember
    // says whether it is the playlist picked last; scope is the
    // selectionScope then. The reread after the
    // save shows it again (restoreSelectedPlaylist()), or All tracks when
    // the save deleted it (#400). Without it the reread went back to the
    // playlist picked last by its old path: a playlist renamed or moved
    // into a folder was not found, and one shown without being picked last
    // was not even looked for, so the list showed every track. null when
    // there is nothing to keep; dropped when the reread is over, and when
    // no reread follows the save.
    property var playlistToKeep: null
    // The titles of the tree's node at `path`, from the top level down, by
    // the rows' parent links; null when `rows` list no such node (`playlist`
    // true: no such playlist). Never by splitting the path: a title may
    // hold a "/" (#324).
    function treeTitlesOf(rows, path, playlist) {
        const row = rows.find(r => r.path === path && (playlist !== true || r.playlist === true));
        if (row === undefined) {
            return null;
        }
        const titles = [row.name];
        for (let parent = row.parent; parent.length > 0;) {
            const up = rows.find(r => r.path === parent);
            if (up === undefined) {
                return null;
            }
            titles.unshift(up.name);
            parent = up.parent;
        }
        return titles;
    }
    // The path of the playlist whose titles are `titles` in the tree read
    // now, or "" when it lists none.
    function playlistWithTitles(titles) {
        const rows = scanController.playlistTreeRows;
        const same = row => {
            const own = root.treeTitlesOf(rows, row.path, true);
            return own !== null && own.length === titles.length && own.every((t, i) => t === titles[i]);
        };
        const found = rows.find(r => r.playlist === true && same(r));
        return found === undefined ? "" : found.path;
    }
    function playlistAfterSave() {
        // Own Recordings, a folder, a view and a summary page are kept as before.
        if (root.showingRecordings || root.folderShown || root.viewShown || root.summaryPageShown) {
            return null;
        }
        const last = root.appSettingsController.lastPlaylistName;
        const shown = root.shownPlaylist;
        const remember = shown.length > 0 && scanController.currentPlaylistName(last) === shown;
        // Shown under its new name already where a rename waits.
        let titles = shown.length > 0 ? root.treeTitlesOf(scanController.playlistTreeRows, shown, true) : null;
        if (titles === null) {
            return {titles: null, path: shown, remember: remember, scope: root.selectionScope};
        }
        // A move waiting takes it (or a folder it is in) elsewhere: the moves
        // in the order Save writes them, each naming the tree by its titles
        // as the ones before it leave it. Title by title: a playlist whose
        // title holds a "/" is not inside a folder of its leading name.
        const edits = ("stagedTreeEdits" in root.playlistEditController)
            ? root.playlistEditController.stagedTreeEdits() : [];
        for (const edit of edits) {
            const moved = edit.titles;
            if (edit.kind !== "move" || moved.length === 0 || moved.length > titles.length
                || !moved.every((t, i) => t === titles[i])) {
                continue;
            }
            titles = edit.parent.concat([moved[moved.length - 1]]).concat(titles.slice(moved.length));
        }
        return {titles: titles, path: shown, remember: remember, scope: root.selectionScope};
    }
    // Set when a Save finishes, to the playlist that Save created: the
    // reread of the stick then selects it where the stick lists it (last)
    // and scrolls its row into view. Used only when the reread's list
    // arrives (onPlaylistNamesChanged), dropped when a scan ends without
    // listing it (a failed one) and by rescan().
    property string playlistToReveal: ""
    // The tracks staged into a playlist show in it, greyed, until Save.
    readonly property var pendingAdditions: ("pendingAdditions" in root.playlistEditController)
        ? root.playlistEditController.pendingAdditions : ({})
    onPendingAdditionsChanged: {
        scanController.setPendingEdits(root.pendingAdditions, root.pendingMoves, root.pendingAddedAgain);
        root.refreshSummary();
    }
    // The tracks staged to move within a playlist show at their new place,
    // greyed, until Save.
    readonly property var pendingMoves: ("pendingMoves" in root.playlistEditController)
        ? root.playlistEditController.pendingMoves : ({})
    onPendingMovesChanged: {
        scanController.setPendingEdits(root.pendingAdditions, root.pendingMoves, root.pendingAddedAgain);
        root.refreshSummary();
    }
    // Those staged out of the playlist and added to it again show at its
    // end; which they are depends on the library shown.
    readonly property var pendingAddedAgain: ("pendingAddedAgain" in root.playlistEditController)
        && root.playlistEditController.libraryShown !== undefined
        ? root.playlistEditController.pendingAddedAgain : ({})
    onPendingAddedAgainChanged: scanController.setPendingEdits(root.pendingAdditions, root.pendingMoves,
                                                               root.pendingAddedAgain)
    // Save takes the track out of `playlist` in the library shown.
    function leavesPlaylist(playlist, filePath) {
        const edits = root.playlistEditController;
        return ("leavesPlaylist" in edits) ? edits.leavesPlaylist(playlist, filePath)
                                           : edits.isRemovalStaged(playlist, filePath);
    }
    // The track import's staged batch shows in the list until Save: its
    // new tracks as rows of their own, in "All tracks" and at their place
    // in the playlist, greyed and marked new; the stick's tracks it puts
    // into the playlist greyed there, as an add is. Read from the changes
    // the save will apply (TrackImportController::stagedImport).
    readonly property var stagedImport: ("stagedImport" in root.trackImportController)
        ? root.trackImportController.stagedImport : ({})
    onStagedImportChanged: {
        // The playlists the import makes are listed as new (#547): the page
        // listens to the stick's session before any edit of its own.
        if (("followSession" in root.playlistEditController) && (root.stagedImport.rows ?? []).length > 0) {
            root.playlistEditController.followSession(root.rekordboxPath, root.enginePath);
        }
        scanController.setStagedImport(root.stagedImport);
        root.refreshSummary();
        root.selectFirstImportedPlaylist();
    }
    // After "Import with Playlists" the first playlist the import makes is
    // selected and scrolled into view (#547), so its tracks show at once.
    property var importSelectedFor: ""
    function selectFirstImportedPlaylist() {
        const rows = root.stagedImport.rows ?? [];
        if ((root.stagedImport.playlist ?? "").length > 0 || rows.length === 0 || !("followSession" in root.playlistEditController)) {
            root.importSelectedFor = "";
            return;
        }
        const made = root.playlistEditController.newPlaylists;
        let first = "";
        for (const row of rows) {
            for (const name of (row.playlists ?? [])) {
                if (first.length === 0 && made.indexOf(name) >= 0) {
                    first = name;
                }
            }
        }
        const key = first;
        if (first.length === 0 || root.importSelectedFor === key) {
            return;
        }
        root.importSelectedFor = key;
        root.selectPlaylist(-1, first);
        Qt.callLater(() => {
            const row = playlistSidebarList.model.indexOf(first, playlistSidebarList.fixedRowCount);
            if (row >= 0) {
                playlistSidebarList.positionViewAtIndex(row, ListView.Contain);
            }
        });
    }
    // The stick read again after a save (or a read that failed): the rows
    // the save wrote are the stick's own now, or gone with the rest.
    function releaseLandedRows() {
        if ((root.stagedImport.landed ?? []).length > 0 && ("releaseLanded" in root.trackImportController)) {
            root.trackImportController.releaseLanded();
        }
    }
    // "Don't import" for one row of the batch: what its menu says, by
    // what goes with it.
    function dontImportText(row) {
        const rows = (root.stagedImport.rows ?? []).length;
        const last = rows <= 1;
        const playlist = root.stagedImport.playlist ?? "";
        // A track of the stick's in playlists of an imported folder
        // (#461): named by them all, one row for it.
        const staged = root.stagedRowOf(row ? row.importChangeId : "");
        const lists = staged ? (staged.playlists ?? []) : [];
        if (playlist.length === 0 && lists.length > 0 && !(row && row.pendingImport === true)) {
            return lists.length === 1 ? qsTr("Don't add to \"%1\"").arg(lists[0])
                : qsTr("Don't add to \"%1\" and \"%2\"").arg(lists.slice(0, -1).join("\", \"")).arg(lists[lists.length - 1]);
        }
        const madeToo = last && root.stagedImport.isNew === true && playlist.length > 0;
        if (row && row.pendingImport === true) {
            return madeToo ? qsTr("Don't import (the new playlist \"%1\" is not made either)").arg(playlist)
                           : qsTr("Don't import");
        }
        return madeToo ? qsTr("Don't add to \"%1\" (the new playlist is not made either)").arg(playlist)
                       : qsTr("Don't add to \"%1\"").arg(playlist);
    }
    // The staged import's row with this change id, or null.
    function stagedRowOf(changeId) {
        return (changeId ?? "").length === 0 ? null
            : ((root.stagedImport.rows ?? []).find(staged => staged.changeId === changeId
                                                          || (staged.changeIds ?? []).indexOf(changeId) >= 0) ?? null);
    }
    // Takes the row out of the waiting import: a track of the stick's in
    // several of its playlists out of each of them.
    function dropStagedRow(changeId) {
        root.dropStagedRows([changeId]);
    }
    function dropStagedRows(changeIds) {
        const ids = new Set();
        // Its rows by change id, read once: the property is a copy.
        const rows = new Map();
        for (const row of root.stagedImport.rows ?? []) {
            for (const id of (row.changeIds ?? []).concat([row.changeId])) {
                rows.set(id, row);
            }
        }
        for (const changeId of changeIds) {
            const staged = rows.get(changeId);
            for (const id of staged && staged.existing === true && (staged.changeIds ?? []).length > 0
                    ? staged.changeIds : [changeId]) {
                ids.add(id);
            }
        }
        root.takenBackNotes = [];
        if ("dropStagedTracks" in root.trackImportController) {
            root.trackImportController.dropStagedTracks(Array.from(ids));
        } else {
            for (const id of ids) {
                root.trackImportController.dropStagedTrack(id);
            }
        }
        const notes = root.takenBackNotes;
        root.takenBackNotes = null;
        if (notes.length > 0) {
            playlistEditMessage.show(notes.join(" "), false, qsTr("Import changed"));
        }
    }
    // What a row not on the stick yet cannot do until Save.
    readonly property string afterSaveText: qsTr("Not on the stick yet. Playing, editing and dragging it are "
                                                 + "available after saving.")
    // A row the save wrote, until the stick has been read again.
    readonly property string awaitingReadText: qsTr("Saved to the stick. Playing, editing and dragging it are "
                                                    + "available once the stick has been read again.")
    // The details pane, for a row that stands for a track a library has
    // read: none for a row of the import's (a track not on the stick
    // yet, or one the save wrote before the stick was read again).
    // What is being typed in the pane belongs to the track it shows and is
    // staged for that one first. Where it cannot be, the pane stays there
    // with the text in its field, and says so (#538).
    function openDetails(row) {
        if (!root.hasDetails(row)) {
            return false;
        }
        if (!OpenEdits.commitAll()) {
            root.trackPanelOpen = true;
            if (trackDetailPanel.trackSourceId !== row.sourceId) {
                const refused = OpenEdits.refusedTitle();
                playlistEditMessage.show(
                    qsTr("The text you typed for \"%1\" could not be staged. %2 It is still in its field: correct it, "
                         + "or press Escape to drop it.").arg(refused.length > 0 ? refused : trackDetailPanel.trackTitle)
                        .arg(OpenEdits.why),
                    true, qsTr("Track details stay on this track"));
            }
            return false;
        }
        trackDetailPanel.showFor(row);
        root.trackPanelOpen = true;
        return true;
    }
    function hasDetails(row) {
        return row.unreadable !== true && row.recording !== true;
    }
    // The track the open details pane shows, by its id in the library
    // listed; "" while the pane is closed. The row's arrow and the row
    // menu's first entry show and close by it.
    readonly property string detailsSourceId: root.trackPanelOpen && trackDetailPanel.trackFormat === root.format
        && trackDetailPanel.trackLibraryPath === root.currentPath() ? trackDetailPanel.trackSourceId : ""
    function showsDetailsOf(row) {
        return root.detailsSourceId.length > 0 && row.sourceId === root.detailsSourceId;
    }
    // The row the details of `row` are shown from. A Matching result is a map
    // without all that the pane shows (and without a row's flags): the
    // library's own row stands in, null when the library has it no more.
    function detailsRowOf(row) {
        return row.unreadable === undefined && row.sourceId !== undefined ? root.libraryRow(row.sourceId) : row;
    }
    // Opens the details of the row's track, or closes them where they are
    // shown already.
    function toggleDetails(row) {
        if (root.showsDetailsOf(row)) {
            root.closeDetails();
            return;
        }
        // The rows are still the ones of the read before.
        if (scanController.busy) {
            return;
        }
        const full = root.detailsRowOf(row);
        if (full !== null) {
            root.openDetails(full);
        }
    }

    // ---- The row selected (#564): the model holds it, by the track's id.
    // A click selects, and turns the details where they are open; the arrow,
    // the row's menu, a double click and Enter open them. ----
    // The list the rows are of, for the selection, which does not go from
    // one to another. A playlist by its path on the stick: one staged to be
    // renamed is the same list under both names.
    readonly property string selectionScope: root.listedLibrary + "\n"
        + (root.viewShown ? "view " + root.shownView
           : root.showingRecordings ? "recordings"
           : root.folderShown ? "folder " + root.shownFolder
           : "playlist " + scanController.playlistNameInScan(root.shownPlaylist))
        + (root.summaryPageShown ? "\nsummary" : "")
    onSelectionScopeChanged: scanController.tracks.setSelectionScope(root.selectionScope)
    // The keyboard onto the list: on its current row, not on a button the
    // keyboard was on in there.
    function focusTrackList() {
        trackListView.forceActiveFocus(Qt.MouseFocusReason);
        if (trackListView.currentItem !== null) {
            trackListView.currentItem.forceActiveFocus(Qt.MouseFocusReason);
        }
    }
    // With Ctrl it goes in or out beside the others, with Shift the rows
    // from the range's start to it are selected, with both they are added.
    function clickRow(row, modifiers) {
        const add = (modifiers & Qt.ControlModifier) !== 0;
        root.focusTrackList();
        if ((modifiers & Qt.ShiftModifier) !== 0) {
            scanController.tracks.selectRangeTo(row.sourceId, add);
        } else if (add) {
            scanController.tracks.toggleSelected(row.sourceId);
        } else {
            scanController.tracks.selectOnly(row.sourceId);
        }
        trackSelectionKeys.follow();
    }
    // The first of its two clicks has selected already. With Ctrl or Shift
    // the second is one more click.
    function doubleClickRow(row, modifiers) {
        if ((modifiers & (Qt.ControlModifier | Qt.ShiftModifier)) !== 0) {
            root.clickRow(row, modifiers);
        } else {
            root.openDetails(row);
        }
    }
    // A menu or a drag is of the row it was asked on: selected first where
    // it was not. The details stay where they are; they are no part of it.
    function selectForAction(row) {
        root.focusTrackList();
        if (!scanController.tracks.isSelected(row.sourceId)) {
            scanController.tracks.selectOnly(row.sourceId);
        }
    }
    // The drag of a selected row is of all that are selected.
    function takeSelectedAlong(row) {
        root.selectForAction(row);
        if (scanController.tracks.selectedCount > 1) {
            const tracks = scanController.tracks.selectedTracks();
            trackDrag.takeAlong(tracks);
            trackDrag.leftOut = root.leftOutText(tracks, tracks.filter(track => !trackDrag.canDrag(track)));
        }
    }
    function openRowMenu(row, place) {
        root.selectForAction(row);
        root.openMenuOf(row, row, place);
    }
    // The menu of the row, or, where it is one of several selected, of all
    // of those.
    function openMenuOf(row, at, place) {
        const tracks = scanController.tracks;
        if (row.awaitingRead === true || tracks.selectedCount < 2 || !tracks.isSelected(row.sourceId)) {
            root.openTrackMenu(row, at, place);
            return;
        }
        tracksMenu.tracks = tracks.selectedTracks();
        root.popUpAt(tracksMenu, at, place);
    }
    // At the pointer, or at the point `place` of `at`. One a long press opened
    // (place.held) comes up beside the finger: under it, letting go could
    // choose the entry there, and near the window's bottom edge a menu is
    // pushed up until it is.
    // A menu has its full width only once its entries are laid out, after it
    // opened and before it is drawn (Breeze: 99 of 296 at its first opening).
    // So its place follows the width.
    function popUpAt(menu, at, place) {
        // Lets go of the finger it was opened beside last.
        menu.x = 0;
        if (place === undefined) {
            menu.popup(at);
        } else if (place.held === true) {
            const right = place.x + Theme.scaled(12);
            const left = place.x - Theme.scaled(12);
            const rightInPage = at.mapToItem(root, right, 0).x;
            menu.popup(at, right, place.y);
            menu.x = Qt.binding(() => rightInPage + menu.width <= root.width ? right : left - menu.width);
        } else {
            menu.popup(at, place.x, place.y);
        }
    }
    TracksMenu {
        id: tracksMenu
        objectName: "tracksMenu"
        page: root
        entryHome: addToEntryHome
        playlistNames: scanController.playlistNames
    }
    // The open details on the selected track; while several are selected
    // they stay on the last one. Not while a cue is being
    // placed in them, as when the player moves on (onAdvanced below), nor
    // while the stick is read: the rows are the read's before.
    function followSelection() {
        const id = scanController.tracks.currentSourceId;
        if (scanController.busy || !root.trackPanelOpen || scanController.tracks.selectedCount !== 1
                || !scanController.tracks.isSelected(id) || id === root.detailsSourceId
                || trackDetailPanel.pendingPositionMs >= 0) {
            return;
        }
        root.openDetails(scanController.tracks.trackAt(scanController.tracks.indexOfSourceId(id)));
    }
    TrackSelectionKeys {
        id: trackSelectionKeys
        objectName: "trackSelectionKeys"
        list: trackListView
        tracks: scanController.tracks
        escapeWanted: root.importCancellableByEscape || root.dragging
        dragging: root.dragging
        busy: scanController.busy
        onFollowRequested: root.followSelection()
        onDeleteRequested: root.deleteSelected()
        // Under the row, beside its cover: the pointer may be anywhere.
        onMenuRequested: row => root.openMenuOf(row, row, Qt.point(root.trackRowInset + root.artworkColumnWidth, row.height))
        onDetailsRequested: sourceId => {
            if (!scanController.busy && sourceId !== root.detailsSourceId) {
                root.openDetails(scanController.tracks.trackAt(scanController.tracks.indexOfSourceId(sourceId)));
            }
        }
    }
    // The player bar's "details" button: the pane on the track that is
    // loaded. The list's own row for it where the list has one, else what
    // the pane already shows of it (it was opened on it and shut).
    // False when nothing is loaded, or the track is of another library.
    function showPlayingTrackDetails() {
        const row = root.playingTrackRow();
        if (row === null) {
            return false;
        }
        if (row.sourceId === undefined) {
            // The pane's own: it was opened on the track and shut.
            root.trackPanelOpen = true;
            return true;
        }
        // Where the pane has to stay, openDetails() has said why.
        root.openDetails(row);
        return true;
    }
    // Whether showPlayingTrackDetails() would show it, asked without
    // opening anything (the window pops back to this page only then).
    function canShowPlayingTrackDetails() {
        return root.playingTrackRow() !== null;
    }
    // The loaded track's row of this list, {} when only the pane still
    // has it, null when this page cannot show it: nothing loaded, a
    // recording, or a track of another library.
    function playingTrackRow() {
        const player = root.playbackController;
        // This library's id for it, also while its other side is shown.
        const id = player.loadedIdIn(root.format, root.currentPath());
        if (!player.hasTrack || id.length === 0) {
            return null;
        }
        // The rows of the library before have numbers of their own (#573).
        const index = scanController.listsLibrary(root.format, root.currentPath())
            ? scanController.tracks.indexOfSourceId(id) : -1;
        if (index >= 0) {
            const row = scanController.tracks.trackAt(index);
            return row.unreadable === true || row.recording === true ? null : row;
        }
        return trackDetailPanel.trackSourceId === id && trackDetailPanel.trackFormat === root.format
            && trackDetailPanel.trackLibraryPath === root.currentPath() ? ({}) : null;
    }
    // Where canShowPlayingTrackDetails() is false: why, for the person.
    function whyNoPlayingTrackDetails() {
        const player = root.playbackController;
        if (scanController.busy && player.hasTrack && player.loadedIdIn(root.format, root.currentPath()).length > 0
                && !scanController.listsLibrary(root.format, root.currentPath())) {
            return qsTr("This library is still being read. Wait until its tracks are listed, then press the button again.");
        }
        return qsTr("Open the library this track is from in Browse to see its details.");
    }
    // A playlist staged to be renamed is listed under its new name, its
    // tracks the scanned playlist's.
    readonly property var pendingRenames: ("pendingRenames" in root.playlistEditController)
        ? root.playlistEditController.pendingRenames : ({})
    onPendingRenamesChanged: scanController.setPlaylistAliases(root.pendingRenames)

    function openPlaylistMenu(name, row) {
        playlistMenu.playlist = name;
        playlistMenu.treeIndex = row && row.treeIndex !== undefined ? row.treeIndex : -1;
        root.popUpAt(playlistMenu, row, row?.heldAt);
    }

    // A folder's menu: only the pop-up, with all the tracks under it.
    function openFolderMenu(path, name, playlists, row) {
        // The row it was opened on: another folder may show the same path
        // (#324). Without a row, the folder at the path.
        const rows = playlistSidebarList.treeRows;
        const at = row && row.treeIndex >= 0 && row.treeIndex < rows.length && rows[row.treeIndex].path === path
            ? row.treeIndex : rows.findIndex(r => r.path === path && r.folder);
        folderMenu.path = path;
        folderMenu.folderName = name;
        folderMenu.playlists = playlists;
        folderMenu.titles = at >= 0 && rows[at].folder ? playlistSidebarList.titlesAt(rows, at) : [];
        folderMenu.isNew = at >= 0 && rows[at].staged === true;
        folderMenu.hasContent = at >= 0 && at + 1 < rows.length && rows[at + 1].depth > rows[at].depth;
        root.popUpAt(folderMenu, row, row?.heldAt);
    }

    // "All tracks" has a menu of its own: Analyse again for every track of
    // the library (an empty playlist, as the controller takes it), and
    // the taking back of what waits.
    function openAllTracksMenu(row) {
        root.popUpAt(allTracksMenu, row, row?.heldAt);
    }

    // The row's menu, at `at` (the row's menu button, or the row itself
    // for a right click): where the pointer is, or at the point `place` of
    // `at`, for the keyboard.
    function openTrackMenu(row, at, place) {
        const popUp = menu => root.popUpAt(menu, at, place);
        // A row the save wrote has nothing to offer until it is read.
        if (row.awaitingRead === true) {
            return;
        }
        // A recording none of a track's actions (recordingRowText): its own.
        if (row.recording === true) {
            recordingMenu.row = row;
            popUp(recordingMenu);
            return;
        }
        // Set Genre says of a track no library has that it cannot be.
        if (root.hasTrackEditing && ("readIndex" in root.trackEditController)) {
            root.trackEditController.readIndex(root.rekordboxPath, root.enginePath);
        }
        trackMenu.row = row;
        popUp(trackMenu);
    }

    // Own Recordings' row has no playlist menu (no rename, no delete):
    // only the taking back of what waits for Save about its playlist, in
    // the words a staged playlist's menu has for it. None: no menu.
    function openOwnRecordingsMenu(row) {
        if (root.ownRecordingsMadeByDrag || root.ownRecordingsPendingDelete || root.ownRecordingsRename !== null
                || root.trackImportController.trackCountChange(root.ownRecordingsPlaylist) > 0) {
            root.popUpAt(ownRecordingsMenu, row, row?.heldAt);
        }
    }
    Menu {
        id: ownRecordingsMenu
        objectName: "ownRecordingsMenu"
        // No opening animation, as playlistMenu: Fluent's grows the menu from a third of its height and
        // can leave it there, the entries below the top clipped (Qt 6.8.3).
        enter: Transition {}
        // Read when it opens, and while open as the staging changes.
        readonly property int importing: root.trackImportController.pendingRevision >= 0
            ? root.trackImportController.trackCountChange(root.ownRecordingsPlaylist) : 0
        CopyingNote {}
        MenuItem {
            objectName: "ownRecordingsDontCreateItem"
            visible: root.ownRecordingsMadeByDrag
            enabled: visible && !root.copyingToStick
            height: visible ? implicitHeight : 0
            text: qsTr("Don't create this playlist")
            onTriggered: root.playlistEditController.dropNewPlaylist(root.ownRecordingsPlaylist)
        }
        MenuItem {
            objectName: "ownRecordingsDontImportItem"
            visible: ownRecordingsMenu.importing > 0
            enabled: visible && !root.copyingToStick
            height: visible ? implicitHeight : 0
            text: ownRecordingsMenu.importing === 1 ? qsTr("Don't import the 1 track")
                : qsTr("Don't import the %n tracks", "", ownRecordingsMenu.importing)
            onTriggered: root.trackImportController.dropStaged()
        }
        MenuItem {
            objectName: "ownRecordingsKeepItem"
            visible: root.ownRecordingsPendingDelete
            enabled: visible && !root.copyingToStick
            height: visible ? implicitHeight : 0
            text: root.ownRecordingsPendingTracksDelete ? qsTr("Keep this playlist and its tracks")
                                                        : qsTr("Keep this playlist")
            onTriggered: root.playlistEditController.keepPlaylist(root.ownRecordingsPlaylist)
        }
        // As a renamed playlist's own menu says it; from either side.
        MenuItem {
            objectName: "ownRecordingsKeepNameItem"
            visible: root.ownRecordingsRename !== null
            enabled: visible && !root.copyingToStick
            height: visible ? implicitHeight : 0
            text: root.ownRecordingsRename !== null ? qsTr("Keep the name \"%1\"").arg(root.ownRecordingsRename.from) : ""
            onTriggered: root.playlistEditController.keepPlaylistName(root.ownRecordingsPlaylist)
        }
    }

    // "All tracks"'s menu: Analyse again for every track of the library,
    // and the taking back of the new analyses waiting for Save, as a
    // playlist's menu has them. An empty playlist is the whole library to
    // the controller, not a playlist named "All tracks".
    // A My Tag's (#369): what Ctrl+click does, by touch as well.
    Menu {
        id: myTagMenu
        objectName: "myTagMenu"
        // No opening animation, as playlistMenu.
        enter: Transition {}
        property string key: ""
        MenuItem {
            objectName: "myTagMenuItem"
            text: root.shownMyTags.length === 0 ? qsTr("Show the tracks with this tag")
                : root.shownMyTags.some(tag => tag.key === myTagMenu.key) ? qsTr("Take this tag out")
                : qsTr("Only tracks that also have this tag")
            onTriggered: {
                // Not one that a read took away meanwhile.
                if (scanController.currentView(myTagMenu.key) === myTagMenu.key) {
                    root.showViewOrAll(scanController.viewWith(root.shownView, myTagMenu.key));
                }
            }
        }
    }
    // Nothing for an artist, an album or a folder of them.
    function openViewMenu(key, row) {
        const view = scanController.viewRow(key);
        if (view.folder !== true && (view.myTags ?? []).length > 0) {
            myTagMenu.key = key;
            root.popUpAt(myTagMenu, row, row?.heldAt);
        }
    }
    Menu {
        id: allTracksMenu
        objectName: "allTracksMenu"
        // No opening animation, as playlistMenu: Fluent's grows the menu from a third of its height and
        // can leave it there, the entries below the top clipped (Qt 6.8.3).
        enter: Transition {}
        // Tracks of the whole library waiting for Save with a new analysis.
        readonly property int reanalysing: root.trackImportController.pendingRevision >= 0
            && ("reanalysisCount" in root.trackImportController)
            ? root.trackImportController.reanalysisCount("") : 0
        CopyingNote {}
        MenuItem {
            id: allTracksAnalyseAgainItem
            objectName: "allTracksAnalyseAgainItem"
            visible: root.trackImportEnabled
            enabled: visible && root.trackImportController.busy !== true && !root.copyingToStick
            height: visible ? implicitHeight : 0
            text: qsTr("Analyse again")
            onTriggered: allTracksAnalyseAgainDialog.open()
        }
        MenuItem {
            id: allTracksTakeBackReanalysisItem
            objectName: "allTracksTakeBackReanalysisItem"
            visible: allTracksMenu.reanalysing > 0
            enabled: visible && !root.copyingToStick
            height: visible ? implicitHeight : 0
            text: allTracksMenu.reanalysing === 1 ? qsTr("Don't analyse the 1 track again")
                : qsTr("Don't analyse the %n tracks again", "", allTracksMenu.reanalysing)
            onTriggered: root.trackImportController.dropReanalysis("")
        }
        // One genre for every track of the library (#370); the dialog says
        // how many change and how many genres go before OK.
        MenuItem {
            objectName: "setAllTracksGenreItem"
            visible: root.hasTrackEditing && ("genreBatchPlan" in root.trackEditController)
            enabled: visible && !root.copyingToStick
            height: visible ? implicitHeight : 0
            text: qsTr("Set genre...")
            onTriggered: root.openSetGenre(scanController.libraryTracks(), root.allTracksGenreBatch,
                                           qsTr("on this stick"), true)
        }
        MenuItem {
            objectName: "takeBackAllTracksGenreItem"
            readonly property int count: root.hasTrackEditing && ("genreBatchCount" in root.trackEditController)
                && root.trackEditController.pendingRevision >= 0
                ? root.trackEditController.genreBatchCount(root.allTracksGenreBatch) : 0
            visible: count > 0
            enabled: visible && !root.copyingToStick
            height: visible ? implicitHeight : 0
            text: count === 1 ? qsTr("Don't set the genre of the 1 track")
                : qsTr("Don't set the genre of the %n tracks", "", count)
            onTriggered: root.takeBackGenreBatch(root.allTracksGenreBatch)
        }
    }

    // All tracks' genre batch, by a name no playlist's can have.
    readonly property string allTracksGenreBatch: "\u0000all"
    // The menus' one Undo for a batch. Refused while the stick is read:
    // said here too, as the track pane that also says it may be closed
    // (R5-N1).
    function takeBackGenreBatch(batch) {
        if (!root.trackEditController.unstageGenreBatch(batch)) {
            playlistEditMessage.show(root.trackEditController.errorMessage, true, qsTr("Not taken back"));
        }
    }
    // The same for several tracks' own.
    function takeBackTrackGenres(filePaths) {
        if (!root.trackEditController.unstageTrackGenres(filePaths)) {
            playlistEditMessage.show(root.trackEditController.errorMessage, true, qsTr("Not taken back"));
        }
    }
    // `refusal`: why the genre of these tracks is not set here, shown in
    // the dialog in place of the count, OK off.
    function openSetGenre(rows, batch, scopeText, wholeLibrary, refusal) {
        setGenreDialog.tracks = rows.filter(row => (row.filePath ?? "").length > 0)
            .map(row => ({filePath: row.filePath, title: row.title ?? ""}));
        setGenreDialog.batch = batch;
        setGenreDialog.scopeText = scopeText;
        setGenreDialog.wholeLibrary = wholeLibrary;
        setGenreDialog.refusal = refusal ?? "";
        setGenreDialog.trackName = "";
        setGenreDialog.open();
    }
    // One track's genre batch: each track its own, or setting a second
    // one's would take the first one's back.
    function trackGenreBatch(filePath) {
        return "track:" + filePath;
    }
    function openSetTrackGenre(row) {
        setGenreDialog.tracks = [{filePath: row.filePath, title: row.title ?? ""}];
        setGenreDialog.batch = root.trackGenreBatch(row.filePath);
        setGenreDialog.scopeText = "";
        setGenreDialog.wholeLibrary = false;
        setGenreDialog.refusal = "";
        setGenreDialog.trackName = (row.title ?? "").length > 0 ? row.title
            : FileName.fileNameOf(row.filePath, Qt.platform.os === "windows");
        setGenreDialog.open();
    }
    // Several selected tracks (#564), those of the `selected` that can have
    // a genre: each its own batch, so that each can be taken back by itself.
    function openSetTracksGenre(rows, selected) {
        root.openSetGenre(rows, root.trackGenreBatch(""),
                          rows.length === selected ? qsTr("you selected")
                                                   : qsTr("that can have one, of the %1 you selected").arg(selected), false);
    }
    SetGenreDialog {
        id: setGenreDialog
        controller: root.trackEditController
        rekordboxPath: root.rekordboxPath
        enginePath: root.enginePath
    }

    // What "All tracks" > Analyse again asks first, because a stick can
    // hold thousands of tracks: how many it will analyse, with Cancel as
    // the safe default. Only accepting runs the analysis of the whole
    // library (an empty playlist, as the controller takes it); a playlist's
    // own Analyse again needs no such question.
    SeabassDialog {
        id: allTracksAnalyseAgainDialog
        objectName: "allTracksAnalyseAgainDialog"
        // The count the "All tracks" row shows: the library's tracks, plus
        // the rows a save wrote that the stick's read has not listed yet.
        readonly property int trackCount: scanController.totalTrackCount
            + (scanController.importAwaitingReadCount ?? 0)
        severity: SeabassDialog.Question
        title: qsTr("Analyse again")
        messageObjectName: "allTracksAnalyseAgainHeadline"
        headline: trackCount === 1 ? qsTr("Analyse the 1 track on this stick again?")
            : qsTr("Analyse all %n tracks on this stick again?", "", trackCount)
        detailText: qsTr("Nothing is written until you save.")
        standardButtons: Dialog.Ok | Dialog.Cancel
        // Cancel is the safe default, marked rather than left to the last
        // button being the way out, as a dialog that wants OK marks that.
        onOpened: Qt.callLater(() => allTracksAnalyseAgainDialog.markFooterDefault(
            allTracksAnalyseAgainDialog.standardButton(Dialog.Cancel)))
        onAccepted: root.trackImportController.analyseAgain(root.rekordboxPath, root.enginePath, "")
    }

    // A recording of Own Recordings: saved as FLAC with the Recordings
    // page's form, or shown there, where it is deleted. Nothing else can
    // be done with it: Track Details is there greyed, with the reason.
    Menu {
        id: recordingMenu
        objectName: "recordingMenu"
        // No opening animation, as playlistMenu: Fluent's grows the menu from a third of its height and
        // can leave it there, the entries below the top clipped (Qt 6.8.3).
        enter: Transition {}
        property var row: null
        onClosed: row = null
        readonly property string filePath: row ? row.filePath : ""
        // As the first entry of every track's menu, greyed: the details are
        // a library's, and no library lists a recording.
        MenuItem {
            objectName: "recordingDetailsItem"
            enabled: false
            text: qsTr("Track Details (a recording, not in the library)")
        }
        MenuItem {
            objectName: "recordingGenreItem"
            enabled: false
            text: qsTr("Set Genre... (a recording, not in the library)")
        }
        MenuSeparator {}
        MenuItem {
            objectName: "saveAsFlacItem"
            // The Recordings page's rule: nothing is saved from a stick
            // while recordings are deleted from it.
            readonly property bool deleting: root.recordingsBeingDeleted()
            text: deleting ? qsTr("Save as FLAC... (once the recordings being deleted are gone)") : qsTr("Save as FLAC...")
            enabled: recordingMenu.row !== null && !deleting
                && keepForm.offers(recordingMenu.filePath, recordingMenu.row.recordingHoldsNoAudio)
                && !root.recordingSaveInProgress(recordingMenu.filePath)
            onTriggered: root.openSaveAsFlac(recordingMenu.filePath)
        }
        // The FLAC Save as FLAC made, imported into Own Recordings'
        // playlist as any import (analysed, staged, written by Save); never
        // the WAV itself, which would be a second copy of up to 2 GB in the
        // music folder. Shown with the reason while it cannot be.
        MenuItem {
            objectName: "addToLibraryItem"
            readonly property string inLibraryAs: recordingMenu.row ? (recordingMenu.row.recordingInLibraryAs ?? "") : ""
            readonly property string flac: recordingMenu.row ? root.keptFlacFor(recordingMenu.filePath) : ""
            readonly property string saveState: recordingMenu.row && root.keepController !== null
                ? ((root.keepController.revision,
                    root.keepController.outcomeFor(scanController.recordingsRoot, recordingMenu.filePath)).state ?? "")
                : ""
            // That FLAC is in the import that waits for Save already.
            readonly property bool waits: flac.length > 0 && root.trackImportController.pendingRevision >= 0
                && (root.stagedImport.rows ?? []).some(staged => root.sameFile(staged.sourceFile, flac))
            readonly property bool changed: saveState === "kept" && flac.length === 0 && root.keepController !== null
                && ("keptFlacChanged" in root.keepController)
                && (root.keepController.revision,
                    root.keepController.keptFlacChanged(scanController.recordingsRoot, recordingMenu.filePath)) === true
            enabled: flac.length > 0 && inLibraryAs.length === 0 && !waits && !root.ownRecordingsPendingDelete
                && root.ownRecordingsRename === null && !root.ownRecordingsMadeByDrag
            text: inLibraryAs.length > 0 ? qsTr("Add to the library (it is there as \"%1\")").arg(inLibraryAs)
                : waits ? qsTr("Add to the library (waits for Save)")
                : flac.length > 0 && root.ownRecordingsPendingDelete
                    ? qsTr("Add to the library (\"%1\" is to be deleted when you Save)").arg(root.ownRecordingsPlaylist)
                : flac.length > 0 && root.ownRecordingsRename !== null
                    ? qsTr("Add to the library (\"%1\" is to be renamed when you Save)").arg(root.ownRecordingsPlaylist)
                : flac.length > 0 && root.ownRecordingsMadeByDrag
                    ? qsTr("Add to the library (once Save has made \"%1\")").arg(root.ownRecordingsPlaylist)
                : flac.length > 0 ? qsTr("Add to the library")
                : saveState === "queued" || saveState === "running" ? qsTr("Add to the library (once saved as FLAC)")
                : changed ? qsTr("Add to the library (its FLAC is no longer the one that was saved: drop the FLAC "
                                 + "onto the row instead)")
                : saveState === "kept" ? qsTr("Add to the library (its FLAC is no longer where it was saved)")
                : qsTr("Add to the library (save it as FLAC first)")
            onTriggered: root.addRecordingToLibrary(recordingMenu.filePath)
        }
        MenuItem {
            objectName: "showOnRecordingsPageItem"
            text: qsTr("Show on the Recordings page")
            onTriggered: root.recordingsPageRequested(recordingMenu.filePath)
        }
    }
    KeepRecordingForm {
        id: keepForm
        objectName: "keepForm"
        keepController: root.keepController
        // The stick the form is for, which no page of Browse's hands on.
        stickRoot: scanController.recordingsRoot
        handsStickRoot: true
    }
    // Recordings are being deleted from this stick (the Recordings page).
    function recordingsBeingDeleted() {
        return root.keepController !== null && ("deletingOn" in root.keepController)
            && (root.keepController.revision, root.keepController.deletingOn(scanController.recordingsRoot)) === true;
    }
    // A save of the recording at `path` is asked for and not ended: not
    // asked for again (the Recordings page's rule).
    function recordingSaveInProgress(path) {
        if (root.keepController === null) {
            return false;
        }
        const state = (root.keepController.revision,
                       root.keepController.outcomeFor(scanController.recordingsRoot, path)).state ?? "";
        return state === "queued" || state === "running";
    }
    // Whether two paths name the same file as this system spells them. On
    // Windows the kept FLAC's path comes in its own spelling (backslashes)
    // and the staged import's with "/" (#214), and letter case is the
    // disk's business: both are set aside there. Elsewhere the bytes decide.
    function sameFile(a, b) {
        if (Qt.platform.os !== "windows") {
            return a === b;
        }
        const spelled = p => String(p).replace(/\\/g, "/").toLowerCase();
        return spelled(a) === spelled(b);
    }
    // The FLAC the recording at `path` was saved as, while it is there; "".
    function keptFlacFor(path) {
        if (root.keepController === null || !("keptFlacFor" in root.keepController)) {
            return "";
        }
        return (root.keepController.revision, root.keepController.keptFlacFor(scanController.recordingsRoot, path));
    }
    // At the top of the playlist: Own Recordings lists the newest first.
    function addRecordingToLibrary(path) {
        const flac = root.keptFlacFor(path);
        if (flac.length > 0) {
            root.importFiles([flac], root.ownRecordingsPlaylist, false, 0);
        }
    }
    function openSaveAsFlac(path) {
        const recording = scanController.recordingAt(path);
        if (recording.path === undefined) {
            return;
        }
        if (!keepForm.openFor(recording.path, recording.fileName, recording.modified, recording.unfinished,
                              recording.heldSeconds, recording.declaredSeconds, recording.declaredUnusable,
                              recording.missingBytes)) {
            playlistEditMessage.show(qsTr("It is not known which stick this recording is on. Read the stick again, "
                                          + "then save it as FLAC."), true, qsTr("Not saved"));
        }
    }

    // ---- Dragging a track to a playlist ----
    // The drag card Browse's rows and the Matching panel's results share.
    readonly property var trackDragCard: trackDrag
    // The page's half of the drag contract (TrackDragItem has the rest):
    // whether a track is being dragged, and which, as TrackDragItem.
    // asMap() gives it, null when none is.
    readonly property bool dragging: trackDrag.dragging
    property var draggedTrack: null
    onDraggingChanged: {
        root.draggedTrack = root.dragging ? trackDrag.asMap() : null;
        if (root.dragging) {
            // Where the track was picked up, kept for the drop: a playlist
            // held open on the way (spring-loading) is not where it came
            // from.
            root.dragSource = root.moveSourceFor(trackDrag);
            root.springOpened = "";
        }
    }
    // The playlist the dragged track was picked up in ("" when it came
    // from no playlist shown), and the one the drag has opened since.
    property string dragSource: ""
    property string springOpened: ""

    // A Move takes the track out of the playlist Browse shows, so it is
    // offered only for a track that is in it.
    function moveSourceFor(track) {
        return root.shownPlaylist.length > 0 && track.playlistNames
            && track.playlistNames.indexOf(root.shownPlaylist) >= 0 ? root.shownPlaylist : "";
    }
    // What a drop on `target` moves the track out of: where it was picked
    // up, unless that is the target itself.
    function dropSourceFor(target) {
        return root.dragSource.length > 0 && root.dragSource !== target ? root.dragSource : "";
    }

    // ---- Playlist popups ("Open playlist as popup") ----
    // One window per playlist; asking again raises it. A track dragged out
    // of a popup is a system drag (mime type seabass/track, see
    // PlaylistPopupWindow); over this page popupDropArea takes it and
    // drives the page's own drag card with it, in this window's
    // coordinates, so it lands as a drag from a Browse row does.
    // path-ok: #324, keyed by the playlist's name as the sidebar shows
    // it: the sidebar and Browse know no playlist ids.
    property var playlistPopups: ({})
    readonly property int playlistPopupCount: Object.keys(root.playlistPopups).length
    // Proves a drag's payload came from a popup of this page, not from
    // another program or another Seabass.
    readonly property string popupDragToken: Math.random().toString(36).slice(2) + Date.now().toString(36)
    // The popup playlist a drag over this page came from; "" while none.
    property string popupDragFrom: ""
    Component {
        id: playlistPopupComponent
        PlaylistPopupWindow {}
    }
    // The renames staged that involve `name`, as a string to compare: a
    // popup opened under a name closes when they change.
    function renamesInvolving(name) {
        const editor = root.playlistEditController;
        if (!editor || !("pendingRenames" in editor)) {
            return "";
        }
        const renames = editor.pendingRenames || {};
        return Object.keys(renames).filter(from => from === name || renames[from] === name).sort()
            .map(from => from + "\n" + renames[from]).join("\n\n");
    }
    function openPlaylistPopup(name) {
        const have = root.playlistPopups[name];
        if (have) {
            have.show();
            have.raise();
            have.requestActivate();
            return have;
        }
        const popup = playlistPopupComponent.createObject(root, {
            playlist: name, host: root, playbackController: root.playbackController,
            controller: scanController, editController: root.playlistEditController,
            dragToken: root.popupDragToken, renamesWhenOpened: root.renamesInvolving(name),
            keyNotation: root.appSettingsController.keyNotation, appSettings: root.appSettingsController,
            transientParent: root.Window.window});
        if (popup === null) {
            return null;
        }
        popup.closing.connect(() => root.forgetPlaylistPopup(name, popup));
        const all = Object.assign({}, root.playlistPopups);
        all[name] = popup;
        root.playlistPopups = all;
        return popup;
    }
    // A folder's window: keyed apart from the playlists' names.
    function openFolderPopup(path, name, playlists) {
        const key = "folder:" + path;
        const have = root.playlistPopups[key];
        if (have) {
            have.show();
            have.raise();
            have.requestActivate();
            return have;
        }
        const popup = playlistPopupComponent.createObject(root, {
            playlist: key, folder: true, folderName: name, folderPlaylists: playlists,
            host: root, playbackController: root.playbackController,
            controller: scanController, editController: root.playlistEditController,
            dragToken: root.popupDragToken, renamesWhenOpened: "",
            keyNotation: root.appSettingsController.keyNotation, appSettings: root.appSettingsController,
            transientParent: root.Window.window});
        if (popup === null) {
            return null;
        }
        popup.closing.connect(() => root.forgetPlaylistPopup(key, popup));
        const all = Object.assign({}, root.playlistPopups);
        all[key] = popup;
        root.playlistPopups = all;
        return popup;
    }
    // The popup is gone (closed by the user or by closePlaylistPopup): a
    // drag from it over this page goes with it.
    function forgetPlaylistPopup(name, popup) {
        if (root.playlistPopups[name] !== popup) {
            return;
        }
        const rest = Object.assign({}, root.playlistPopups);
        delete rest[name];
        root.playlistPopups = rest;
        if (root.popupDragFrom === name) {
            root.popupDragFrom = "";
            if (trackDrag.dragging) {
                trackDrag.close();
            }
        }
        popup.dispose();
    }
    function closePlaylistPopup(name) {
        const popup = root.playlistPopups[name];
        if (popup) {
            root.forgetPlaylistPopup(name, popup);
        }
    }
    function closePlaylistPopups() {
        Object.keys(root.playlistPopups).forEach(name => root.closePlaylistPopup(name));
    }
    // After an edit is staged: a popup whose playlist is staged for
    // deletion closes, and so does one whose name a staged rename took or
    // gave since it opened (it would list another playlist, or none).
    function reviewPlaylistPopups() {
        const editor = root.playlistEditController;
        Object.keys(root.playlistPopups).forEach(name => {
            const popup = root.playlistPopups[name];
            if (editor && editor.isPlaylistStaged(name) === true
                || popup.renamesWhenOpened !== root.renamesInvolving(name)) {
                root.closePlaylistPopup(name);
            }
        });
    }

    // ---- Matching Tracks as a popup window (#372) ----
    // One window, raised when asked for again. The MatchingPage itself
    // moves into it (adopt), so the Source, the filters and the results
    // are the panel's own and stay in step with Browse; closing the
    // window moves the page back to the panel. The window is a child of
    // this page, so closing Browse closes it too.
    readonly property alias matchingPanelPane: matchingPanelPane
    property var matchingPopup: null
    // The last drag a Matching result in the popup started, as its
    // seabass/track payload: the tests take it to the drop area.
    property string lastMatchingDragPayload: ""
    Component {
        id: matchingPopupComponent
        MatchingPopupWindow {}
    }
    function openMatchingPopup() {
        if (root.matchingPopup !== null) {
            root.matchingPopup.show();
            root.matchingPopup.raise();
            root.matchingPopup.requestActivate();
            return root.matchingPopup;
        }
        const popup = matchingPopupComponent.createObject(root, {
            host: root, dragToken: root.popupDragToken, transientParent: root.Window.window});
        if (popup === null) {
            return null;
        }
        popup.closing.connect(() => {
            if (root.matchingPopup === popup) {
                root.closeMatchingPopup();
            }
        });
        popup.sourceDropped.connect(payload => root.anchorFromDrop(payload));
        popup.adopt(matchingPage);
        root.matchingPopup = popup;
        return popup;
    }
    function closeMatchingPopup() {
        const popup = root.matchingPopup;
        if (popup === null) {
            return;
        }
        root.matchingPopup = null;
        popup.releasePage();
        popup.hide();
        popup.destroy(100);
        // The keyboard goes back to Browse's list, where it was before the
        // window took it.
        if (root.Window.window) {
            root.Window.window.requestActivate();
        }
        trackListView.forceActiveFocus();
    }

    // A system drag entered this page at `x`, `y` of popupDropArea,
    // carrying `payload` (the popup's seabass/track text): whether it is
    // one of ours, in which case the card is under the pointer from here
    // on. Also the tests' way in.
    function popupDropEnter(x, y, payload) {
        let drop = null;
        try {
            drop = JSON.parse(payload);
        } catch (e) {
            return false;
        }
        if (!drop || drop.token !== root.popupDragToken || !drop.track
            || !(root.playlistPopups[drop.playlist]
                 || (drop.playlist === "matching" && root.matchingPopup !== null))
            || !trackDrag.canDrag(drop.track)) {
            return false;
        }
        // A drag of this window's own is not interrupted.
        if (trackDrag.dragging) {
            return false;
        }
        // Under the busy overlay its card and question cannot be reached.
        if (scanController.busy) {
            return false;
        }
        // An answer still asked for: the new drag replaces the question,
        // as a press elsewhere would.
        if (trackDrag.confirming) {
            trackDrag.close();
        }
        trackDrag.arm(drop.track, popupDropArea, x, y);
        trackDrag.start(true);
        root.popupDragFrom = drop.playlist;
        // Where it was picked up: a Move takes it out of that playlist,
        // unless it is staged to go.
        const editor = root.playlistEditController;
        // A folder's window is a list of copies: no Move out of it. Read
        // again, not trusted from the check above: closing a question may
        // have closed the window, and then it offers no Move either.
        const popup = root.playlistPopups[drop.playlist];
        root.dragSource = !popup || popup.folder === true
            || editor && editor.isPlaylistStaged(drop.playlist) === true ? "" : drop.playlist;
        return true;
    }
    function popupDropMove(x, y) {
        if (root.popupDragFrom.length > 0 && trackDrag.dragging) {
            trackDrag.follow(popupDropArea, x, y);
        }
    }
    // Left the page, or the drag was called off: the card goes.
    function popupDropExit() {
        if (root.popupDragFrom.length === 0) {
            return;
        }
        root.popupDragFrom = "";
        if (trackDrag.dragging) {
            trackDrag.close();
        }
    }
    // Let go at `x`, `y` of popupDropArea: whether something takes the
    // drop (the card then asks, in this window, or chooses at once with
    // Shift or Ctrl held: `modifiers`, the keys held now when not given).
    function popupDropRelease(x, y, modifiers) {
        if (root.popupDragFrom.length === 0 || !trackDrag.dragging) {
            root.popupDragFrom = "";
            return false;
        }
        root.popupDragFrom = "";
        trackDrag.follow(popupDropArea, x, y);
        const taken = trackDrag.release(modifiers === undefined ? trackDrag.heldModifiers() : modifiers);
        if (!taken) {
            return false;
        }
        if (root.Window.window) {
            root.Window.window.raise();
            root.Window.window.requestActivate();
        }
        return true;
    }

    // A dragged track held over a playlist opens it, as a click on the row
    // would, and the drag goes on in it.
    function springLoad(name) {
        const index = scanController.playlistNames.indexOf(name);
        root.selectPlaylist(index >= 0 ? index + 1 : -1, name);
        root.springOpened = name;
    }

    // Browse is read-only until a cue is added: the session is opened
    // here (no lock), the first staged cue takes the lock and enables
    // the floating Save.
    EditSessionHost {
        id: editHost
        objectName: "editHost"
        feature: "addcue"
        // A save that landed whole is said on the window's card (showSaved),
        // so it opens no summary; anything short of that still does.
        quietCleanSaves: true
        // An import or new analyses alone copy in the background, shown in
        // the import panel; anything staged with them keeps the dialog.
        savesInBackground: root.trackImportController.savesInBackground === true
        anchors.fill: parent
        libraryId: typeof EditSessionRegistry !== "undefined"
            ? EditSessionRegistry.libraryIdForPath(root.rekordboxPath.length > 0 ? root.rekordboxPath : root.enginePath) : ""
        stickLabel: root.stickLabel
        rekordboxPath: root.rekordboxPath
        enginePath: root.enginePath
    }

    // A drop that Shift or Ctrl chose at once, said where it landed: a
    // small note above the drop point that holds for dropNoteHold and
    // fades. An overlay, so nothing moves, and it takes no click.
    property int dropNoteHold: 1200
    // The note waiting for its add to be staged: text (of the number of
    // tracks), playlist, files, and the drop point `at`. The controller's
    // signals are the answer: it shows when the add is staged, and is
    // forgotten on a question, a refusal or a new drag. The timer is only a
    // 10 s backstop.
    property var awaitedDropNote: null
    Timer {
        id: dropNoteWait
        interval: 10000
        onTriggered: root.awaitedDropNote = null
    }
    function forgetAwaitedDropNote() {
        root.awaitedDropNote = null;
        dropNoteWait.stop();
    }
    Connections {
        target: root.playlistEditController
        ignoreUnknownSignals: true
        // The real controller says a staged edit with pendingChanged (the
        // revision has no signal of its own); a stand-in may only bump it.
        function onPendingChanged() {
            root.showAwaitedDropNote();
        }
        function onPendingRevisionChanged() {
            root.showAwaitedDropNote();
        }
        // The question or the refusal is the answer: no note after it,
        // not even once an "Add anyway" stages the add.
        function onAdditionNeedsLibraries() {
            root.forgetAwaitedDropNote();
        }
        function onAdditionsNeedLibraries() {
            root.forgetAwaitedDropNote();
        }
        function onErrorMessageChanged() {
            if (root.playlistEditController.errorMessage.length > 0) {
                root.forgetAwaitedDropNote();
            }
        }
    }
    Connections {
        target: trackDrag
        function onDraggingChanged() {
            if (trackDrag.dragging) {
                root.forgetAwaitedDropNote();
            }
        }
    }
    function showAwaitedDropNote() {
        const note = root.awaitedDropNote;
        if (note === null) {
            return;
        }
        const count = note.files.filter(file => root.playlistEditController.isAdditionStaged(note.playlist, file) === true
            && (note.moveFrom.length === 0
                || root.playlistEditController.isRemovalStaged(note.moveFrom, file) === true)).length;
        if (count === 0) {
            return;
        }
        root.awaitedDropNote = null;
        dropNoteWait.stop();
        root.showDropNote(note.text(count), note.at);
    }
    function showDropNote(text, at) {
        dropNote.text = text;
        dropNote.x = Math.max(Theme.tightSpacing, Math.min(at.x - dropNote.width / 2,
                                                          root.width - dropNote.width - Theme.tightSpacing));
        dropNote.y = Math.max(Theme.tightSpacing, at.y - dropNote.height - Theme.tightSpacing);
        dropNoteFade.restart();
    }
    Rectangle {
        id: dropNote
        objectName: "dropNote"
        property alias text: dropNoteLabel.text
        z: 960
        opacity: 0
        visible: opacity > 0
        enabled: false
        width: dropNoteLabel.implicitWidth + 2 * Theme.tightSpacing
        height: dropNoteLabel.implicitHeight + Theme.tightSpacing
        color: Theme.rowEven
        radius: Theme.cornerRadius
        border.color: Theme.accent
        border.width: 1
        Label {
            textFormat: Text.PlainText
            id: dropNoteLabel
            objectName: "dropNoteLabel"
            anchors.centerIn: parent
            color: Theme.text
            font.pointSize: Theme.fontSmall
        }
        SequentialAnimation {
            id: dropNoteFade
            PropertyAction { target: dropNote; property: "opacity"; value: 1 }
            // Of more than a line, long enough to read.
            PauseAnimation { duration: root.dropNoteHold + 60 * Math.max(0, dropNote.text.length - 60) }
            NumberAnimation { target: dropNote; property: "opacity"; to: 0; duration: 4 * Theme.shortTransitionDuration }
        }
    }
    Connections {
        target: editHost.session
        ignoreUnknownSignals: true
        function onSaveFinished(summary) {
            // After the controller's own slot for this signal, which words
            // the edits: it attached to the session later than this page did.
            // The page may be gone by the time this runs: a save finishing
            // as the user leaves (the storm walks off mid-save), and root
            // is null then.
            Qt.callLater(() => {
                if (root) {
                    // No reread followed the save: nothing to keep for a later one.
                    if (!scanController.busy) {
                        root.playlistToKeep = null;
                    }
                    root.showSaved(summary);
                }
            });
        }
    }
    // "Imported 3 tracks", "Wrote the new analyses of 2 tracks", or both.
    function copyDoneTextFor(imported, analysed) {
        const tracks = n => n === 1 ? qsTr("1 track") : qsTr("%1 tracks").arg(n);
        if (imported > 0 && analysed > 0) {
            return analysed === 1 ? qsTr("Imported %1 and wrote the new analysis of 1 track").arg(tracks(imported))
                                  : qsTr("Imported %1 and wrote the new analyses of %2").arg(tracks(imported)).arg(tracks(analysed));
        }
        if (analysed > 0) {
            return analysed === 1 ? qsTr("Wrote the new analysis of 1 track")
                                  : qsTr("Wrote the new analyses of %1").arg(tracks(analysed));
        }
        return qsTr("Imported %1").arg(tracks(imported));
    }
    function showSaved(summary) {
        const whole = summary && !(summary.error && summary.error.length > 0)
            && !(summary.warning && summary.warning.length > 0) && summary.cancelled !== true
            && !(summary.skipped > 0) && summary.written !== undefined && summary.written === summary.total;
        // A background copy ends in its panel. One that fell short, or
        // landed with notes to read, has the summary dialog
        // (EditSessionHost), and the panel just goes.
        if (summary && summary.passive === true) {
            if (whole && !(summary.notes && summary.notes.length > 0)) {
                root.copyDoneText = root.copyDoneTextFor(root.copiedTracks - root.copiedAnalyses, root.copiedAnalyses);
                copyDoneTimer.restart();
            }
            return;
        }
        // A track the playlist held already (#410) wrote nothing, and is
        // said all the same: the add was asked for.
        if (!whole || !(summary.written > 0 || summary.alreadyDone > 0 || summary.reordered > 0)) {
            return;
        }
        const edits = ("lastSavedSummary" in root.playlistEditController)
            ? root.playlistEditController.lastSavedSummary : "";
        // On the window's card (#546): what the playlist edits did (the
        // controller words those), or what the save wrote, in its own unit.
        if (SaveSummary.isUndo(summary)) {
            WindowToast.say(root, SaveSummary.undoneText());
        } else {
            WindowToast.say(root, edits.length > 0 ? edits : SaveSummary.wholeSaveText(summary),
                            {savedTo: root.rekordboxPath.length > 0 ? root.rekordboxPath : root.enginePath});
        }
    }

    property int selectedPlaylistIndex: 0

    // Single chokepoint for changing which playlist Browse shows --
    // both PlaylistListView instances' onPlaylistPicked and
    // restoreSelectedPlaylist() below funnel through this, so filtering
    // and persisting the choice (AppSettingsController.
    // lastPlaylistName) can't drift out of sync with each other.
    // remember is false only for the fallback below, which must not
    // forget a playlist because this library happens not to have it.
    function selectPlaylist(index, name, remember) {
        // Own Recordings' playlist is that row (a spring-load, a restore).
        if (index !== 0 && name === root.ownRecordingsPlaylist && root.ownRecordingsListed) {
            root.showOwnRecordings();
            return;
        }
        const fromRecordings = root.showingRecordings;
        root.showingRecordings = false;
        root.summaryPageToKeep = null;
        root.summaryPlaylist = "";
        root.leaveFolder();
        root.selectedPlaylistIndex = index;
        // -1: a playlist staged to be created, listed below the others.
        root.shownPlaylist = index === 0 ? "" : name;
        scanController.filterByPlaylist(index === 0 ? "" : name);
        if (remember !== false) {
            root.appSettingsController.lastPlaylistName = index === 0 ? "" : name;
        }
        // The library's rows are the queue again.
        if (fromRecordings && !scanController.busy) {
            root.offerQueue();
        }
    }

    // Own Recordings shown: its playlist is the one shown, Matching's
    // target once the stick has it (the whole library until then), and the
    // playlist remembered for the next visit stays the one picked last.
    function showOwnRecordings() {
        const index = scanController.playlistNames.indexOf(root.ownRecordingsPlaylist);
        root.summaryPageToKeep = null;
        root.summaryPlaylist = "";
        root.leaveFolder();
        root.selectedPlaylistIndex = index >= 0 ? index + 1 : 0;
        root.shownPlaylist = root.ownRecordingsPlaylist;
        root.showingRecordings = true;
        scanController.showRecordings();
        root.offerQueue();
    }

    // Called once scanController.playlistNames is populated (see
    // onPlaylistNamesChanged above). Falls back to "All tracks" if the
    // last-selected name doesn't match any playlist on this stick --
    // e.g. it was deleted, or this is a different stick than last time --
    // and keeps remembering it, since the next stick may well have it.
    // A staged rename lists it under its new name, and a take-back under
    // its old one again: currentPlaylistName follows it there.
    function restoreSelectedPlaylist(revealSaved) {
        // A playlist the Save that just finished created: selected where
        // the reread list puts it, and its row scrolled into view, so a
        // playlist written last on the stick is not left below the fold
        // looking lost (#319).
        const created = root.playlistToReveal;
        const createdIndex = (revealSaved === true && created.length > 0)
            ? scanController.playlistNames.indexOf(created) : -1;
        if (createdIndex >= 0) {
            root.playlistToReveal = "";
            root.selectPlaylist(createdIndex + 1, created);
            // A moment later: the reread replaces the list's model, which
            // puts contentY back, so the scroll has to land after it.
            Qt.callLater(() => {
                const row = playlistSidebarList.model.indexOf(created, playlistSidebarList.fixedRowCount);
                if (row >= 0) {
                    playlistSidebarList.positionViewAtIndex(row, ListView.Contain);
                }
            });
            return;
        }
        if (root.showingRecordings && root.ownRecordingsListed) {
            root.showOwnRecordings();
            return;
        }
        // The reread after a Save (busy until its list is in): the playlist
        // shown when the save started, where the save put it, or All tracks
        // when the save deleted it (playlistToKeep).
        const kept = root.playlistToKeep;
        if (kept !== null && scanController.busy) {
            root.playlistToKeep = null;
            const path = kept.titles !== null ? root.playlistWithTitles(kept.titles) : kept.path;
            const keptIndex = path.length > 0 ? scanController.playlistNames.indexOf(path) : -1;
            root.selectPlaylist(keptIndex + 1, path, keptIndex >= 0 && kept.remember);
            if (keptIndex >= 0) {
                // The same list, whatever the save calls it now.
                scanController.tracks.moveSelectionScope(kept.scope, root.selectionScope);
            }
            return;
        }
        // No read of the stick: the list changed under a rename staged or
        // taken back. The playlist shown stays, under the name it has now,
        // whether or not it is the one picked last.
        if (!scanController.busy && !root.showingRecordings && root.shownPlaylist.length > 0) {
            const followed = scanController.currentPlaylistName(root.shownPlaylist);
            const followedIndex = scanController.playlistNames.indexOf(followed);
            if (followedIndex >= 0) {
                root.selectPlaylist(followedIndex + 1, followed, false);
                return;
            }
        }
        const wanted = scanController.currentPlaylistName(root.appSettingsController.lastPlaylistName);
        const idx = wanted.length > 0 ? scanController.playlistNames.indexOf(wanted) : -1;
        root.selectPlaylist(idx >= 0 ? idx + 1 : 0, wanted, false);
    }

    // ---- Matching (see docs/experimental-features.md for its history)
    // -- the playlist selection above is shared between the
    // always-on left Pane (when this is off) and the off-canvas Drawer +
    // the panel's own "This Playlist" chip (when it's on); the anchor
    // properties below track whichever Browse row's edit button was last
    // clicked, read by MatchingPage to find compatible tracks. ----
    // Matching graduated from experimental on 2026-09-17, so this page has
    // one layout: the playlists sidebar and the panel, no classic playlist
    // column behind a setting. Its PREVIEW badge came off on 2026-11-19: a
    // result is added to a playlist through Browse's row menu or a drag,
    // staged and saved like any playlist edit here.
    //
    // Closed by default -- only the edit button (or the panel's own close
    // button) toggles it, so arriving in Browse doesn't open it until a
    // track is actually being edited.
    property bool matchingPanelOpen: false
    // The track details column: opened by the arrow at a row's end, from
    // its menu, by a double click or Enter, closed by its own button, the same arrow or
    // the same menu entry. Sits between the track list and the Matching panel.
    property bool trackPanelOpen: false
    // How wide the person dragged each pane, 0 until they do. The pane is that
    // wide again as soon as there is room for it.
    property real playlistsDragged: 0
    property real detailsDragged: 0
    property real matchingDragged: 0
    // What the panes leave the track list: less where the person dragged a
    // pane over it.
    property real listLeastWidth: 120
    readonly property bool matchingBeside: root.matchingPanelOpen && root.matchingPopup === null
    // The panes' widths: as dragged, or as they start, and less where the
    // right end of an open panel would be off the page (#616).
    readonly property real playlistsWidth: Math.max(160, Math.min(root.playlistsDragged > 0 ? root.playlistsDragged : 240,
        root.width - (root.trackPanelOpen ? 360 : 0) - (root.matchingBeside ? 420 : 0) - root.listLeastWidth))
    readonly property real besidePlaylists: root.width - (root.playlistSidebarOpen ? root.playlistsWidth : 0) - root.listLeastWidth
    readonly property real matchingWidth: Math.max(420, Math.min(root.matchingDragged > 0 ? root.matchingDragged : root.width * 0.38,
        root.besidePlaylists - (root.trackPanelOpen ? 360 : 0)))
    readonly property real detailsWidth: Math.max(360, Math.min(root.detailsDragged > 0 ? root.detailsDragged : 460,
        root.besidePlaylists - (root.matchingBeside ? root.matchingWidth : 0)))
    // The SplitView writes the width of a pane being dragged over the binding,
    // which would take it back at its next change.
    function keepDraggedWidths() {
        const playlists = playlistSidebar.SplitView.preferredWidth;
        const details = trackDetailPanel.SplitView.preferredWidth;
        const matching = matchingPanelPane.SplitView.preferredWidth;
        const dragged = [playlists !== root.playlistsWidth, details !== root.detailsWidth, matching !== root.matchingWidth];
        if (dragged.indexOf(true) < 0) {
            return;
        }
        root.listLeastWidth = Math.max(0, Math.min(120, browseColumn.width));
        if (dragged[0]) {
            root.playlistsDragged = playlists;
        }
        if (dragged[1]) {
            root.detailsDragged = details;
        }
        if (dragged[2]) {
            root.matchingDragged = matching;
        }
    }

    // This page's list is the player's queue: next, previous and what
    // plays when a track ends are the rows of the list as it is sorted
    // and filtered now. Offered whenever a scan has filled the list, so a
    // track played from the details pane has a queue too.
    // The recordings among them are no queue's rows: the player passes
    // over them (PlaybackController skips a row with `recording`).
    function offerQueue() {
        root.playbackController.setQueue(scanController.tracks, root.format, root.currentPath());
    }

    // When the player moves on by itself -- the next track, the previous,
    // the end of one -- and the pane was showing the track it left, the
    // pane goes with it. A pane turned to some other track is being read,
    // and stays.
    Connections {
        target: scanController
        function onBusyChanged() {
            if (scanController.busy) {
                // A drag from a popup is under the busy overlay now.
                if (root.popupDragFrom !== "" && (trackDrag.dragging || trackDrag.confirming)) {
                    root.popupDragFrom = "";
                    trackDrag.close();
                }
            } else {
                root.offerQueue();
            }
        }
    }
    Connections {
        target: root.playbackController
        function onAdvanced(previousSourceId) {
            // A queue of a playlist's window holds no cues: hand them over.
            root.handThePlayerItsCues();
            // The queue is Browse's list or a playlist window's: the track
            // is looked up by its id, which both hold.
            const nowId = root.playbackController.currentSourceId;
            const at = scanController.tracks.indexOfSourceId(nowId);
            const full = at >= 0 ? scanController.tracks.trackAt(at) : root.libraryRow(nowId);
            // Not while a cue is being placed in the pane: following would
            // turn the pane to another track and the placement would be
            // gone without a word.
            var placing = trackDetailPanel.pendingPositionMs >= 0;
            if (full !== null && root.trackPanelOpen && !placing && trackDetailPanel.trackSourceId === previousSourceId
                    && trackDetailPanel.trackFormat === root.playbackController.currentFormat
                    && trackDetailPanel.trackLibraryPath === root.playbackController.currentLibraryPath
                    && root.playbackController.currentFormat === root.format
                    && root.playbackController.currentLibraryPath === root.currentPath()) {
                root.openDetails(full);
            }
        }
    }

    // The loaded track's row, if it is this library's and in the list
    // as filtered now, hands the player the cues it holds.
    function handThePlayerItsCues() {
        const player = root.playbackController;
        if (!player.hasTrack || player.currentFormat !== root.format
                || player.currentLibraryPath !== root.currentPath()) {
            return;
        }
        const row = scanController.tracks.indexOfSourceId(player.currentSourceId);
        if (row >= 0) {
            player.takeCues(root.format, root.currentPath(), player.currentSourceId,
                scanController.tracks.trackAt(row).cues);
        } else {
            // A track from a playlist's window that Browse's list lacks.
            const full = root.libraryRow(player.currentSourceId);
            if (full !== null) {
                player.takeCues(root.format, root.currentPath(), player.currentSourceId, full.cues);
            }
        }
    }

    // Closes the details pane. What is being typed in it is staged first;
    // where it cannot be, the pane stays with the text in its field, and
    // says why. Returns whether it closed.
    function closeDetails() {
        if (root.trackPanelOpen && !OpenEdits.commitAll()) {
            playlistEditMessage.show(OpenEdits.refusal, true, qsTr("Track details stay open"));
            return false;
        }
        root.trackPanelOpen = false;
        return true;
    }

    // Plays a row's track and turns the details pane to it. The pane is
    // where the playing track is shown as a ring, so a track played from
    // the list while the pane was shut, or on another track, played with
    // nothing to show for it.
    function playRow(row) {
        if (row.unreadable === true) {
            return;
        }
        if (row.recording === true) {
            root.playRecording(row);
            return;
        }
        root.offerQueue();
        root.playbackController.load(root.format, root.currentPath(), row.sourceId, row.filePath, row.title,
            row.artist, row.artworkPath, row.cues);
        root.openDetails(row);
    }
    // The library's row for a track, from the whole library and not only
    // Browse's filtered list: with the cues and the unreadable flag. Null
    // when the library holds no such track.
    function libraryRow(sourceId) {
        const row = scanController.trackBySourceId(sourceId);
        return row.sourceId === undefined ? null : row;
    }
    Component {
        id: popupQueueComponent
        ListModel {}
    }
    // The queue of a track played from a playlist's window: that window's
    // own tracks, in its order. Browse's list may not hold them.
    property var popupQueue: null
    // A track played from a playlist's window plays that playlist: the
    // window's tracks are the queue, and the track's row, with its cues,
    // comes from the library.
    // The queue of a window's tracks: one lookup per track, no scan of the
    // library for each.
    function popupQueueFor(tracks) {
        const queue = popupQueueComponent.createObject(root);
        const ids = [];
        for (const t of tracks) {
            ids.push(t.sourceId);
        }
        for (const r of scanController.queueRowsBySourceIds(ids)) {
            queue.append(r);
        }
        return queue;
    }
    function playPopupTrack(track, tracks) {
        const full = root.libraryRow(track.sourceId);
        if (full === null || full.unreadable === true) {
            return;
        }
        const queue = root.popupQueueFor(tracks);
        root.playbackController.setQueue(queue, root.format, root.currentPath());
        if (root.popupQueue !== null) {
            root.popupQueue.destroy();
        }
        root.popupQueue = queue;
        root.playbackController.load(root.format, root.currentPath(), full.sourceId, full.filePath, full.title,
            full.artist, full.artworkPath, full.cues);
        root.openDetails(full);
    }
    // A recording plays as the Recordings page plays one: a file no catalog
    // lists, with no queue (offerQueue()) and no details pane.
    function playRecording(row) {
        root.playbackController.loadFile(root.format, root.currentPath(), row.filePath, row.title,
            qsTr("Own Recordings"));
    }
    // A recording row's second line: when it was recorded, its size, and
    // whether the player finished its WAV or left one without audio.
    function recordingDetails(row) {
        const parts = [];
        if (row.recordedAt && !isNaN(row.recordedAt.getTime())) {
            parts.push(row.recordedAt.toLocaleString(Qt.locale(), Locale.ShortFormat));
        }
        parts.push(Theme.humanBytes(row.recordingSizeBytes));
        // As the Recordings page says it of the same file.
        if (row.recordingHoldsNoAudio) {
            parts.push(qsTr("holds no audio"));
        } else if (row.recordingUnfinished) {
            parts.push(qsTr("not finished by the player"));
        }
        return parts.join(" · ");
    }
    // Starts open, like the playlist column it replaced -- the header pill
    // collapses and expands it, unlike matchingPanelOpen above, which starts
    // collapsed.
    property bool playlistSidebarOpen: true
    // The playlist shown, by the name it is listed under: a new one staged
    // to be created (picked at index -1, not among the scan's names) and a
    // renamed one's new name included.
    readonly property string currentPlaylistLabel: root.showingRecordings ? "Own Recordings"
        : root.folderShown ? root.folderLabel
        : root.viewShown ? root.viewLabel
        : root.shownPlaylist.length > 0 ? root.shownPlaylist : "All tracks"

    // How much of Browse's own row content fits once the panel above has
    // taken its share of the window: 2 (comfortable) shows every column,
    // 1 (tight) drops Key/BPM/Time/Cues/Plays down to just artwork+title/
    // artist, 0 (very tight) drops the title/artist column too, leaving
    // only artwork -- with the full details one hover away, see that
    // Rectangle's own tooltip below -- rather than letting every column
    // get squeezed illegibly thin at once.
    //
    // Measured on the column the SplitView gives Browse, not on the list
    // inside it. The tier decides which headers show, the headers' row
    // sets the column's minimum width, and a ColumnLayout narrower than
    // its minimum lays its children out at the minimum: with every
    // header showing, the list came out 656 wide on a 388-wide column,
    // the tier stayed at 2, and the headers never went. Whether that
    // loop closed depended on the font -- not with macOS's, but with the
    // wider one the offscreen platform (and so the test suite) uses.
    //
    // The full tier's threshold counts the Plays column only while it is
    // shown (AppSettingsController.showPlayCount): without it the other
    // columns fit that much sooner, and the step to the full tier comes
    // where they do.
    readonly property bool showPlayCount: root.appSettingsController.showPlayCount === true
    readonly property real fullTierWidth: 620 - (root.showPlayCount ? 0 : root.playsColumnWidth + root.trackColumnSpacing)
        + (root.playlistColumnShown ? root.folderColumnWidth + root.trackColumnSpacing : 0)
        + (root.myTagsColumnShown ? root.myTagsColumnWidth + root.trackColumnSpacing : 0)
        + root.detailsColumnWidth + root.trackColumnSpacing
    readonly property int browseTier: browseColumn.width >= root.fullTierWidth ? 2 : (browseColumn.width >= 340 ? 1 : 0)

    // The list's sort, held here so the column headers and the Sort by
    // combo show one state. A header click sorts by its column, ascending
    // for a new column and flipped for the sorted one; a third click, on a
    // column sorted descending, goes back to Playlist Order, the order the
    // tracks have in the playlist on the player (with All tracks, the
    // order the catalog lists them in). The combo picks
    // the field and keeps the direction. Playlist Order and Artist have
    // no column, so no header shows their direction: they always sort
    // ascending, and the direction the headers last showed is kept for
    // the next column sort rather than applied where nobody can see it.
    // Plays only while its column is shown.
    readonly property var sortOptions: [
        { text: "Playlist Order", value: "playlist" },
        { text: "Title", value: "title" },
        { text: "Artist", value: "artist" },
        { text: "Genre", value: "genre" },
        { text: "Key", value: "key" },
        { text: "BPM", value: "bpm" },
        { text: "Duration", value: "duration" },
        { text: "Cues", value: "cues" },
        { text: "Plays", value: "plays" },
    ].filter(option => option.value !== "plays" || root.showPlayCount)
    readonly property var columnSortKeys: ["title", "key", "bpm", "duration", "cues", "plays"]
        .filter(key => key !== "plays" || root.showPlayCount)
    // A list sorted by a column that goes away is put back in Playlist
    // Order, rather than kept in an order nothing on screen explains.
    onShowPlayCountChanged: {
        if (!root.showPlayCount && root.sortField === "plays") {
            root.sortField = "playlist";
            root.sortAscending = true;
            root.applySort();
        }
    }
    property string sortField: "playlist"
    property bool sortAscending: true
    // What Playlist Order is for the list shown, as the headers' tooltips
    // name it.
    readonly property string unsortedOrderName: root.showingRecordings
        ? "the playlist's own order, then the newest recording first"
        : root.viewShown ? (root.viewInfo.orderName ?? "")
        : root.shownPlaylist.length > 0 ? "the playlist's own order" : "the library's own order"
    readonly property bool sortedByColumn: root.columnSortKeys.indexOf(root.sortField) >= 0

    function applySort() {
        // The selected row keeps in sight if it was; it does not pull the
        // list to it otherwise.
        const inView = trackSelectionKeys.currentInView();
        scanController.setSort(root.sortField, root.sortedByColumn ? root.sortAscending : true);
        if (inView) {
            trackSelectionKeys.showCurrentRow();
        }
    }
    function sortByColumn(key) {
        if (root.sortField === key && !root.sortAscending) {
            root.sortField = "playlist";
            root.sortAscending = true;
        } else if (root.sortField === key) {
            root.sortAscending = false;
        } else {
            root.sortField = key;
            root.sortAscending = true;
        }
        root.applySort();
    }
    function sortByField(key) {
        root.sortField = key;
        root.applySort();
    }

    property string anchorSourceId: ""
    property string anchorTitle: ""
    property string anchorArtist: ""
    property string anchorKey: ""
    property double anchorBpm: 0
    property string anchorArtworkPath: ""
    property string anchorFallbackArtworkPath: ""
    property var anchorPlaylistNames: []

    // Toggles: clicking edit on the row that's already the open panel's
    // anchor closes it again (and its popup window, when it is in one);
    // clicking it on any other row (or opening fresh) sets that row as the
    // anchor and (re)opens the panel.
    function toggleAnchor(delegate) {
        if (root.matchingPanelOpen && delegate.sourceId === root.anchorSourceId) {
            if (root.matchingPopup !== null) {
                root.closeMatchingPopup();
            }
            root.matchingPanelOpen = false;
            return;
        }
        root.setAnchor(delegate);
    }
    // `track` has what a row has: sourceId, title, artist, key, bpm,
    // artworkPath, fallbackArtworkPath and playlistNames (a row, or the
    // drag card of one). Becomes the Source and opens the panel.
    function setAnchor(track) {
        root.anchorSourceId = track.sourceId;
        root.anchorTitle = track.title;
        root.anchorArtist = track.artist;
        root.anchorKey = track.key;
        root.anchorBpm = track.bpm;
        root.anchorArtworkPath = track.artworkPath;
        root.anchorFallbackArtworkPath = track.fallbackArtworkPath;
        root.anchorPlaylistNames = track.playlistNames;
        root.matchingPanelOpen = true;
    }
    // A track dropped on the Matching popup window becomes the Source
    // (MatchingPopupWindow's drop area hands its payload here, as the
    // tests do too): a system drag of seabass/track carrying this
    // page's token, from any popup of this page.
    function anchorFromDrop(payload) {
        let drop = null;
        try {
            drop = JSON.parse(payload);
        } catch (e) {
            return false;
        }
        if (!drop || drop.token !== root.popupDragToken || !drop.track) {
            return false;
        }
        root.setAnchor(drop.track);
        root.matchingPanelOpen = true;
        return true;
    }

    // Called by the window when a stick is plugged in again. A read that
    // failed because the stick went is tried once more, so the list fills
    // without Browse being reopened (issue #287).
    function stickWentAway() {
        scanController.stickWentAway();
    }

    function stickReturned() {
        // Once, and only for a read the stick's going cut short: the
        // rescan clears the message, so a later call finds nothing to do.
        if (scanController.errorMessage === scanController.stickGoneText()) {
            scanErrorDialog.close();
            EditSessionRegistry.pageReadsAgain(root);
            root.rescan();
        }
    }

    function rescan() {
        // The playlist is left here and picked again when the names arrive:
        // no other list to the selection. Until the read is over (busy).
        scanController.tracks.holdSelectionScope();
        const note = root.myTagsGoneNote;
        // A reveal left from an earlier save is not this scan's.
        root.playlistToReveal = "";
        // The summary page comes back when the new list still has what it shows.
        root.summaryPageToKeep = root.heldSummaryPage();
        const view = root.viewShown ? root.shownView : root.viewToKeep;
        const left = root.folderListShown || root.shownPlaylist.length > 0
            ? {playlist: root.shownPlaylist, folder: root.folderListShown ? root.shownFolder : "",
               playlists: root.shownFolderPlaylists}
            : root.listLeft;
        selectedPlaylistIndex = 0;
        root.shownPlaylist = "";
        root.summaryPlaylist = "";
        root.leaveFolder();
        root.viewToKeep = view;
        root.listLeft = left;
        // Until the scan is done the list still holds the OLD library's
        // rows. A queue offered now would put this library's name on
        // them, and a track ending meanwhile would load the old
        // library's file as one of this one's. No queue until then.
        root.playbackController.setQueue(null, "", "");
        // Another list was not chosen by that.
        root.myTagsGoneNote = note;
        scanController.scan(root.format, root.currentPath(), root.format === "engine" ? root.rekordboxPath : "");
    }

    // The window's line about a stick changed elsewhere (OldRowsLine, #628).
    readonly property var ownEdits: editHost
    function readAgain() { root.rescan(); }

    Component.onCompleted: {
        scanController.tracks.setSelectionScope(root.selectionScope);
        scanController.setHideStreamingTracks(root.appSettingsController.hideStreamingTracks);
        rescan();
        // After EditSessionHost has opened the session.
        Qt.callLater(root.offerLeftOverEdits);
        Qt.callLater(root.openCuePads);
    }
    onFormatChanged: {
        root.myTagsGoneNote = "";
        rescan();
    }
    // The library the list is read from. Another one chosen (Engine to
    // Device Library, say) closes the details pane and Matching: each
    // shows a row of the list it was opened from, which is no longer on
    // screen, and that row's id is another track, or none, in the library
    // now shown.
    readonly property string listedLibrary: root.format + "\n" + root.currentPath()
    onListedLibraryChanged: {
        // Already closed where the library was picked on this page. For
        // paths the host changed it is too late to stay: text that cannot
        // be staged is still known of (Save and closing the window refuse
        // over it), and the next details opened show it.
        if (root.trackPanelOpen) {
            OpenEdits.commitAll();
        }
        root.trackPanelOpen = false;
        root.matchingPanelOpen = false;
        root.anchorSourceId = "";
        // The popup window goes with the panel: its anchor row is gone.
        root.closeMatchingPopup();
    }

    // Live-applies without a rescan, setHideStreamingTracks() just
    // re-runs the existing display-filter pipeline (same one search()
    // already uses) over tracks already in memory.
    Connections {
        target: root.appSettingsController
        function onHideStreamingTracksChanged() {
            scanController.setHideStreamingTracks(root.appSettingsController.hideStreamingTracks);
        }
    }

    function formatDuration(seconds) {
        var total = Math.round(seconds);
        var m = Math.floor(total / 60);
        var s = total % 60;
        return m + ":" + (s < 10 ? "0" : "") + s;
    }

    // The sortable columns' widths, one number each for the header and the
    // rows under it: the column's own minimum, or what its header needs for
    // its label and the sort arrow after it in the font in use, whichever
    // is more. They were bare pixel counts tuned to one platform's font
    // ("Plays is 60, not 50"), so on Windows, whose header font is wider,
    // "BPM" was cut short beside its arrow. The minimums stay the pixel
    // counts they were: where a header fits, nothing moves, and the
    // page's column tiers (browseTier) are laid out against them.
    //
    // Measured with the header's own label, not with TextMetrics: the two
    // round a fractional pixel size differently (a Label at 9.35 pt lays
    // out as if 13 px, a TextMetrics as if 12), so a TextMetrics width
    // came up short at an 11 point system font and the CUES header elided
    // to "CU...". The measuring labels sit in a zero-size host so they
    // stay out of the Page's own implicit size: an Item among the Page's
    // children, visible or not, changes how the Page sizes its content,
    // and the list came out wide enough for the full column tier on a
    // page too narrow for it.
    readonly property real sortIndicatorRoom: Theme.iconSizeSmall * 0.5 + Theme.scaled(1)  // see SortableTableHeader
    function sortColumnWidth(measure, minimum) {
        return Math.ceil(Math.max(minimum, measure.implicitWidth + root.sortIndicatorRoom));
    }
    Item {
        id: headerMeasureHost
        width: 0
        height: 0
        visible: false
        TableHeaderLabel { id: keyHeaderMeasure; label: "Key" }
        TableHeaderLabel { id: bpmHeaderMeasure; label: "BPM" }
        TableHeaderLabel { id: timeHeaderMeasure; label: "Time" }
        TableHeaderLabel { id: cuesHeaderMeasure; label: "Cues" }
        TableHeaderLabel { id: playsHeaderMeasure; label: "Plays" }
    }
    // Key's minimum is the KeyBadge's own width, which scales where the
    // other columns' pixel counts do not; the badge reads this width too.
    readonly property real keyColumnWidth: sortColumnWidth(keyHeaderMeasure, Theme.scaled(50))
    readonly property real bpmColumnWidth: sortColumnWidth(bpmHeaderMeasure, 50)
    readonly property real timeColumnWidth: sortColumnWidth(timeHeaderMeasure, 60)
    readonly property real cuesColumnWidth: sortColumnWidth(cuesHeaderMeasure, 50)
    readonly property real playsColumnWidth: sortColumnWidth(playsHeaderMeasure, 60)
    // A folder's list names the playlist each track is first in.
    readonly property bool folderListShown: root.folderShown && root.folderTracksLoaded
    readonly property real folderColumnWidth: Theme.scaled(140)
    // The Playlist column: a folder's list, and "All tracks" while new
    // tracks of an imported folder's playlists wait for Save (#461).
    readonly property bool playlistColumnShown: root.folderListShown
        || (scanController.importNamesPlaylists === true && root.shownPlaylist.length === 0 && !root.folderShown
            && !root.viewShown && !root.showingRecordings)

    // The My Tags column (#369): asked for in Preferences, and only where the
    // library has them.
    readonly property bool myTagsColumnShown: root.appSettingsController.showMyTags === true
        && scanController.hasMyTags === true
    readonly property real myTagsColumnWidth: Theme.scaled(140)

    // The rest of the track list's column geometry, read by the header row
    // and by every row under it, so the two cannot disagree. They used to
    // carry their own copies: the header kept room for two trailing
    // buttons after the rows had gone down to one menu button, so every
    // header from Title on stood 40 px left of its column.
    readonly property real trackRowInset: Theme.tightSpacing
    readonly property real trackColumnSpacing: Theme.rowSpacing
    // The track rows' zoom (the slider above the list): five stops, the
    // setting is the app's, one for every playlist. Compact, Small, Normal,
    // Large, Extra large.
    // Extra large reads waveforms and is still Experimental: until the strip
    // is rendered off the GUI thread and cached on disk (see the notes), the
    // last stop is there only with the experimental features on.
    readonly property int lastRowSizeStop: root.appSettingsController.experimentalFeaturesEnabled === true ? 4 : 3
    readonly property int rowSizeStop: Math.max(0, Math.min(root.lastRowSizeStop, root.appSettingsController.trackRowSize))
    // The stops' names, heights and covers are RowSizes', shared with the
    // pop-up playlists.
    readonly property var rowSizeNames: RowSizes.names
    readonly property var rowHeights: RowSizes.heights
    readonly property var coverSizes: RowSizes.coverSizes
    // The size shown. It moves to the stop's own over a short animation
    // (this one number, not a transition on the list: see the note at
    // trackListView), and every row and the header read it.
    property real rowHeight: root.rowHeights[root.rowSizeStop]
    property real coverSize: root.coverSizes[root.rowSizeStop]
    Behavior on rowHeight { NumberAnimation { id: rowHeightAnimation; duration: Theme.shortTransitionDuration; easing.type: Easing.OutCubic } }
    Behavior on coverSize { NumberAnimation { duration: Theme.shortTransitionDuration; easing.type: Easing.OutCubic } }
    // The first visible row stays where it is while the size changes: its
    // index and how far into it the view was, kept while the animation runs.
    property int zoomAnchorIndex: -1
    property real zoomAnchorFraction: 0
    // Where in the view the anchored row point sits: 0 for the first visible
    // row (the slider), the pointer's y for a Ctrl + wheel over the list.
    property real zoomAnchorOffset: 0
    // Remembers the row point at `viewY` in the view (0: the first visible
    // row) so it stays there while the rows change size.
    function anchorAt(viewY) {
        const view = trackListView;
        const h = root.rowHeight;
        if (h > 0 && view.count > 0) {
            const offset = viewY === undefined ? 0 : Math.max(0, Math.min(view.height, viewY));
            root.zoomAnchorOffset = offset;
            const at = Math.max(0, view.contentY - view.originY + offset) / h;
            root.zoomAnchorIndex = Math.min(view.count - 1, Math.floor(at));
            root.zoomAnchorFraction = at - Math.floor(at);
        }
    }
    function setRowSizeStop(stop, viewY) {
        const next = Math.max(0, Math.min(root.lastRowSizeStop, stop));
        if (next === root.rowSizeStop) {
            return;
        }
        // A second notch inside the animation keeps the first anchor.
        if (root.zoomAnchorIndex < 0) {
            root.anchorAt(viewY);
        }
        root.appSettingsController.trackRowSize = next;
    }
    // A stop that changed some other way (Experimental turned off at Extra
    // large) keeps the first visible row where it is too.
    onRowSizeStopChanged: {
        if (root.zoomAnchorIndex < 0) {
            root.anchorAt(0);
        }
    }
    // A scroll position the list can have: from its top to where its last
    // row ends above the bottom margin (a short list: the top).
    function clampListY(y) {
        const view = trackListView;
        const top = view.originY;
        const bottom = top + Math.max(0, view.contentHeight + view.bottomMargin - view.height);
        return Math.max(top, Math.min(bottom, y));
    }
    // Puts the anchored row point back where it was. The list lays its rows
    // out in its next polish, so its origin and the rows' places are the
    // last frame's until it is made to.
    function applyZoomAnchor() {
        if (root.zoomAnchorIndex >= 0) {
            trackListView.forceLayout();
            trackListView.contentY = root.clampListY(trackListView.originY
                + (root.zoomAnchorIndex + root.zoomAnchorFraction) * root.rowHeight - root.zoomAnchorOffset);
        }
    }
    onRowHeightChanged: root.applyZoomAnchor()
    // The wheel's notches, for the slider and the list: what a wheel event
    // adds up to, in whole notches (120 units). `handler.remainder` keeps
    // the part of a notch; it is forgotten when the wheel rests (idle timer)
    // or turns the other way. Momentum after a touchpad lifts is not the
    // user turning anything: 0.
    function wheelNotches(handler, idle, event) {
        return RowSizes.wheelNotches(handler, idle, event);
    }
    Connections {
        target: rowHeightAnimation
        function onRunningChanged() {
            // Not while a newer notch has the size on its way elsewhere:
            // a restarted animation passes through here, and that zoom is
            // still anchored.
            if (!rowHeightAnimation.running && root.rowHeight === root.rowHeights[root.rowSizeStop]) {
                // The last frames may leave a pixel or the estimate of the
                // list's end behind: anchor once more, then end inside it.
                root.applyZoomAnchor();
                trackListView.contentY = root.clampListY(trackListView.contentY);
                root.zoomAnchorIndex = -1;
            }
        }
    }
    readonly property real artworkColumnWidth: root.coverSize
    // The row's two trailing buttons: the track actions menu, and the arrow
    // that opens the track's details at the row's end.
    readonly property real actionsColumnWidth: Theme.iconSizeSmall
    readonly property real detailsColumnWidth: Theme.iconSizeSmall
    // How high they are: as the style has them (`natural`), but no higher
    // than the row, or the row's layout grows past the row and everything in
    // it sits too low. At Compact the whole row, to be easy to hit.
    function rowButtonHeight(natural) {
        const row = Math.floor(root.rowHeight);
        return root.rowSizeStop === 0 ? row : Math.min(natural, row);
    }

    // One decimal place, but only when there actually is one, "128"
    // reads better than "128.0" for the (very common) case of a whole-
    // number BPM, while a genuinely fractional one (e.g. a half-time
    // edit) still keeps its precision instead of getting rounded away.
    // "-" for a track without one.
    function formatBpm(bpm) {
        return bpm <= 0 ? "-" : Theme.formatBpm(bpm);
    }
    // A row's cover says this where the columns have no room: "-" for
    // what the track does not have, without a unit.
    function trackTipText(title, artist, key, bpm, durationSeconds) {
        return title + " - " + artist + "\n" + (key.length > 0 ? key : "-") + " · "
            + root.formatBpm(bpm) + (bpm > 0 ? " BPM" : "") + " · " + root.formatDuration(durationSeconds);
    }

    // The track search in the header's second row (searchField): asked for
    // with its icon, and open for as long as it holds text whoever put it
    // there.
    property bool searchOpen: false
    readonly property bool searchExpanded: root.searchOpen || searchField.text.length > 0
    function openSearch() {
        root.searchOpen = true;
        searchField.forceActiveFocus();
    }
    // Closed, it narrows nothing: a search that could not be seen would
    // leave a short list with no reason shown.
    function closeSearch() {
        searchField.text = "";
        root.searchOpen = false;
    }

    // A filter field with its own clear button: the playlist sidebar has
    // one for playlist names and the track list one for its tracks, each
    // over what it narrows (#106). One text used to narrow both, so a
    // playlist's name typed to find it emptied the track list, and an
    // artist typed to find tracks hid the playlist being looked at.
    component FilterField: TextField {
        id: filterField
        property string clearText: "Clear filter"
        property string clearObjectName: ""
        // What a screen reader calls the field: the placeholder is only
        // its description.
        property string accessibleName: placeholderText
        Accessible.name: accessibleName
        rightPadding: filterClearButton.visible ? filterClearButton.width + Theme.tightSpacing : 0
        // As tall as the combo in the header, and on a ground Theme chose:
        // left to the style, a field sat 25 px taller than the combo and
        // square beside its rounded neighbours.
        implicitHeight: Theme.compactControlHeight
        color: Theme.text
        placeholderTextColor: Theme.textMuted
        leftPadding: Theme.tightSpacing
        background: Rectangle {
            radius: Theme.cornerRadius
            color: Theme.surface
            border.color: filterField.activeFocus ? Theme.accent : Theme.border
            border.width: 1
        }

        IconToolButton {
            id: filterClearButton
            objectName: filterField.clearObjectName
            visible: filterField.text.length > 0
            anchors.right: parent.right
            anchors.rightMargin: Theme.scaled(2)
            anchors.verticalCenter: parent.verticalCenter
            implicitWidth: Theme.iconSizeSmall + Theme.scaled(8)
            implicitHeight: Theme.iconSizeSmall + Theme.scaled(8)
            flat: true
            text: filterField.clearText
            iconName: "edit-clear"
            ToolTip.visible: hovered
            ToolTip.text: filterField.clearText
            // The field keeps the keyboard: cleared to type something else.
            onClicked: {
                filterField.forceActiveFocus();
                filterField.text = "";
            }
        }
    }

    header: ToolBar {
        // Every side zeroed so the header's inset is Theme.pageMargin
        // and nothing else. `padding` alone does not do it: styles set
        // horizontalPadding or leftPadding of their own on top of it,
        // 4px under Breeze and 6 under the default style, and that is
        // exactly how far right of the body the breadcrumb used to sit.
        leftPadding: 0
        rightPadding: 0
        topPadding: 0
        bottomPadding: Theme.headerBottomPadding
        // Opaque background override, see AppSettingsPage.qml's header
        // for why (KDE's Breeze style bleeds the window behind Seabass
        // through an unstyled ToolBar).
        background: Rectangle { color: Theme.surface }

        // A ColumnLayout child sized purely by anchors.fill doesn't feed its
        // own implicit size back up to the ToolBar, so without this the
        // ToolBar stays single-row tall and the second row of controls
        // renders past its bottom edge, overlapping the page content below.
        implicitHeight: headerLayout.implicitHeight + 20

        ColumnLayout {
            id: headerLayout
            anchors.fill: parent
            anchors.margins: Theme.pageMargin
            spacing: 8

            RowLayout {
                Layout.fillWidth: true
                spacing: 12
                // The gap a one-row header shows under its crumb (Theme.crumbGap),
                // kept here too, before this header's second row.
                Layout.bottomMargin: Theme.crumbGap - headerLayout.spacing
                BackBreadcrumb {
                    stack: root.StackView.view
                    middleLabel: root.stickLabel
                    title: "Library"
                    backEnabled: !editHost.writing
                    backWhileBackgroundSave: editHost.backgroundSaveRunning
                    onHomeRequested: editHost.requestLeave(() => root.StackView.view.pop(null))
                    onBackRequested: editHost.requestLeave(() => root.StackView.view.pop())
                }
                Item { Layout.fillWidth: true }
                LibrarySourceToggle {
                    current: root.format
                    hasRekordbox: root.hasRekordbox
                    hasEngine: root.hasEngine
                    hasOneLibrary: root.hasOneLibrary
                    // Another library closes the details: not over text
                    // that cannot be staged.
                    onSourceRequested: (value) => {
                        if (root.closeDetails()) {
                            root.format = value;
                        }
                    }
                }
            }

            RowLayout {
                id: headerControlsRow
                Layout.fillWidth: true
                Layout.minimumWidth: 0
                // What the row takes at its natural size. In a window
                // narrower than that the words "Sort by" and "Zoom:" go
                // first, then the search field, the combo and the slider
                // give way: a row that kept its size pushed the library
                // picker above it out of the window as well.
                //
                // Each part is rounded up, as the layout does: added up as
                // they are, a font with fractional widths (a Mac's) put the
                // slider a pixel out of the page.
                readonly property real searchStart: Math.ceil(root.playlistSidebarOpen
                    ? Math.max(browseColumn.x, sidebarButton.iconOnlyWidth + spacing) : sidebarButton.implicitWidth + spacing)
                readonly property real naturalWidth: searchStart + Math.ceil(searchButton.implicitWidth)
                    + (root.searchExpanded ? spacing + Math.ceil(searchField.openWidth) : 0) + 2 * spacing
                    + Math.ceil(sortByLabel.implicitWidth) + spacing + Math.ceil(Theme.compactComboWidth) + spacing
                    + Math.ceil(rowSizeControl.fullWidth)
                readonly property bool tight: naturalWidth > headerLayout.width
                // What is left for the search field once the rest has given
                // all the way.
                readonly property real searchRoom: Math.floor(headerLayout.width) - searchStart - Math.ceil(searchButton.implicitWidth)
                    - 4 * spacing - Math.ceil(sortCombo.leastWidth) - Math.ceil(rowSizeControl.leastWidth)
                spacing: 12
                ToolButton {
                    id: sidebarButton
                    objectName: "playlistSidebarButton"
                    text: root.currentPlaylistLabel
                    icon.source: Theme.iconUrl(root.playlistSidebarOpen ? "sidebar-collapse-left" : "sidebar-expand-left")
                    icon.color: Theme.text
                    // A playlist named wider than the sidebar pane would
                    // push the search button past the track list's left
                    // edge (#106): while the sidebar is open, the button
                    // never gets wider than where the list's column
                    // begins, and the label elides. Closed, the full
                    // name shows.
                    readonly property real iconOnlyWidth: leftPadding + rightPadding + icon.width + spacing
                    Layout.maximumWidth: root.playlistSidebarOpen
                                         ? Math.max(iconOnlyWidth, browseColumn.x - headerControlsRow.spacing)
                                         : Math.ceil(implicitWidth)
                    // Closed, a long name gives way to the window's edge too,
                    // but not to nothing: the rest of the row has room to give.
                    Layout.fillWidth: !root.playlistSidebarOpen
                    Layout.minimumWidth: root.playlistSidebarOpen ? -1 : Math.max(iconOnlyWidth, Math.min(implicitWidth, Theme.scaled(100)))
                    ToolTip.visible: hovered
                    ToolTip.text: root.playlistSidebarOpen ? "Collapse the playlist sidebar" : "Show the playlist sidebar"
                    onClicked: root.playlistSidebarOpen = !root.playlistSidebarOpen
                }
                // The track search, folded into its icon: a field over the
                // list cost every playlist a row, searched or not. Open
                // while it has the keyboard or holds text (root.
                // searchExpanded), so a narrowed list always shows what
                // narrows it. The sidebar's playlists have their own filter
                // (playlistFilterField).
                //
                // It starts at the track list's left edge, not over the
                // sidebar (#106): with the sidebar open that is the pane's
                // width plus the split handle, which is exactly where the
                // list's column (browseColumn) begins, so the margin below
                // follows the sidebar when the handle resizes it. Closed,
                // the column starts at this row's own left line, the margin
                // clamps to zero, and the search sits right after the
                // sidebar button.
                IconToolButton {
                    id: searchButton
                    objectName: "searchButton"
                    Layout.leftMargin: Math.max(0, browseColumn.x - sidebarButton.width - headerControlsRow.spacing)
                    iconName: "edit-find"
                    opacity: root.listToolsOpacity
                    visible: root.listToolsOpacity > 0
                    // Fading out, it takes no click and no key any more.
                    enabled: !root.summaryPageShown
                    text: root.searchExpanded ? "Close the search" : "Search tracks"
                    ToolTip.visible: hovered
                    ToolTip.text: text
                    // By Tab, not by a click: a click that took the
                    // keyboard from the empty field would close it, and
                    // the click itself then open it again.
                    focusPolicy: Qt.TabFocus
                    onClicked: root.searchExpanded ? root.closeSearch() : root.openSearch()
                }
                FilterField {
                    id: searchField
                    objectName: "searchField"
                    // Grows out of the icon and back into it. Shown from the
                    // moment it opens, so it can take the keyboard then, and
                    // until it has closed all the way.
                    // In a page 880 wide with the sidebar open the row takes
                    // some of it back; what is left still holds the whole
                    // hint in every style.
                    readonly property real openWidth: Theme.scaled(310)
                    property real shownWidth: root.searchExpanded ? openWidth : 0
                    Behavior on shownWidth {
                        NumberAnimation { duration: Theme.shortTransitionDuration; easing.type: Easing.OutCubic }
                    }
                    visible: (root.searchExpanded || shownWidth > 0) && root.listToolsOpacity > 0
                    opacity: root.listToolsOpacity
                    enabled: !root.summaryPageShown
                    clip: true
                    Layout.fillWidth: true
                    Layout.preferredWidth: shownWidth
                    Layout.maximumWidth: shownWidth
                    // The whole hint for as long as there is room for it, then
                    // as much as there is: a fixed width here pushed the slider
                    // out of a narrow window with a large font.
                    TextMetrics {
                        id: searchHint
                        font: searchField.font
                        text: searchField.placeholderText
                    }
                    Layout.minimumWidth: Math.min(shownWidth, Math.max(Theme.scaled(40), Math.min(headerControlsRow.searchRoom,
                        Math.ceil(searchHint.advanceWidth) + leftPadding + Theme.tightSpacing)))
                    placeholderText: scanController.hasMyTags ? "Search title, artist, album, genre, tag..."
                                                              : "Search title, artist, album, or genre..."
                    accessibleName: "Search tracks"
                    clearText: "Clear search"
                    clearObjectName: "searchClearButton"
                    // Left empty, or emptied while the keyboard is
                    // elsewhere, it folds away again.
                    onTextChanged: {
                        scanController.search(text);
                        if (!activeFocus && text.length === 0) {
                            root.searchOpen = false;
                        }
                    }
                    onActiveFocusChanged: {
                        if (!activeFocus && text.length === 0) {
                            root.searchOpen = false;
                        }
                    }
                    Keys.onEscapePressed: root.closeSearch()
                }
                Item { Layout.fillWidth: true }
                Label {
                    textFormat: Text.PlainText
                    id: sortByLabel
                    objectName: "sortByLabel"
                    text: "Sort by"
                    opacity: root.listToolsOpacity
                    visible: root.listToolsOpacity > 0 && !headerControlsRow.tight
                }
                // The only way to Artist, which has no column, and the one
                // that says when the list is in Playlist Order (a third
                // header click also goes back to it); the direction is the
                // column headers' (see root.sortField).
                //
                // The template, not the styled ComboBox: every part is drawn
                // below, and a style still runs its own code against the
                // parts it is handed. KDE's desktop ComboBox calls
                // positionToRectangle() on its contentItem, which a Label
                // does not have, and ScanPage failed to load under it.
                T.ComboBox {
                    id: sortCombo
                    objectName: "sortCombo"
                    opacity: root.listToolsOpacity
                    visible: root.listToolsOpacity > 0
                    enabled: !root.summaryPageShown
                    // Wide enough for "Playlist Order" beside the
                    // indicator: the label is elided to whatever is left
                    // after it, and at 140 the longest entry came out as
                    // "Playlis...".
                    Layout.preferredWidth: Theme.compactComboWidth
                    Layout.fillWidth: true
                    readonly property real leastWidth: Theme.scaled(90)
                    Layout.minimumWidth: leastWidth
                    Layout.maximumWidth: Theme.compactComboWidth
                    implicitWidth: Theme.compactComboWidth
                    // As tall as the library picker above it.
                    implicitHeight: Theme.compactControlHeight
                    textRole: "text"
                    valueRole: "value"
                    model: root.sortOptions
                    currentIndex: root.sortOptions.findIndex(option => option.value === root.sortField)
                    onActivated: (index) => root.sortByField(root.sortOptions[index].value)

                    // Background, popup and rows drawn here rather than
                    // left to the active style, for the reason
                    // LibrarySourceToggle already records: what the style
                    // draws comes from the PLATFORM's palette, while every
                    // colour in this app comes from Theme, which is dark
                    // unless the user asked for the system one. Where the
                    // two disagree the text lands on a ground Theme never
                    // chose -- here the open list's entries came out
                    // unreadable, dark on dark. The other combo on this
                    // very row was fixed this way; this one had simply
                    // never been given the same treatment.
                    // The same arrow the library picker beside it uses,
                    // rather than the style's: Basic draws a pair of
                    // chevrons, so the two combos on one row pointed at
                    // different things.
                    indicator: SeabassIcon {
                        x: sortCombo.width - width - 8
                        y: Theme.snap(sortCombo.topPadding + (sortCombo.availableHeight - height) / 2)
                        iconName: "arrow-down"
                        size: Theme.iconSizeSmall * 0.5
                        color: Theme.textMuted
                    }
                    background: Rectangle {
                        radius: Theme.cornerRadius
                        color: sortCombo.hovered ? Theme.rowHover : Theme.surface
                        border.color: Theme.border
                        border.width: 1
                    }
                    contentItem: Label {
                        textFormat: Text.PlainText
                        text: sortCombo.displayText
                        color: Theme.text
                        verticalAlignment: Text.AlignVCenter
                        elide: Text.ElideRight
                        leftPadding: 8
                        rightPadding: sortCombo.indicator ? sortCombo.indicator.width + 4 : 8
                    }
                    popup: Popup {
                        y: sortCombo.height
                        width: sortCombo.width
                        implicitHeight: Math.min(contentItem.implicitHeight + 2, 320)
                        // Every side named: FluentWinUI3, the Windows style, gives a Popup
                        // 16 on each side itself, which `padding` alone does not reach (#230).
                        padding: 1
                        topPadding: 1
                        bottomPadding: 1
                        leftPadding: 1
                        rightPadding: 1
                        background: Rectangle {
                            radius: Theme.cornerRadius
                            color: Theme.surface
                            border.color: Theme.border
                            border.width: 1
                        }
                        contentItem: ListView {
                            clip: true
                            implicitHeight: contentHeight
                            model: sortCombo.delegateModel
                            currentIndex: sortCombo.highlightedIndex
                            ScrollIndicator.vertical: ScrollIndicator {}
                        }
                    }
                    delegate: ItemDelegate {
                        id: sortEntry
                        required property int index
                        required property var modelData
                        width: ListView.view ? ListView.view.width : sortCombo.width
                        height: Theme.compactControlHeight
                        highlighted: sortCombo.highlightedIndex === index
                        background: Rectangle {
                            color: sortEntry.highlighted
                                   ? Theme.rowPressed
                                   : (sortEntry.hovered ? Theme.rowHover : Theme.surface)
                        }
                        contentItem: Label {
                            textFormat: Text.PlainText
                            text: sortEntry.modelData.text
                            color: Theme.text
                            verticalAlignment: Text.AlignVCenter
                            elide: Text.ElideRight
                            leftPadding: 8
                        }
                    }
                }
                // The track rows' size: "Zoom:" and the slider (RowSizeSlider).
                RowSizeSlider {
                    id: rowSizeControl
                    objectName: "rowSizeControl"
                    labelShown: !headerControlsRow.tight
                    Layout.maximumWidth: implicitWidth
                    opacity: root.listToolsOpacity
                    visible: root.listToolsOpacity > 0
                    enabled: !root.summaryPageShown
                    stop: root.rowSizeStop
                    lastStop: root.lastRowSizeStop
                    onStopWanted: wanted => root.setRowSizeStop(wanted)
                }
            }
        }
    }

    // A failed read is said in a dialog, not in a line over the list.
    // Refused by the system (macOS, until Seabass may read removable
    // volumes): how to allow it, with the file underneath. Anything
    // else: the reader's own words. When this page never had a list,
    // closing it goes back the way every exit does (editHost), and only
    // while the page is on top: an empty page has nothing to offer. A
    // failure after a list was up (its cues, a rescan, another format)
    // leaves the page where it is.
    property bool everListed: false
    SeabassDialog {
        id: scanErrorDialog
        objectName: "scanErrorDialog"
        severity: SeabassDialog.Error
        closePolicy: Popup.CloseOnEscape
        // A library whose database version this Seabass does not read: said
        // in Seabass's own words. Only when it is newer than Seabass reads
        // is there a way to look for a newer Seabass.
        readonly property bool unsupported: scanController.unsupportedSchema.length > 0
        // What the check said, once it was asked for.
        property bool checkAsked: false
        readonly property bool newerThanSeabass: unsupported && scanController.unsupportedSchemaNewer
        // With a checker the button is the way on; without one the words say it.
        readonly property bool offersCheck: newerThanSeabass && root.updateChecker !== null
        title: unsupported ? scanController.unsupportedSchemaTitle
                           : scanController.accessDenied ? "Not allowed to read this library" : "Cannot read this library"
        headline: scanController.accessDenied ? LibraryAccess.deniedHeadline + " " + LibraryAccess.deniedAdvice
                                              : (newerThanSeabass && !offersCheck)
                                                ? scanController.errorMessage + " " + scanController.unsupportedSchemaAdvice
                                                : scanController.errorMessage
        detailText: scanController.accessDenied ? scanController.errorMessage
                    : (unsupported && checkAsked && root.updateChecker !== null) ? root.updateChecker.message : ""
        onOpened: checkAsked = false
        footer: DialogButtonBox {
            Button {
                objectName: "openPrivacySettingsButton"
                visible: scanController.accessDenied && LibraryAccess.privacySettingsUrl.length > 0
                text: "Open Privacy Settings"
                DialogButtonBox.buttonRole: DialogButtonBox.ActionRole
                onClicked: Qt.openUrlExternally(LibraryAccess.privacySettingsUrl)
            }
            Button {
                objectName: "checkForNewVersionButton"
                visible: scanErrorDialog.offersCheck
                enabled: root.updateChecker === null || root.updateChecker.state !== "checking"
                highlighted: true
                text: "Check for updates"
                DialogButtonBox.buttonRole: DialogButtonBox.ActionRole
                onClicked: {
                    scanErrorDialog.checkAsked = true;
                    root.updateChecker.checkNow();
                }
            }
            Button {
                objectName: "getNewVersionButton"
                visible: scanErrorDialog.newerThanSeabass
                         && root.updateChecker !== null && root.updateChecker.state === "updateAvailable"
                text: "Get It"
                DialogButtonBox.buttonRole: DialogButtonBox.ActionRole
                onClicked: Qt.openUrlExternally(root.updateChecker.downloadPage)
            }
            Button {
                objectName: "scanErrorOkButton"
                text: scanErrorDialog.offersCheck ? "Cancel" : "OK"
                highlighted: !scanErrorDialog.offersCheck
                DialogButtonBox.buttonRole: scanErrorDialog.offersCheck ? DialogButtonBox.RejectRole : DialogButtonBox.AcceptRole
            }
        }
        onClosed: {
            checkAsked = false;
            const stack = root.StackView.view;
            if (!root.everListed && stack && stack.currentItem === root) {
                editHost.requestLeave(() => stack.pop());
            }
        }
    }
    Connections {
        target: scanController
        function onErrorMessageChanged() {
            if (scanController.errorMessage.length > 0) {
                root.releaseLandedRows();
                scanErrorDialog.open();
            }
        }
        function onTracksPublished(cuesLanded) {
            root.everListed = true;
            if (!cuesLanded) {
                root.releaseLandedRows();
            }
        }
    }

    RowLayout {
        anchors.fill: parent
        // The header's inset, so the list starts on the same left line
        // as the breadcrumb and the sidebar button above it.
        anchors.leftMargin: Theme.pageMargin
        anchors.rightMargin: Theme.pageMargin
        spacing: 0

        // Right pane (tracks) and the Matching panel share a
        // SplitView so their relative widths are user-resizable via a
        // drag handle -- previously a fixed root.width-derived split,
        // which is exactly what let the panel's own content end up wider
        // than what was actually available on a narrower window.
        SplitView {
            objectName: "browseSplit"
            Layout.fillWidth: true
            Layout.fillHeight: true
            orientation: Qt.Horizontal
            onResizingChanged: {
                if (!resizing) {
                    root.keepDraggedWidths();
                }
            }

            handle: Rectangle {
                objectName: "splitHandle"
                implicitWidth: 4
                // An open import or save panel reaches across the handle,
                // which is drawn over the panes: the line would cut it.
                color: importProgress.expanded || keepProgress.expanded ? "transparent"
                    : SplitHandle.pressed || SplitHandle.hovered ? Theme.accent : Theme.borderSubtle
            }

        // Playlists sidebar -- a real, resizable SplitView pane instead of
        // the off-canvas Drawer this replaced: collapsible via the header's
        // own pill button rather than an overlay you have to close before
        // doing anything else.
        Pane {
            id: playlistSidebar
            objectName: "playlistSidebar"
            visible: root.playlistSidebarOpen
            SplitView.preferredWidth: root.playlistsWidth
            SplitView.minimumWidth: 160
            padding: 0
            // The open import panel is wider than this pane, over the
            // tracks beside it.
            z: importProgress.expanded || keepProgress.expanded ? 1 : 0

            // Open, an import's or a save's panel is at least a third of
            // the page wide, over the tracks, and about 40% of it high:
            // every run starts that way, hard to miss, and is minimised to
            // the strip under the playlists by hand (#207) or by the other
            // one opening. It is one size for the whole run, never that of
            // the lines in it at the moment: an import's has room from the
            // start for its four steps and the eight files it can have in
            // hand at once (analysisJobsFor()), so they do not scroll where
            // the window is high enough. It leaves the playlists some room.
            function panelWidth(expanded) {
                return expanded ? Math.max(availableWidth, Math.min(Math.max(Theme.scaled(460), root.width / 3),
                                                                    root.width - 2 * Theme.pageMargin))
                                : availableWidth;
            }
            // How much of the tracks' foot an open panel reaches over, from
            // the bottom up (with the other one's strip under it): the list
            // has that much room to scroll its last rows clear of it.
            readonly property real coveredByPanel: {
                const shown = [importProgress, keepProgress].filter((panel) => panel.visible);
                return shown.some((panel) => panel.expanded) ? shown.reduce((sum, panel) => sum + panel.height, 0) : 0;
            }
            function panelHeight(item, other) {
                if (!item.expanded) {
                    return item.implicitHeight;
                }
                const under = other.visible && !other.expanded ? other.implicitHeight : 0;
                // Three playlists stay in sight, below "Artists" and "Albums":
                // tracks are dragged to them during a run too. In a low
                // window two of them make room for the steps and one line of
                // what is in hand; the first stays, and the panel gives way.
                const list = playlistSidebarList.usableHeight;
                const spare = availableHeight - under - playlistSidebarList.y - item.heightForLines(4 + 1);
                const room = availableHeight - under - Math.max(Theme.scaled(100), playlistSidebarList.y
                    + Math.max(list - 2 * playlistSidebarList.rowHeight, Math.min(list, spare)));
                // Nothing to list, as while a save copies: no empty room.
                if (item.compact) {
                    return Math.max(0, Math.min(room, item.compactHeight));
                }
                return Math.max(0, Math.min(room, Math.max(item.openHeight, root.height * 0.4)));
            }

            // Save as FLAC of this stick's recordings, as the Recordings
            // page shows it: above the import's strip when both run. With
            // Experimental off too, on purpose and as that page does: a
            // save under way can still be followed and cancelled, and what
            // ended closed; nothing new is offered (no row, no menu).
            KeepRecordingProgress {
                id: keepProgress
                objectName: "keepProgress"
                anchors.left: parent.left
                anchors.bottom: importProgress.visible ? importProgress.top : parent.bottom
                width: playlistSidebar.panelWidth(expanded)
                height: playlistSidebar.panelHeight(keepProgress, importProgress)
                onExpandedChanged: {
                    if (expanded && importProgress.expanded) {
                        importProgress.minimise();
                    }
                }
                opensOnStart: true
                keepController: root.keepController
                stickRoot: scanController.recordingsRoot
                focusFallback: root
            }

            // The import being prepared, out of the way under the list.
            PassiveProgress {
                id: importProgress
                objectName: "importProgress"
                anchors.left: parent.left
                anchors.bottom: parent.bottom
                openHeight: Math.max(Theme.scaled(280), heightForLines(4 + 8))
                // Open, it has the width to show a file's name whole,
                // however narrow the sidebar is.
                width: playlistSidebar.panelWidth(expanded)
                height: playlistSidebar.panelHeight(importProgress, keepProgress)
                onExpandedChanged: {
                    if (expanded && keepProgress.expanded) {
                        keepProgress.minimise();
                    }
                }
                opensOnStart: true
                // The copy of a background save, then its end for a moment.
                readonly property bool copying: root.copyingToStick
                readonly property bool copyDone: !copying && root.copyDoneText.length > 0
                // Not readonly: tests put a session of their own here.
                property var writeSession: editHost.session
                // A pulled stick (#229) or a warning while copying is news:
                // the panel opens to say it.
                // Or another program holds a library file open and the save
                // waits for it (#271).
                readonly property string copyNotice: copying && writeSession !== null ? writeSession.writeNotice ?? "" : ""
                readonly property bool copyNeedsLook: copying && writeSession !== null
                    && (writeSession.stickPresent === false || copyNotice.length > 0)
                onCopyNeedsLookChanged: {
                    if (copyNeedsLook) {
                        importProgress.open();
                    }
                }
                // Offers waiting their turn (the queue), and whether it
                // stopped at a copy or an offer that did not go through.
                readonly property var queue: root.trackImportController.queue ?? []
                readonly property bool queuePaused: root.trackImportController.queuePaused === true
                // Nothing runs, only the queue waits: for the Save of what
                // is staged, or to be started again.
                readonly property bool queueOnly: queue.length > 0 && !copying && !copyDone
                    && root.trackImportController.busy !== true && !copyingAhead
                waiting: queue.map(queued => ({
                    key: String(queued.id),
                    text: queued.playlist.length > 0 ? qsTr("%1, into \"%2\"").arg(queued.name).arg(queued.playlist)
                                                     : queued.name}))
                onWaitingDropped: (key) => root.trackImportController.dropQueued(Number(key))
                // Import now: the tracks go onto the stick while they are
                // analysed, and are saved as soon as that is done.
                readonly property bool canImportNow: root.trackImportController.canImportNow === true
                readonly property bool copyingAhead: root.trackImportController.copyingAhead === true
                // Analysed: the copy ends and its tracks are written out to
                // the stick, before the save that takes them shows its own.
                readonly property bool aheadEnding: copyingAhead && root.trackImportController.busy !== true
                    && !copying && !copyDone
                actions: queuePaused ? [{key: "resumeQueue", text: qsTr("Start again")}]
                    : canImportNow ? [{key: "importNow",
                                       text: (root.trackImportController.importNowCount ?? 0) === 1
                                           ? qsTr("Import 1 track")
                                           : qsTr("Import %n tracks", "", root.trackImportController.importNowCount ?? 0)}]
                    : []
                onActionTriggered: (key) => {
                    if (key === "resumeQueue") {
                        root.trackImportController.resumeQueue();
                    } else if (key === "importNow") {
                        root.trackImportController.importNow();
                    }
                }
                // Not while the save waits to put the stick back: that has
                // to finish.
                cancellable: !copyDone && !queueOnly
                    && !(copying && writeSession !== null && writeSession.waitingToPutBack === true)
                readonly property string step: root.trackImportController.progressStep ?? ""
                // Analyse again reads the stick and analyses; it has no files
                // to read in or plan to check. For a playlist, or for the
                // whole library ("All tracks").
                readonly property string reanalysing: root.trackImportController.reanalysingPlaylist ?? ""
                // One track's, from its row's menu: its file's name.
                readonly property string reanalysingTrack: root.trackImportController.reanalysingTrack ?? ""
                readonly property bool reanalysis: reanalysing.length > 0 || reanalysingTrack.length > 0
                    || root.trackImportController.reanalysingAllTracks === true
                readonly property var stepKeys: reanalysis ? ["stick", "analysis"]
                                                           : ["stick", "files", "check", "analysis"]
                readonly property int stepIndex: stepKeys.indexOf(step)
                readonly property bool looking: root.lookingForPlaylists
                running: root.trackImportController.busy === true || copying || copyDone || queue.length > 0
                    || copyingAhead || looking
                // One bar for the whole run (progressFraction); the steps'
                // own counts are in the panel. Until the work is counted
                // (the stick read, the folders walked) how far it is cannot
                // be told: the busy look. A copy's bar is the save's own.
                // Only the queue waiting: for how long cannot be told,
                // so the busy look rather than a bar that stands at 0.
                done: copyDone ? 1
                    : looking || queueOnly ? 0
                    : aheadEnding ? root.trackImportController.aheadOnStick ?? 0
                    : copying ? (writeSession !== null ? writeSession.writeCurrent : 0)
                    : root.trackImportController.progressFraction ?? 0
                total: copyDone ? 1
                    : looking || queueOnly ? 0
                    : aheadEnding ? root.trackImportController.aheadTotal ?? 0
                    : copying ? (writeSession !== null ? writeSession.writeTotal : 0)
                    : root.trackImportController.progressPlanned === true ? 1 : 0
                // The keyboard back where it was when the run ends on it.
                focusFallback: root
                readonly property int stepDone: root.trackImportController.progressDone ?? 0
                readonly property int stepTotal: root.trackImportController.progressTotal ?? 0
                // Each step's count as it last had one, so the steps done
                // keep theirs in the panel. Read from the controller itself:
                // the step and its count change at once.
                property var stepTotals: ({})
                onStepTotalChanged: {
                    const now = root.trackImportController.progressStep ?? "";
                    const total = root.trackImportController.progressTotal ?? 0;
                    if (now.length > 0 && total > 0) {
                        const totals = Object.assign({}, importProgress.stepTotals);
                        totals[now] = total;
                        importProgress.stepTotals = totals;
                    }
                }
                onRunningChanged: {
                    if (!running) {
                        importProgress.stepTotals = ({});
                    }
                }
                readonly property string lastFile: root.trackImportController.progressFile ?? ""
                detail: copying || copyDone || queueOnly || aheadEnding || looking ? ""
                    : step === "analysis" && lastFile.length > 0 ? qsTr("Last done: %1").arg(lastFile) : ""
                activity: copying || copyDone || queueOnly || aheadEnding || looking ? [] : (root.trackImportController.progressFiles ?? []).map(
                    file => step === "analysis" ? qsTr("Analysing %1").arg(file) : qsTr("Reading %1").arg(file))
                note: looking ? qsTr("Nothing is imported until you choose.")
                    : copyNotice.length > 0 ? copyNotice
                    : copying ? qsTr("Do not remove the stick until the copy is done. Edits wait until then.")
                    : copyDone ? ""
                    : aheadEnding ? ((root.trackImportController.aheadTotal ?? 0) === 1
                                         ? qsTr("%1 of 1 track copied to the stick. It is saved in a moment. Do not "
                                                + "remove the stick until then.")
                                               .arg(root.trackImportController.aheadOnStick ?? 0)
                                         : qsTr("%1 of %n tracks copied to the stick. They are saved in a moment. Do not "
                                                + "remove the stick until then.", "",
                                                root.trackImportController.aheadTotal ?? 0)
                                               .arg(root.trackImportController.aheadOnStick ?? 0))
                    // Save pressed during the analysis: answered here, or it
                    // looks as if it did nothing.
                    : copyingAhead && root.trackImportController.aheadSaveAsked === true
                    ? ((root.trackImportController.aheadTotal ?? 0) === 1
                           ? qsTr("%1 of 1 track copied to the stick. You pressed Save: it runs as soon as the "
                                  + "analysis is done, with this track. Do not remove the stick until then.")
                                 .arg(root.trackImportController.aheadOnStick ?? 0)
                           : qsTr("%1 of %n tracks copied to the stick. You pressed Save: it runs as soon as the "
                                  + "analysis is done, with these tracks. Do not remove the stick until then.", "",
                                  root.trackImportController.aheadTotal ?? 0)
                                 .arg(root.trackImportController.aheadOnStick ?? 0))
                    : copyingAhead ? ((root.trackImportController.aheadTotal ?? 0) === 1
                                          ? qsTr("%1 of 1 track copied to the stick. It is saved as soon as the analysis "
                                                 + "is done. Do not remove the stick until then.")
                                                .arg(root.trackImportController.aheadOnStick ?? 0)
                                          : qsTr("%1 of %n tracks copied to the stick. They are saved as soon as the "
                                                 + "analysis is done. Do not remove the stick until then.", "",
                                                 root.trackImportController.aheadTotal ?? 0)
                                                .arg(root.trackImportController.aheadOnStick ?? 0))
                    : qsTr("Nothing is written until you save.")
                summary: looking ? qsTr("Looking for playlists in the folder")
                    : copying ? root.trackImportController.copyText ?? ""
                    : copyDone ? root.copyDoneText
                    : aheadEnding ? qsTr("Import: saving the tracks copied to the stick")
                    : queueOnly ? (queuePaused ? qsTr("The queue stopped: %1 waiting").arg(queue.length)
                                   : root.trackImportController.queueWaitsForResult === true
                                   ? qsTr("The next import starts when the last one's result is closed: %1 waiting").arg(queue.length)
                                   : qsTr("The next import starts after Save: %1 waiting").arg(queue.length))
                    : reanalysis
                    ? (reanalysingTrack.length > 0 ? qsTr("Analysing \"%1\" again").arg(reanalysingTrack)
                    : reanalysing.length > 0
                        ? (step === "analysis" && stepTotal > 0
                            ? qsTr("Analysing the tracks of \"%1\" again: track %2 of %3").arg(reanalysing)
                                .arg(Math.min(stepTotal, stepDone + 1)).arg(stepTotal)
                            : qsTr("Analysing the tracks of \"%1\" again").arg(reanalysing))
                        : (step === "analysis" && stepTotal > 0
                            ? qsTr("Analysing all the tracks again: track %1 of %2")
                                .arg(Math.min(stepTotal, stepDone + 1)).arg(stepTotal)
                            : qsTr("Analysing all the tracks again")))
                    : step === "files" && stepTotal > 0 ? qsTr("Import: reading file %1 of %2").arg(Math.min(stepTotal, stepDone + 1)).arg(stepTotal)
                    : step === "analysis" && stepTotal > 0
                        ? qsTr("Import: analysing track %1 of %2").arg(Math.min(stepTotal, stepDone + 1)).arg(stepTotal)
                    : step === "check" && stepTotal > 0
                        ? qsTr("Import: reading cover %1 of %2").arg(Math.min(stepTotal, stepDone + 1)).arg(stepTotal)
                    : step === "check" ? qsTr("Import: checking against the stick")
                    : qsTr("Import: reading the stick")
                steps: copying || copyDone || queueOnly || aheadEnding || looking ? [] : (reanalysis ? [qsTr("Read the stick"), qsTr("Analyse the tracks")]
                        : [qsTr("Read the stick"), qsTr("Read the files"), qsTr("Check against the stick"),
                           qsTr("Analyse the tracks")]).map((label, index) => ({
                            label: label,
                            count: index === importProgress.stepIndex && importProgress.stepTotal > 0
                                ? qsTr("%1 of %2 done").arg(importProgress.stepDone).arg(importProgress.stepTotal)
                                : index < importProgress.stepIndex && (importProgress.stepTotals[importProgress.stepKeys[index]] ?? 0) > 0
                                ? qsTr("%1 of %2 done").arg(importProgress.stepTotals[importProgress.stepKeys[index]])
                                    .arg(importProgress.stepTotals[importProgress.stepKeys[index]])
                                : "",
                            state: index < importProgress.stepIndex ? "done" : index === importProgress.stepIndex ? "now" : "later"
                        }))
                onCancelRequested: {
                    if (looking) {
                        root.stopPlaylistLook();
                    } else if (copying) {
                        root.trackImportController.cancelCopy();
                    } else {
                        root.trackImportController.cancel();
                    }
                }
            }
            ColumnLayout {
                anchors.top: parent.top
                anchors.left: parent.left
                anchors.right: parent.right
                anchors.bottom: keepProgress.visible ? keepProgress.top
                    : importProgress.visible ? importProgress.top : parent.bottom
                spacing: 0
                // Never over the panel, however little room there is.
                clip: true

                // Narrows the playlists, artists and albums below by name, and
                // nothing else: the
                // track list keeps its own search (searchField).
                FilterField {
                    id: playlistFilterField
                    objectName: "playlistFilterField"
                    Layout.fillWidth: true
                    Layout.rightMargin: Theme.tightSpacing
                    Layout.topMargin: Theme.tightSpacing
                    Layout.bottomMargin: Theme.tightSpacing
                    placeholderText: "Filter this list..."
                    accessibleName: scanController.hasMyTags ? "Filter playlists, artists, albums and tags"
                                                             : "Filter playlists, artists and albums"
                    clearText: "Clear playlist filter"
                    clearObjectName: "playlistFilterClearButton"
                }

                // The last scan read the tracks but not the playlists (a
                // database that would not open, say): said where the
                // playlists would be, instead of the list just showing
                // none (#159).
                IconLabel {
                    objectName: "playlistsUnreadableNotice"
                    visible: scanController.playlistsUnreadable
                    Layout.fillWidth: true
                    Layout.leftMargin: Theme.tightSpacing
                    Layout.rightMargin: Theme.tightSpacing
                    Layout.bottomMargin: Theme.tightSpacing
                    iconName: "dialog-warning"
                    color: Theme.conflictText
                    wrapMode: Text.WordWrap
                    // Of a list below only when there is one (#508).
                    text: scanController.playlistTreeRows.length > 0
                        ? qsTr("The playlists could not be read: %1. The list below may be incomplete.")
                            .arg(scanController.playlistReadError)
                        : qsTr("The playlists could not be read: %1.").arg(scanController.playlistReadError)
                }

                // Track entries of a damaged export.pdb the read left out
                // (#508): counted, with what to do.
                IconLabel {
                    objectName: "tracksLeftOutNotice"
                    visible: scanController.tracksLeftOutNote.length > 0
                    Layout.fillWidth: true
                    Layout.leftMargin: Theme.tightSpacing
                    Layout.rightMargin: Theme.tightSpacing
                    Layout.bottomMargin: Theme.tightSpacing
                    iconName: "dialog-warning"
                    color: Theme.conflictText
                    wrapMode: Text.WordWrap
                    text: scanController.tracksLeftOutNote
                }

                // Tracks whose artist, album or key export.pdb could not
                // read (#506): counted where the other reading notes are.
                IconLabel {
                    objectName: "namesUnreadNotice"
                    visible: scanController.namesUnreadNote.length > 0
                    Layout.fillWidth: true
                    Layout.leftMargin: Theme.tightSpacing
                    Layout.rightMargin: Theme.tightSpacing
                    Layout.bottomMargin: Theme.tightSpacing
                    iconName: "dialog-warning"
                    color: Theme.conflictText
                    wrapMode: Text.WordWrap
                    text: scanController.namesUnreadNote
                }

                // My Tags that did not read (#369): said here, once, and
                // not as a warning, since nothing else is amiss.
                IconLabel {
                    objectName: "myTagsUnreadNotice"
                    visible: scanController.myTagsUnreadNote.length > 0
                    Layout.fillWidth: true
                    Layout.leftMargin: Theme.tightSpacing
                    Layout.rightMargin: Theme.tightSpacing
                    Layout.bottomMargin: Theme.tightSpacing
                    color: Theme.textMuted
                    wrapMode: Text.WordWrap
                    text: scanController.myTagsUnreadNote
                }

                PlaylistListView {
                    id: playlistSidebarList
                    objectName: "playlistList"
                    Layout.fillWidth: true
                    Layout.fillHeight: true
                    bottomMargin: Theme.pageEndCushion
                    scanController: scanController
                    searchQuery: playlistFilterField.text
                    selectedIndex: root.selectedPlaylistIndex
                    onPlaylistPicked: (index, name) => root.selectPlaylist(index, name)
                    fixedRows: root.sidebarFixedRows
                    shownFixedRow: root.showingRecordings ? "recordings" : root.shownPlaylist.length === 0 && !root.folderShown
                        && !root.viewShown ? "all" : ""
                    shownFolder: root.shownFolder
                    shownView: root.shownView
                    onViewPicked: key => root.showViewOrAll(key)
                    // One reading of the phase: between two, the drag seems over.
                    tracksDragged: trackDrag.phase === "dragging" || trackDrag.phase === "confirming"
                    onFolderPicked: (path, playlists) => root.showFolder(path, playlists)
                    onPlaylistPageRequested: (index, name) => root.showPlaylistPage(index, name)
                    onFolderPageRequested: (path, playlists) => root.showFolder(path, playlists)
                    onFixedRowPicked: kind => {
                        if (kind === "recordings") {
                            root.showOwnRecordings();
                        }
                    }
                    isPendingDelete: name => root.playlistEditController.isPlaylistStaged(name)
                    isFolderPendingDelete: path => ("isFolderDeleteStaged" in root.playlistEditController)
                        && root.playlistEditController.isFolderDeleteStaged(root.folderTitles(path).join("/"))
                    isMadeWhereMissing: name => ("isMadeWhereMissing" in root.playlistEditController)
                        && root.playlistEditController.isMadeWhereMissing(name) === true
                    isRenamed: name => ("isRenameStaged" in root.playlistEditController)
                        && root.playlistEditController.isRenameStaged(name)
                    isEdited: name => (("isPlaylistEdited" in root.playlistEditController)
                            && root.playlistEditController.isPlaylistEdited(name))
                        || root.trackImportController.trackCountChange(name) > 0
                    // "All tracks" grows by the new tracks it lists.
                    // Read for the binding: the count is the shown library's.
                    trackCountChange: name => (("trackCountChange" in root.playlistEditController)
                            && root.playlistEditController.libraryShown !== null
                            ? root.playlistEditController.trackCountChange(name) : 0)
                        + (name.length === 0 ? scanController.importNewTrackCount
                                             : root.trackImportController.trackCountChange(name))
                    pendingRevision: root.playlistEditController.pendingRevision + root.trackImportController.pendingRevision
                    fileDropsEnabled: root.trackImportEnabled
                    onFilesDropped: (name, urls, treeIndex) => root.importFiles(
                        urls, name, false, -1, name.length > 0 ? root.playlistTitles(name, treeIndex) : undefined)
                    onFilesDroppedForNew: urls => root.importIntoNewPlaylist(urls)
                    onTrackDroppedForNew: root.trackDroppedOnNewPlaylistRow()
                    onPlaylistContextRequested: (name, row) => root.openPlaylistMenu(name, row)
                    onFolderContextRequested: (path, name, playlists, row) => root.openFolderMenu(path, name, playlists, row)
                    onViewContextRequested: (key, row) => root.openViewMenu(key, row)
                    onFixedRowContextRequested: (kind, row) => {
                        if (kind === "recordings") {
                            root.openOwnRecordingsMenu(row);
                        } else if (kind === "all") {
                            root.openAllTracksMenu(row);
                        }
                    }
                    canCreate: true
                    newPlaylists: root.newPlaylistNames
                    shownPlaylist: root.shownPlaylist
                    keyNotation: root.appSettingsController.keyNotation
                    onNewPlaylistPicked: name => root.selectPlaylist(-1, name)
                    onCreateRequested: root.openCreatePlaylistDialog()
                    onNewFolderRequested: root.openNewFolderDialog()
                    onNewFolderDropRequested: (titles, parentTitles) => root.openNewFolderDialogForMove(titles,
                                                                                                         parentTitles)
                    // Dragging a row onto a folder or between rows stages a
                    // move; the controller's refusal is shown like any other
                    // playlist edit's (playlistEditMessage).
                    treeDragEnabled: ("movePlaylist" in root.playlistEditController)
                    treeEdits: root.playlistEditController.pendingRevision >= 0
                        && ("stagedTreeEdits" in root.playlistEditController)
                        ? root.playlistEditController.stagedTreeEdits() : []
                    madeAsFolder: name => ("madeAsFolder" in root.playlistEditController)
                        && root.playlistEditController.madeAsFolder(name) === true
                    onTreeMoveRequested: (titles, parentTitles, beforeSibling) => root.playlistEditController.movePlaylist(
                        root.rekordboxPath, root.enginePath, titles, parentTitles, beforeSibling)
                    // A drop within a folder puts it in the order shown in
                    // every library on the stick (#384); between rows of
                    // another folder, the move and that folder's order.
                    onTreeOrderRequested: (parentTitles, orderTitles, draggedTitle) => {
                        if ("reorderPlaylists" in root.playlistEditController) {
                            root.playlistEditController.reorderPlaylists(root.rekordboxPath, root.enginePath,
                                                                         parentTitles, orderTitles, draggedTitle);
                        }
                    }
                    onTreeMoveInOrderRequested: (titles, parentTitles, orderTitles) => {
                        if ("movePlaylistInOrder" in root.playlistEditController) {
                            root.playlistEditController.movePlaylistInOrder(root.rekordboxPath, root.enginePath,
                                                                            titles, parentTitles, orderTitles);
                        }
                    }
                    // A dragged track is dropped on a playlist row; the card
                    // then asks what to do (TrackDragItem).
                    trackDropsEnabled: true
                    // The playlist shown takes no drop of a track that is in it
                    // (a Browse row of it), and is a target like any other for
                    // one that is not (a Matching result).
                    droppedTrackPlaylists: root.draggedTrack && root.draggedTrack.playlistNames
                        ? root.draggedTrack.playlistNames : []
                    heldDropTarget: trackDrag.confirming ? trackDrag.targetPlaylist : ""
                    onTrackDropped: name => trackDrag.dropOn(name, root.dropSourceFor(name))
                    onSpringLoaded: name => root.springLoad(name)
                    // No summary over the rows while a track is dragged onto
                    // them, or while the card asks what the drop should do.
                    summariesEnabled: !root.dragging && !trackDrag.confirming

                    // The fixed rows stay at the top whatever the filter, so
                    // only they left means no name matched.
                    EmptyState {
                        objectName: "playlistFilterEmptyState"
                        // Over the list, not in its content, which is only as
                        // tall as its few rows.
                        parent: playlistSidebarList
                        visible: playlistFilterField.text.length > 0
                            && playlistSidebarList.count <= playlistSidebarList.fixedRowCount
                        iconName: "edit-find"
                        text: scanController.hasMyTags ? "No playlist, artist, album or tag matches."
                                                       : "No playlist, artist or album matches."
                    }
                }
            }
        }

        ColumnLayout {
            id: browseColumn
            SplitView.fillWidth: true
            spacing: 0

            // A folder's list cannot be changed, nor an artist's or an
            // album's: said by a badge over the header, with the why in its
            // tooltip.
            RowLayout {
                Layout.fillWidth: true
                Layout.leftMargin: root.trackRowInset
                Layout.rightMargin: root.trackRowInset
                Layout.topMargin: visible ? 4 : 0
                visible: root.folderListShown || root.viewShown
                Rectangle {
                    id: folderReadOnlyBadge
                    objectName: "folderReadOnlyBadge"
                    readonly property string tipText: root.viewShown ? (root.viewInfo.readOnlyText ?? "") : root.folderReadOnlyText
                    implicitWidth: badgeLabel.implicitWidth + 2 * Theme.rowSpacing
                    implicitHeight: badgeLabel.implicitHeight + Theme.tightSpacing
                    radius: height / 2
                    color: Theme.surface
                    border.color: Theme.border
                    border.width: 1
                    Label {
                        textFormat: Text.PlainText
                        id: badgeLabel
                        objectName: "folderReadOnlyBadgeText"
                        anchors.centerIn: parent
                        text: qsTr("Read only")
                        color: Theme.textMuted
                        font.pointSize: Theme.fontSmall
                    }
                    HoverHandler { id: badgeHover }
                    ToolTip.visible: badgeHover.hovered
                    ToolTip.text: folderReadOnlyBadge.tipText
                }
                Item { Layout.fillWidth: true }
            }

            // What the sidebar says of My Tags that did not read, here while
            // it is closed.
            IconLabel {
                objectName: "myTagsUnreadListNotice"
                visible: !root.playlistSidebarOpen && !root.summaryPageShown && !root.showingRecordings
                    && scanController.myTagsUnreadNote.length > 0
                Layout.fillWidth: true
                Layout.leftMargin: root.trackRowInset
                Layout.rightMargin: root.trackRowInset
                Layout.topMargin: Theme.tightSpacing
                color: Theme.textMuted
                wrapMode: Text.WordWrap
                text: scanController.myTagsUnreadNote
            }

            // A tag that was chosen and is no more.
            IconLabel {
                objectName: "myTagsGoneNotice"
                visible: root.myTagsGoneNote.length > 0 && root.myTagsGoneList === root.listShown && !root.summaryPageShown
                Layout.fillWidth: true
                Layout.leftMargin: root.trackRowInset
                Layout.rightMargin: root.trackRowInset
                Layout.topMargin: Theme.tightSpacing
                color: Theme.textMuted
                wrapMode: Text.WordWrap
                text: root.myTagsGoneNote
            }

            // The My Tags the list is narrowed to: each a click from being
            // taken out, and all of them with the button after them.
            RowLayout {
                objectName: "shownMyTags"
                Layout.fillWidth: true
                Layout.leftMargin: root.trackRowInset
                Layout.rightMargin: root.trackRowInset
                Layout.topMargin: visible ? 4 : 0
                visible: root.shownMyTags.length > 0
                spacing: Theme.tightSpacing
                Flow {
                    id: shownMyTagsFlow
                    Layout.fillWidth: true
                    spacing: Theme.tightSpacing
                    Repeater {
                        model: root.shownMyTags
                        delegate: MyTagChip {
                            required property var modelData
                            objectName: "shownMyTag"
                            name: modelData.name
                            category: modelData.category
                            removable: true
                            onClicked: root.showViewOrAll(scanController.viewWith(root.shownView, modelData.key))
                        }
                    }
                    Label {
                        textFormat: Text.PlainText
                        objectName: "shownMyTagsHint"
                        width: Math.min(implicitWidth, shownMyTagsFlow.width)
                        wrapMode: Text.WordWrap
                        topPadding: Theme.tightSpacing / 2
                        text: root.shownMyTags.length > 1 ? qsTr("Tracks with all of these tags")
                            : Qt.platform.os === "osx" ? qsTr("Command+click another tag, or use its menu, for the tracks with both")
                                                       : qsTr("Ctrl+click another tag, or use its menu, for the tracks with both")
                        color: Theme.textMuted
                        font.pointSize: Theme.fontSmall
                    }
                }
                IconToolButton {
                    objectName: "clearMyTagsButton"
                    text: "Show all tracks again"
                    Accessible.name: text
                    iconName: "edit-clear"
                    Layout.alignment: Qt.AlignTop
                    onClicked: root.showViewOrAll("")
                    HoverHandler { id: clearMyTagsHover }
                    ToolTip.visible: clearMyTagsHover.hovered
                    ToolTip.delay: 400
                    ToolTip.text: text
                }
            }

            // A folder's page, or a playlist's: it stands for the track
            // list, its header and its rows, until the tracks are asked for.
            PlaylistSummaryPage {
                objectName: "summaryPage"
                Layout.fillWidth: true
                Layout.fillHeight: true
                visible: root.summaryPageShown
                // A summary is not a list: it stands clear of the sidebar
                // and of the window's edge instead of on the rows' line.
                inset: 2 * Theme.pageMargin
                folder: root.folderShown
                title: root.folderShown ? root.folderLabel : root.summaryPlaylistLabel
                summary: root.pageSummary
                tracks: root.pageTracks
                notation: root.appSettingsController.keyNotation
                showButtons: root.folderShown ? root.folderMayHoldTracks : true
                playAllEnabled: !scanController.busy
                note: root.playAllNote
                showTracksText: root.folderShown ? qsTr("Show All Tracks Under This Folder") : qsTr("Show Tracks")
                onPlayAllRequested: root.playAllOnPage()
                onPlayTrackRequested: sourceId => root.playTrackOnPage(sourceId)
                onShowTracksRequested: {
                    if (root.folderShown) {
                        root.loadFolderTracks();
                    } else {
                        root.summaryPlaylist = "";
                    }
                }
            }

            RowLayout {
                // The track rows' column geometry (root.trackRowInset and
                // the widths beside it), read from the same properties as
                // the rows, so a header stands over its column.
                visible: !root.summaryPageShown
                Layout.fillWidth: true
                Layout.leftMargin: root.trackRowInset
                Layout.rightMargin: root.trackRowInset
                Layout.topMargin: 4
                Layout.bottomMargin: 4
                spacing: root.trackColumnSpacing
                Item { objectName: "headerCell_artwork"; Layout.preferredWidth: root.artworkColumnWidth }
                // Each header with a sort key sorts by it (see
                // root.sortByColumn); the artwork column and the trailing
                // action columns have none.
                SortableTableHeader {
                    objectName: "sortHeader_title"
                    label: "Title"
                    sortKey: "title"
                    sortField: root.sortField
                    sortAscending: root.sortAscending
                    unsortedName: root.unsortedOrderName
                    onSortRequested: (key) => root.sortByColumn(key)
                    Layout.fillWidth: true
                    visible: root.browseTier >= 1
                }
                // Out of the Title column's fill, so the columns after it
                // stay where the rows have them. Says why the Cues column
                // below is empty for now; the list itself is usable.
                Label {
                    textFormat: Text.PlainText
                    objectName: "cuesPendingNote"
                    visible: scanController.cuesPending && root.browseTier >= 2
                    text: "Reading cues..."
                    color: Theme.textMuted
                    font.pointSize: Theme.fontTiny
                }
                TableHeaderLabel {
                    objectName: "headerCell_myTags"
                    label: "My Tags"
                    visible: root.myTagsColumnShown && root.browseTier >= 2
                    Layout.preferredWidth: root.myTagsColumnWidth
                }
                TableHeaderLabel {
                    objectName: "headerCell_folderPlaylist"
                    label: "Playlist"
                    visible: root.playlistColumnShown && root.browseTier >= 2
                    Layout.preferredWidth: root.folderColumnWidth
                }
                // The widths are the row delegate's own, column for column.
                Repeater {
                    model: [
                        { label: "Key", key: "key", width: root.keyColumnWidth },
                        { label: "BPM", key: "bpm", width: root.bpmColumnWidth },
                        { label: "Time", key: "duration", width: root.timeColumnWidth },
                        { label: "Cues", key: "cues", width: root.cuesColumnWidth },
                        { label: "Plays", key: "plays", width: root.playsColumnWidth },
                    ].filter(column => column.key !== "plays" || root.showPlayCount)
                    delegate: SortableTableHeader {
                        required property var modelData
                        objectName: "sortHeader_" + modelData.key
                        label: modelData.label
                        sortKey: modelData.key
                        sortField: root.sortField
                        sortAscending: root.sortAscending
                        unsortedName: root.unsortedOrderName
                        onSortRequested: (key) => root.sortByColumn(key)
                        Layout.preferredWidth: modelData.width
                        visible: root.browseTier >= 2
                    }
                }
                // Title's fill, at the narrowest tier where Title goes: the
                // rows have the same, so the actions stay at the right edge
                // in both rather than wherever each layout leaves them.
                Item {
                    visible: root.browseTier === 0
                    Layout.fillWidth: true
                }
                // Over the rows' track actions button. Any other width here
                // and Title's fill takes up the difference, which moves
                // every column after it off its rows.
                Item {
                    objectName: "headerCell_actions"
                    visible: root.browseTier >= 1
                    Layout.preferredWidth: root.actionsColumnWidth
                }
                // Over the rows' details arrow, for the same reason.
                Item {
                    objectName: "headerCell_details"
                    Layout.preferredWidth: root.detailsColumnWidth
                }
            }

            ListView {
                // Room to scroll the last row clear of the Save overlay
                // (bottom right), of an import's or a save's open panel, and
                // of the line that says how many are selected.
                bottomMargin: Math.max(80, playlistSidebar.coveredByPanel + selectionRoom)
                // The panel gone, a list scrolled into that room comes back.
                onBottomMarginChanged: {
                    const y = root.clampListY(contentY);
                    if (y < contentY) {
                        contentY = y;
                    }
                }
                id: trackListView
                objectName: "trackListView"
                visible: !root.summaryPageShown
                // Extra large: rows are made about a screen ahead, below and
                // above, while the view is idle (Qt does it asynchronously),
                // and each asks for its own waveform, so a short scroll
                // lands on rows that have theirs. The other stops keep the
                // default (320 px).
                cacheBuffer: root.rowSizeStop === 4 ? height : 320
                // Not draggable when everything already fits, in sight.
                interactive: contentHeight > height - playlistSidebar.coveredByPanel - selectionRoom
                // The room for selectionLine. It comes with the line, but does
                // not go with it while the list is scrolled into it: the rows
                // would move under the pointer that clicked one. It goes once
                // the list is scrolled back.
                property real selectionRoom: 0
                function fitSelectionRoom() {
                    const used = contentY > originY
                        ? contentY - originY + height - contentHeight - playlistSidebar.coveredByPanel : 0;
                    if (selectionLine.room > selectionRoom || used <= selectionLine.room) {
                        selectionRoom = selectionLine.room;
                    }
                }
                onContentYChanged: fitSelectionRoom()
                onContentHeightChanged: fitSelectionRoom()
                // Ctrl + wheel zooms the rows, one stop per 120 units, and the
                // row under the pointer stays under it. A plain wheel is not
                // taken (acceptedModifiers), so the list flicks as always.
                // Not momentum, and not a touchpad gesture that began without
                // Ctrl: those keep scrolling.
                WheelHandler {
                    id: ctrlWheelZoom
                    objectName: "ctrlWheelZoom"
                    acceptedDevices: PointerDevice.Mouse | PointerDevice.TouchPad
                    acceptedModifiers: Qt.ControlModifier
                    property real remainder: 0
                    onWheel: event => {
                        if (event.phase === Qt.ScrollMomentum) {
                            event.accepted = false;
                            return;
                        }
                        const notches = root.wheelNotches(ctrlWheelZoom, ctrlWheelIdle, event);
                        if (notches !== 0) {
                            // A handler declared in a Flickable sits on its
                            // contentItem: event.y is in that, not in the view.
                            root.setRowSizeStop(root.rowSizeStop + notches,
                                                ctrlWheelZoom.parent.mapToItem(trackListView, event.x, event.y).y);
                        }
                        event.accepted = true;
                    }
                }
                // A half-turned notch is forgotten once the wheel rests. Beside
                // the handler: a WheelHandler takes no children.
                Timer {
                    id: ctrlWheelIdle
                    interval: 400
                    onTriggered: ctrlWheelZoom.remainder = 0
                }
                Layout.fillWidth: true
                Layout.fillHeight: true
                clip: true
                ScrollBar.vertical: BigScrollBar { id: trackListScrollBar }
                model: scanController.tracks

                // One Tab stop; the arrow keys choose a row from there. The
                // selection is the model's, and moves by TrackSelectionKeys:
                // the view's own keys would move its current row alone. The
                // view does not scroll to its current row by itself, or
                // every search would.
                activeFocusOnTab: true
                keyNavigationEnabled: false
                highlightFollowsCurrentItem: false
                Keys.onPressed: event => trackSelectionKeys.press(event)
                Accessible.role: Accessible.List
                Accessible.name: qsTr("Tracks")
                // A click below the last row deselects. On the view, not in
                // its content, which ends with the last row.
                TapHandler {
                    objectName: "emptyAreaTap"
                    parent: trackListView
                    acceptedButtons: Qt.LeftButton
                    onTapped: eventPoint => {
                        const at = eventPoint.position;
                        if (trackListView.indexAt(trackListView.width / 2, at.y + trackListView.contentY) < 0
                                && !(trackListScrollBar.visible && at.x >= trackListScrollBar.x)
                                && !(selectionLine.visible
                                     && selectionLine.contains(trackListView.mapToItem(selectionLine, at.x, at.y)))) {
                            root.focusTrackList();
                            scanController.tracks.clearSelection();
                        }
                    }
                }

                // How many are selected, from two on, over the list's end at
                // the left, where nothing moves as it comes and goes.
                Rectangle {
                    id: selectionLine
                    objectName: "selectionLine"
                    readonly property int count: scanController.tracks.selectedCount
                    readonly property string text: qsTr("%1 of %2 tracks selected").arg(selectionLine.count).arg(trackListView.count)
                    parent: trackListView
                    z: 5
                    visible: selectionLine.count > 1
                    anchors.left: parent.left
                    anchors.bottom: parent.bottom
                    anchors.leftMargin: Theme.tightSpacing
                    // Clear of an open panel, and above the Save button where
                    // the list is too narrow for both side by side.
                    readonly property real ownMargin: Theme.tightSpacing
                        + (trackListView.width < selectionLine.width + Theme.scaled(240) ? Theme.scaled(72) : 0)
                    anchors.bottomMargin: playlistSidebar.coveredByPanel + selectionLine.ownMargin
                    // What the list needs at its end to scroll clear of it.
                    readonly property real room: selectionLine.count > 1
                        ? selectionLine.height + selectionLine.ownMargin + Theme.tightSpacing : 0
                    onRoomChanged: trackListView.fitSelectionRoom()
                    width: Math.min(selectionLineRow.implicitWidth + 2 * Theme.scaled(10), parent.width - 2 * Theme.tightSpacing)
                    height: selectionLineRow.implicitHeight + 2 * Theme.tightSpacing
                    radius: Theme.cornerRadius
                    color: Theme.surface
                    border.color: Theme.border
                    border.width: 1
                    // Said to a screen reader once it rests, not for every
                    // row a held key passes.
                    onTextChanged: selectionSaid.restart()
                    Timer {
                        id: selectionSaid
                        interval: 400
                        onTriggered: {
                            if (selectionLine.visible) {
                                selectionLine.Accessible.announce(selectionLine.text);
                            }
                        }
                    }
                    Accessible.role: Accessible.StaticText
                    Accessible.name: selectionLine.text
                    // A press on it is none on the row below.
                    MouseArea {
                        anchors.fill: parent
                        acceptedButtons: Qt.AllButtons
                        hoverEnabled: true
                    }
                    RowLayout {
                        id: selectionLineRow
                        anchors.fill: parent
                        anchors.leftMargin: Theme.scaled(10)
                        anchors.rightMargin: Theme.scaled(10)
                        spacing: Theme.scaled(10)
                        Label {
                            objectName: "selectionLineText"
                            textFormat: Text.PlainText
                            text: selectionLine.text
                            color: Theme.text
                            elide: Text.ElideRight
                            Layout.fillWidth: true
                            Accessible.ignored: true
                        }
                        Button {
                            objectName: "clearSelectionButton"
                            text: qsTr("Clear Selection")
                            flat: true
                            onClicked: {
                                root.focusTrackList();
                                scanController.tracks.clearSelection();
                            }
                        }
                    }
                }

                // No move or displaced transitions on this list. They slid
                // the rows into a staged order (setPendingEdits moves and
                // inserts rows in place), and Qt 6.11.1 crashed in
                // QQuickItemView::animStopped, reading a delegate's y after
                // the delegate was gone, when a wheel flick ended while such
                // a transition and an in-place change overlapped (core of
                // 2026-10-17 02:12, no Seabass frame). The rows take their
                // new places at once; the gap's own Translate still animates.

                // A plain Rectangle, not an ItemDelegate. Overriding a
                // Material Control's `background:` property doesn't
                // reliably replace its own implicit chrome (see
                // StickListPage.qml's stick-card delegate for the same
                // fix and the fuller explanation); a bare Rectangle +
                // MouseArea sidesteps it entirely.
                delegate: Rectangle {
                    id: trackDelegate
                    width: ListView.view.width
                    // The same for every row, the playing one too: a row
                    // that grew when it started playing moved the list.
                    height: root.rowHeight
                    // Down a row while a dragged track's gap is open above it.
                    transform: Translate {
                        y: dropGap.shiftFor(trackDelegate.index)
                        Behavior on y { NumberAnimation { duration: Theme.shortTransitionDuration } }
                    }

                    required property int index
                    required property string sourceId
                    required property string title
                    required property string artist
                    required property double durationSeconds
                    required property int cueCount
                    required property int playCount
                    required property string filePath
                    required property string artworkPath
                    required property double bpm
                    required property string key
                    required property var cues
                    required property var playlistNames
                    required property string streamingSource
                    required property int rating
                    required property int bitrate
                    required property string comment
                    required property string album
                    required property string genre
                    required property string fallbackArtworkPath
                    required property bool pendingAddition
                    required property string folderPlaylist
                    required property string myTagNames
                    required property bool pendingMove
                    // A new track of the import's staged batch: not on the
                    // stick until Save.
                    required property bool pendingImport
                    required property string importChangeId
                    // A row the last save wrote, until the stick is read
                    // again; this or pendingImport: no track a library
                    // has read yet, nothing to play, open or edit.
                    required property bool awaitingRead
                    required property bool unreadable
                    // A recording the player left on the stick (Own
                    // Recordings): it plays, and that is all it does here.
                    required property bool recording
                    required property var recordedAt
                    required property double recordingSizeBytes
                    required property bool recordingUnfinished
                    required property bool recordingHoldsNoAudio
                    // The title of its FLAC in Own Recordings' playlist, ""
                    // for a recording no library has.
                    required property string recordingInLibraryAs
                    required property bool selected

                    Accessible.role: Accessible.ListItem
                    Accessible.name: trackDelegate.artist.length > 0 ? trackDelegate.title + ", " + trackDelegate.artist
                                                                     : trackDelegate.title
                    Accessible.selectable: true
                    Accessible.selected: trackDelegate.selected
                    Accessible.focusable: true
                    Accessible.focused: ListView.isCurrentItem && trackListView.activeFocus
                    Accessible.onPressAction: root.clickRow(trackDelegate)

                    // The muted ink of its texts, readable on either ground.
                    readonly property color mutedInk: trackDelegate.selected ? Theme.rowSelectedMuted : Theme.textMuted

                    // Album and comment, joined with a dot, the empty ones
                    // left out (the third line, Large and up, after the
                    // rating's stars).
                    readonly property string metaText: {
                        const parts = [];
                        if (trackDelegate.album.length > 0) {
                            parts.push(trackDelegate.album);
                        }
                        if (trackDelegate.comment.length > 0) {
                            parts.push(trackDelegate.comment);
                        }
                        return parts.join(" \u00b7 ");
                    }

                    // The overview waveform at Extra large is an image drawn off
                    // the GUI thread (RowWaveformStrip); not for a row with
                    // nothing to read it from.
                    readonly property bool wantsWaveform: root.rowSizeStop === 4 && (root.format === "rekordbox" || root.format === "engine")
                        && !trackDelegate.recording
                        && trackDelegate.streamingSource.length === 0 && !trackDelegate.pendingImport
                        && !trackDelegate.awaitingRead && !trackDelegate.unreadable

                    // Hot cues of it are edited and not saved (#102).
                    readonly property bool cuesUnsaved: root.cuePadController !== null
                        && root.cuePadController.pendingRevision >= 0
                        && root.cuePadController.hasUnsaved(trackDelegate.filePath)
                    readonly property bool isPlaying: playbackController.hasTrack
                        && ((playbackController.currentFormat === root.format
                             && playbackController.currentSourceId === trackDelegate.sourceId)
                            // Its other library's side is shown (#397).
                            || (trackDelegate.sourceId.length > 0
                                && playbackController.loadedIdIn(root.format, root.currentPath()) === trackDelegate.sourceId))

                    // Alternating row shading, makes it much easier to
                    // track a row across the wide, densely-columned list.
                    // Solid, muted colors rather than a translucent overlay,
                    // so the result doesn't depend on (and can't pick up an
                    // unexpected tint from) whatever's rendered underneath.
                    // Set straight away, never animated: the list rewrites
                    // it as rows scroll and sort, and the hover shading
                    // below is what fades.
                    // A selected row is filled; the playing one has the
                    // frame below, and both can be the same row.
                    color: trackDelegate.selected ? Theme.rowSelected
                        : trackDelegate.index % 2 === 0 ? Theme.rowEven : Theme.rowOdd

                    // Hover and press, faded in and out over that colour.
                    // Not over a selected row: the shade is opaque.
                    RowHoverShade {
                        objectName: "rowHoverShade"
                        radius: trackDelegate.radius
                        hovered: rowHover.hovered && !trackDelegate.selected
                        pressed: rowMouseArea.pressed && !trackDelegate.selected
                    }
                    // Not rowMouseArea's own hover: under org.kde.desktop
                    // every Label carries a HoverHandler, and the
                    // MouseArea under the row's text never hears the
                    // pointer, so the row shaded only between its cells.
                    HoverHandler { id: rowHover }
                    // What a row not on the stick yet cannot do, and when it can.
                    readonly property bool waitTipShown: ToolTip.visible
                    ToolTip.visible: (trackDelegate.unreadable || trackDelegate.recording) && rowHover.hovered
                    ToolTip.text: trackDelegate.recording ? (trackDelegate.recordingInLibraryAs.length > 0
                            ? root.recordingInLibraryText(trackDelegate.recordingInLibraryAs) : root.recordingRowText)
                        : trackDelegate.awaitingRead ? root.awaitingReadText : root.afterSaveText
                    ToolTip.delay: 500

                    // Now-playing highlight, an accent-colored stripe,
                    // same idiom as most media players use for "this one."
                    // Rounded to match every other accent-bordered highlight
                    // in the app (BackupsPage's active-field outline,
                    // etc.), all radius: 4. This one was square.
                    border.color: trackDelegate.isPlaying ? Theme.accent : "transparent"
                    border.width: trackDelegate.isPlaying ? 2 : 0
                    // Rounded whether or not this is the playing row: the
                    // corner was conditional, so a row changed shape as it
                    // started playing and sat square against the rounded
                    // boxes above it the rest of the time.
                    radius: Theme.cornerRadius

                    // The currently playing row's own waveform, with cue
                    // markers and live progress, used as a faded
                    // full-row backdrop rather than a discrete column -
                    // declared before (so it renders behind) the row's
                    // real content, and deliberately NOT part of the
                    // RowLayout below, so it can never affect column
                    // widths/alignment the way an inline version did.
                    // Its own internal seek MouseArea is inert here
                    // (rowMouseArea below sits on top and claims every
                    // click first), purely decorative; the PlayerBar's
                    // own waveform is still the real interactive one.
                    //
                    // Made in the playing row only. Made in every row and
                    // hidden, each visible row held a Canvas and followed
                    // the player's position on every tick, and every list
                    // rebuild made them all again.
                    Loader {
                        active: trackDelegate.isPlaying
                        anchors.fill: parent
                        anchors.margins: 2
                        sourceComponent: WaveformView {
                            opacity: 0.35
                            // A backdrop behind a row's text: no ruler lane.
                            gridStyle: "lines"
                            waveformData: playbackController.waveform
                            look: playbackController.waveformLook
                            format: playbackController.currentFormat
                            // The rows show the stick's own cues; an edit not
                            // saved is the dot (rowCuesUnsaved).
                            cueData: playbackController.stickCues
                            trackDurationMs: playbackController.duration
                            progress: playbackController.duration > 0
                                ? playbackController.position / playbackController.duration : 0
                        }
                    }

                    // Selects the row -- playing now
                    // happens only via the artwork's own hover-play
                    // overlay above (which, being declared later/topmost
                    // for just that region, claims its own clicks
                    // first). Decided on release: a press that drags is no
                    // click. A double click opens the details, after the
                    // first of the two has selected at once. Streaming
                    // tracks are fine here: the details
                    // still show their cues and playlists, only Play
                    // itself (on the artwork) is unavailable for those.
                    // Press and move drags the track to a playlist (see
                    // TrackDragArea).
                    TrackDragArea {
                        id: rowMouseArea
                        objectName: "rowMouseArea"
                        anchors.fill: parent
                        trackDrag: root.trackDragCard
                        track: trackDelegate
                        hoverEnabled: true
                        acceptedButtons: Qt.LeftButton | Qt.RightButton
                        onClicked: mouse => {
                            if (mouse.button === Qt.RightButton) {
                                root.openRowMenu(trackDelegate);
                                return;
                            }
                            root.clickRow(trackDelegate, mouse.modifiers);
                        }
                        onDoubleClicked: mouse => {
                            if (mouse.button === Qt.LeftButton) {
                                root.doubleClickRow(trackDelegate, mouse.modifiers);
                            }
                        }
                        onPressAndHold: mouse => root.openRowMenu(trackDelegate, {x: mouse.x, y: mouse.y, held: true})
                        onDragStarting: root.takeSelectedAlong(trackDelegate)
                    }

                    // The page's column geometry, which the header row
                    // above reads too.
                    RowLayout {
                        id: rowCells
                        anchors.fill: parent
                        anchors.topMargin: -RowSizes.overhang(rowCells.implicitHeight, trackDelegate.height)
                        anchors.bottomMargin: anchors.topMargin
                        anchors.leftMargin: root.trackRowInset
                        anchors.rightMargin: root.trackRowInset
                        spacing: root.trackColumnSpacing

                        // Play, direct from the row (PlayableCover, #133): the
                        // rest of the row (below) selects the track
                        // instead, so this is the one place that plays without
                        // an extra click. Shown while the pointer is on the
                        // cover, so the artwork itself isn't permanently
                        // obscured, and disabled for a track with no local
                        // file (a streaming one: see the tooltip below).
                        PlayableCover {
                            id: artworkRect
                            objectName: "rowCell_artwork"
                            Layout.preferredWidth: root.artworkColumnWidth
                            Layout.preferredHeight: root.coverSize
                            // An Engine row's own art first, the same song's
                            // rekordbox art when that does not load.
                            source: trackDelegate.artworkPath
                            fallbackSource: trackDelegate.fallbackArtworkPath
                            playbackController: root.playbackController
                            playSource: ({format: root.format, libraryPath: root.currentPath(),
                                          sourceId: trackDelegate.sourceId})
                            // Not read from the stick yet: there, and not to
                            // be pressed.
                            playFilePath: trackDelegate.streamingSource.length === 0 && !trackDelegate.unreadable
                                ? trackDelegate.filePath || "" : ""
                            trackFilePath: trackDelegate.filePath || ""
                            unavailableText: trackDelegate.awaitingRead ? root.awaitingReadText
                                : trackDelegate.pendingImport ? root.afterSaveText
                                : "No audio file for this track on the stick"
                            onPlayRequested: root.playRow(trackDelegate)

                            // At the narrowest tier (see root.browseTier's own
                            // comment) every other column is squeezed out --
                            // this hover tooltip is the only way left to see
                            // title/artist/key/BPM/duration for this row.
                            // A track that cannot be played says why, as
                            // every cover's disabled key does.
                            // The damaged-audio patch says its own.
                            ToolTip.visible: artworkRect.coverHovered && !artworkRect.badgeHovered
                                && (trackDelegate.streamingSource.length > 0 || !artworkRect.playKey.enabled
                                    || root.browseTier === 0)
                            ToolTip.text: trackDelegate.awaitingRead ? root.awaitingReadText
                                : trackDelegate.pendingImport ? root.afterSaveText
                                : trackDelegate.streamingSource.length > 0
                                ? "Streaming track (" + trackDelegate.streamingSource + ") - no local file, can't be played."
                                : !artworkRect.playKey.enabled ? artworkRect.unavailableText
                                : root.trackTipText(title, artist, key, bpm, durationSeconds)
                            ToolTip.delay: 300

                            // Topmost over rowMouseArea below (declared
                            // later in the same Item, and scoped to just
                            // this Rectangle rather than the whole row) --
                            // claims clicks here for Play before they'd
                            // otherwise reach the row's own handler.
                            // A drag that starts on the cover drags the
                            // track as one from the rest of the row does.
                            TrackDragArea {
                                id: coverMouseArea
                                anchors.fill: parent
                                trackDrag: root.trackDragCard
                                track: trackDelegate
                                hoverEnabled: true
                                cursorShape: held ? Qt.ClosedHandCursor : trackDelegate.streamingSource.length === 0
                                    ? Qt.PointingHandCursor : Qt.ArrowCursor
                                // As the key under it does: the track
                                // loaded plays or pauses, any other plays,
                                // and the selection stays. With nothing to
                                // play the cover is a part of the row.
                                onClicked: mouse => {
                                    if (artworkRect.playKey.enabled) {
                                        artworkRect.press();
                                    } else {
                                        root.clickRow(trackDelegate, mouse.modifiers);
                                    }
                                }
                                // Two quick clicks play and pause, as two
                                // slow ones do.
                                onDoubleClicked: mouse => {
                                    if (artworkRect.playKey.enabled) {
                                        artworkRect.press();
                                    } else {
                                        root.doubleClickRow(trackDelegate, mouse.modifiers);
                                    }
                                }
                                onDragStarting: root.takeSelectedAlong(trackDelegate)
                            }
                        }

                        GridLayout {
                            id: titleCell
                            objectName: "rowCell_title"
                            visible: root.browseTier >= 1
                            Layout.fillWidth: true
                            // Not at Normal, which looks as it did before the
                            // zoom (nothing there overflows).
                            clip: root.rowSizeStop !== 2
                            // Compact: title and artist on one line. Small up:
                            // title over artist, then the extra lines.
                            columns: root.rowSizeStop === 0 ? 2 : 1
                            columnSpacing: 8
                            rowSpacing: root.rowSizeStop === 1 ? 0 : 1
                            // Compact: the title's cap, 65% of this cell. Read
                            // from the width in a handler, not bound to it: a
                            // child's maximum bound to its own layout's width
                            // is a loop (the layout sizes the cell from what
                            // the child allows, the child allows what the cell
                            // is), which Qt cuts with "recursive rearrange".
                            // Taken after the layout has settled instead.
                            property int titleCap: -1
                            function takeTitleCap() {
                                titleCell.titleCap = Math.round(titleCell.width * 0.65);
                            }
                            onWidthChanged: Qt.callLater(titleCell.takeTitleCap)
                            Component.onCompleted: Qt.callLater(titleCell.takeTitleCap)
                            RowLayout {
                                Layout.fillWidth: root.rowSizeStop !== 0
                                Layout.maximumWidth: root.rowSizeStop === 0 && titleCell.titleCap >= 0 ? titleCell.titleCap : -1
                                spacing: 6
                                Label {
                                    textFormat: Text.PlainText
                                    objectName: "rowTitle"
                                    text: title
                                    font.bold: root.rowSizeStop !== 0
                                    // Staged to be added to the playlist shown,
                                    // or moved within it, or imported.
                                    font.italic: trackDelegate.pendingAddition || trackDelegate.pendingMove
                                        || trackDelegate.pendingImport
                                    // Saved and waiting to be read: muted,
                                    // not staged.
                                    color: trackDelegate.pendingAddition || trackDelegate.pendingMove
                                        || trackDelegate.unreadable ? trackDelegate.mutedInk : Theme.text
                                    // Staged to come out of the playlist shown,
                                    // or to go from the stick with a playlist
                                    // deleted with its tracks, whichever list
                                    // shows it.
                                    font.strikeout: root.playlistEditController.pendingRevision >= 0
                                        && ((root.shownPlaylist.length > 0
                                             && root.leavesPlaylist(root.shownPlaylist, filePath))
                                            || (("isTrackDeleteStaged" in root.playlistEditController)
                                                && root.playlistEditController.isTrackDeleteStaged(filePath)))
                                    elide: Text.ElideRight
                                    Layout.fillWidth: true
                                }
                                // Plain text, no logo. This project never
                                // reproduces a real brand's mark (see
                                // AboutPage.qml's trademark note). Just
                                // tells you where a file-less row comes
                                // from instead of it looking broken.
                                // Not on the stick yet: "new", as the playlist
                                // list marks a playlist staged to be made.
                                // Saved, and not yet read: said in a word.
                                Label {
                                    textFormat: Text.PlainText
                                    objectName: "awaitingReadLabel"
                                    visible: trackDelegate.awaitingRead
                                    text: qsTr("saved, reading the stick again")
                                    font.pointSize: Theme.fontTiny
                                    font.italic: true
                                    color: trackDelegate.mutedInk
                                }
                                Rectangle {
                                    objectName: "pendingImportBadge"
                                    visible: trackDelegate.pendingImport
                                    radius: 3
                                    color: Theme.groupBackground
                                    border.color: Theme.borderSubtle
                                    implicitWidth: pendingImportLabel.implicitWidth + 8
                                    implicitHeight: pendingImportLabel.implicitHeight + 4
                                    Label {
                                        textFormat: Text.PlainText
                                        id: pendingImportLabel
                                        anchors.centerIn: parent
                                        text: qsTr("new")
                                        font.pointSize: Theme.fontTiny
                                        font.bold: true
                                        font.italic: true
                                        color: Theme.textMuted
                                    }
                                }
                                // Whether the library has it: a WAV whose FLAC
                                // it has is a second copy now.
                                Rectangle {
                                    objectName: "recordingBadge"
                                    visible: trackDelegate.recording
                                    radius: 3
                                    color: Theme.groupBackground
                                    border.color: Theme.borderSubtle
                                    implicitWidth: recordingBadgeLabel.implicitWidth + 8
                                    implicitHeight: recordingBadgeLabel.implicitHeight + 4
                                    Label {
                                        textFormat: Text.PlainText
                                        id: recordingBadgeLabel
                                        anchors.centerIn: parent
                                        text: trackDelegate.recordingInLibraryAs.length > 0
                                            ? qsTr("In the library as FLAC") : qsTr("Not in the library")
                                        font.pointSize: Theme.fontTiny
                                        font.bold: true
                                        color: Theme.textMuted
                                    }
                                }
                                Rectangle {
                                    visible: trackDelegate.streamingSource.length > 0
                                    radius: 3
                                    color: Theme.groupBackground
                                    border.color: Theme.borderSubtle
                                    implicitWidth: streamingLabel.implicitWidth + 8
                                    implicitHeight: streamingLabel.implicitHeight + 4
                                    Label {
                                        textFormat: Text.PlainText
                                        id: streamingLabel
                                        anchors.centerIn: parent
                                        text: trackDelegate.streamingSource
                                        font.pointSize: Theme.fontTiny
                                        font.bold: true
                                        color: Theme.textMuted
                                    }
                                }
                            }
                            // A recording has no artist: when it was
                            // recorded, its size, and whether the player
                            // finished it, in its place.
                            RowLayout {
                                Layout.fillWidth: true
                                spacing: Theme.rowSpacing
                                Label {
                                    textFormat: Text.PlainText
                                    objectName: "rowSubtitle"
                                    text: trackDelegate.recording ? root.recordingDetails(trackDelegate) : artist
                                    color: trackDelegate.mutedInk
                                    elide: Text.ElideRight
                                    Layout.fillWidth: true
                                }
                                // A recording's Save as FLAC, as its row on
                                // the Recordings page says it; made only on
                                // a recording's row.
                                Loader {
                                    objectName: "recordingSaveStateLoader"
                                    active: trackDelegate.recording
                                    visible: active && item !== null && item.text.length > 0
                                    Layout.maximumWidth: implicitWidth
                                    Layout.fillWidth: true
                                    sourceComponent: RecordingSaveState {
                                        keepController: root.keepController
                                        stickRoot: scanController.recordingsRoot
                                        path: trackDelegate.filePath
                                    }
                                }
                            }
                            // Large and up: the third line, rating, album and
                            // comment, the parts it has joined with a dot.
                            RowLayout {
                                id: metaLine
                                objectName: "rowMetaLine"
                                Layout.fillWidth: true
                                spacing: Theme.scaled(4)
                                visible: opacity > 0
                                opacity: root.rowSizeStop >= 3 ? 1 : 0
                                Behavior on opacity { NumberAnimation { duration: Theme.shortTransitionDuration } }
                                // The text of the line, for the tests and the
                                // eye: the stars are their own item.
                                readonly property string text: metaText.text
                                // Five stars, as many yellow as the rating,
                                // the rest dimmed; an unrated row has five
                                // grey ones. Where the track can be edited a
                                // click rates it, staged by the same
                                // controller as the details' stars (the
                                // panel shows it too); elsewhere they are
                                // only shown. One mouse area for the five,
                                // so a row stays cheap.
                                Loader {
                                    id: rowStarsLoader
                                    objectName: "rowStarsLoader"
                                    Layout.alignment: Qt.AlignVCenter
                                    // Not built below Large, nor in a column too narrow for the line:
                                    // five labels and the mouse area are not free on every row.
                                    active: root.rowSizeStop >= 3 && root.browseTier >= 1
                                    sourceComponent: Component {
                                        Item {
                                            id: rowStars
                                            objectName: "rowStars"
                                            implicitWidth: starRow.width
                                            implicitHeight: starRow.height
                                            // A staged rating shows in place of the
                                            // stick's, the panel's own rule. The controller says
                                            // a staged value changed only by pendingRevision, so
                                            // that is read for the value too, not just for "is there one".
                                            readonly property bool pending: root.hasTrackEditing
                                                && root.trackEditController.pendingRevision >= 0
                                                && root.trackEditController.hasStagedRating(trackDelegate.filePath)
                                            readonly property int shown: root.hasTrackEditing && root.trackEditController.pendingRevision >= 0
                                                && rowStars.pending
                                                ? root.trackEditController.stagedRating(trackDelegate.filePath)
                                                : Math.min(5, trackDelegate.rating)
                                            // A star the pointer is over previews.
                                            property int hoveredStar: 0
                                            readonly property bool editable: root.hasTrackEditing
                                                && trackDelegate.filePath.length > 0
                                                && trackDelegate.streamingSource.length === 0
                                                && !trackDelegate.unreadable && !trackDelegate.awaitingRead
                                                && !trackDelegate.pendingImport && !trackDelegate.recording
                                                && root.trackEditController.commentLimit.failed !== true
                                            // What the last refused click said.
                                            property string refusal: ""
                                            // A click made before the stick's index was read: the
                                            // rating it asks for (-1 for none), 0 for no click waiting.
                                            // The track and the stick's paths are kept with it, taken when
                                            // the click is made. A click whose row is destroyed while the
                                            // read runs (scrolled out, model reset, row size below Large,
                                            // page left) is dropped without a message: the ListView does
                                            // not reuse items, so nothing else can answer it.
                                            property int queued: 0
                                            property string queuedRekordbox: ""
                                            property string queuedEngine: ""
                                            property string queuedFile: ""
                                            property string queuedTitle: ""
                                            property int queuedOriginal: -1
                                            // Stages `target` for the track given through the controller
                                            // without touching its errorMessage, which is the details
                                            // pane's; a refusal stays with the row, in its tooltip, if
                                            // the row still shows that track.
                                            function rate(file, title, original, target) {
                                                const refusal = root.trackEditController.rateTrack(root.rekordboxPath, root.enginePath,
                                                    file, title, original, target);
                                                rowStars.refusal = file === trackDelegate.filePath ? refusal : "";
                                            }
                                            // The read failed: the failure is shown from the
                                            // controller's state, on every row, so it goes when Read
                                            // Again succeeds. A page with rows has a stick path (a scan
                                            // needs one), so the controller never fails here for want of
                                            // a catalog path, the one failure Read Again cannot help.
                                            readonly property string failureText: {
                                                const limit = root.hasTrackEditing ? root.trackEditController.commentLimit : null;
                                                if (!limit || limit.failed !== true) {
                                                    return "";
                                                }
                                                return "The rating was not changed. " + limit.why
                                                    + " Open the track's details and choose Read Again to try once more.";
                                            }
                                            readonly property string shownRefusal: rowStars.refusal.length > 0 ? rowStars.refusal
                                                : rowStars.failureText
                                            // Answers the click that waited for the read: the rating is
                                            // staged, or the row says why it was not.
                                            function answerQueued() {
                                                const target = rowStars.queued;
                                                rowStars.queued = 0;
                                                if (rowStars.queuedRekordbox !== root.rekordboxPath || rowStars.queuedEngine !== root.enginePath) {
                                                    // The page moved to another stick meanwhile.
                                                    return;
                                                }
                                                const limit = root.trackEditController.commentLimit;
                                                if (limit.failed === true) {
                                                    // The row says so from the controller's state.
                                                    return;
                                                }
                                                rowStars.rate(rowStars.queuedFile, rowStars.queuedTitle, rowStars.queuedOriginal, target);
                                            }
                                            Connections {
                                                target: root.hasTrackEditing ? root.trackEditController : null
                                                ignoreUnknownSignals: true
                                                function onCommentLimitChanged() {
                                                    const controller = root.trackEditController;
                                                    // The controller reads again by itself when the read the
                                                    // click waited for went stale: only the answer is waited for.
                                                    if (rowStars.queued !== 0 && !controller.indexReading) {
                                                        rowStars.answerQueued();
                                                    }
                                                }
                                            }
                                            Row {
                                                id: starRow
                                                Repeater {
                                                    model: 5
                                                    delegate: Label {
                                                        textFormat: Text.PlainText
                                                        required property int index
                                                        readonly property int starNumber: index + 1
                                                        readonly property bool previewing: rowStars.hoveredStar > 0
                                                        readonly property bool lit: previewing ? starNumber <= rowStars.hoveredStar
                                                                                              : starNumber <= rowStars.shown
                                                        objectName: "rowStar" + starNumber
                                                        text: "\u2605"
                                                        font.pointSize: Theme.fontSmall
                                                        color: !lit ? Theme.textMuted
                                                            : previewing ? Theme.warnIcon
                                                            : rowStars.pending ? Theme.warnText : Theme.warnIcon
                                                        opacity: lit ? 1 : 0.35
                                                    }
                                                }
                                            }
                                            MouseArea {
                                                id: rowStarsArea
                                                objectName: "rowStarsArea"
                                                anchors.fill: parent
                                                enabled: rowStars.editable
                                                hoverEnabled: true
                                                cursorShape: rowStars.editable ? Qt.PointingHandCursor : Qt.ArrowCursor
                                                function starAt(x) {
                                                    return Math.max(1, Math.min(5, Math.floor(x / (width / 5)) + 1));
                                                }
                                                onPositionChanged: mouse => rowStars.hoveredStar = rowStarsArea.starAt(mouse.x)
                                                onEntered: rowStars.hoveredStar = 0
                                                onExited: rowStars.hoveredStar = 0
                                                // A press pulled off the stars and let go outside them,
                                                // or taken over by the list as it scrolls, leaves no
                                                // preview behind (no exit is sent then).
                                                onCanceled: rowStars.hoveredStar = 0
                                                onReleased: mouse => {
                                                    if (mouse.x < 0 || mouse.y < 0 || mouse.x > rowStarsArea.width || mouse.y > rowStarsArea.height) {
                                                        rowStars.hoveredStar = 0;
                                                    }
                                                }
                                                onClicked: mouse => {
                                                    const controller = root.trackEditController;
                                                    const stars = rowStarsArea.starAt(mouse.x);
                                                    // The current star takes the rating back.
                                                    const target = (rowStars.shown > 0 ? rowStars.shown : -1) === stars ? -1 : stars;
                                                    rowStars.refusal = "";
                                                    // The click has been answered by the pointer: the stars
                                                    // show what is staged, not the preview of this star.
                                                    rowStars.hoveredStar = 0;
                                                    if (controller.indexReading) {
                                                        // The stick's index is not read yet: the click is kept
                                                        // and lands once it is. The read is asked for without
                                                        // showing this track, so an open details pane stays
                                                        // as it is.
                                                        rowStars.queuedRekordbox = root.rekordboxPath;
                                                        rowStars.queuedEngine = root.enginePath;
                                                        rowStars.queuedFile = trackDelegate.filePath;
                                                        rowStars.queuedTitle = trackDelegate.title;
                                                        rowStars.queuedOriginal = trackDelegate.rating > 0 ? trackDelegate.rating : -1;
                                                        rowStars.queued = target;
                                                        controller.readIndex(root.rekordboxPath, root.enginePath);
                                                        return;
                                                    }
                                                    rowStars.rate(trackDelegate.filePath, trackDelegate.title,
                                                        trackDelegate.rating > 0 ? trackDelegate.rating : -1, target);
                                                }
                                            }
                                            // The stick's own rating, for one staged again after
                                            // it had changed there (#425).
                                            readonly property string onStick: root.hasTrackEditing
                                                && root.trackEditController.pendingRevision >= 0 && rowStars.pending
                                                && typeof root.trackEditController.stickRatingNow === "function"
                                                ? root.trackEditController.stickRatingNow(trackDelegate.filePath) : ""
                                            // What the last refused click said, also when the stars
                                            // can no longer be clicked (the stick could not be read);
                                            // else, for a row that cannot be rated here, what the
                                            // stars say.
                                            ToolTip.visible: (rowStars.shownRefusal.length > 0 || rowStars.onStick.length > 0
                                                || !rowStars.editable) && starsHover.hovered
                                            ToolTip.delay: rowStars.shownRefusal.length > 0 ? 0 : 400
                                            ToolTip.text: rowStars.shownRefusal.length > 0 ? rowStars.shownRefusal
                                                : rowStars.onStick.length > 0 ? rowStars.onStick
                                                : rowStars.shown > 0
                                                ? "Rated " + rowStars.shown + (rowStars.shown === 1 ? " star" : " stars") : "Not rated"
                                            HoverHandler { id: starsHover }
                                        }
                                    }
                                }
                                Label {
                                    textFormat: Text.PlainText
                                    id: metaText
                                    objectName: "rowMetaText"
                                    Layout.fillWidth: true
                                    visible: text.length > 0
                                    text: (trackDelegate.metaText.length > 0 ? "\u00b7 " : "")
                                        + trackDelegate.metaText
                                    color: trackDelegate.mutedInk
                                    font.pointSize: Theme.fontSmall
                                    elide: Text.ElideRight
                                }
                            }
                            // Large and up: where the cues sit along the track, in
                            // their own colours. At Extra large the lane also
                            // takes the rest of the row from the start, so the
                            // text does not move when the waveform arrives; the
                            // strip stays under it until then and a row with no
                            // waveform keeps it.
                            Item {
                                id: laneItem
                                objectName: "rowCueLane"
                                Layout.fillWidth: true
                                Layout.fillHeight: root.rowSizeStop === 4
                                Layout.bottomMargin: root.rowSizeStop === 4 ? 2 : 0 // clear of the playing row's frame
                                Layout.preferredHeight: Theme.scaled(6)
                                Layout.minimumHeight: Theme.scaled(6)
                                visible: opacity > 0
                                opacity: root.rowSizeStop >= 3 ? 1 : 0
                                Behavior on opacity { NumberAnimation { duration: Theme.shortTransitionDuration } }
                                // As tall as the cue strip, and gone with it:
                                // a waveform sits straight on the row, and a row
                                // at Extra large with none has no tall dark box.
                                Rectangle {
                                    objectName: "rowCueLaneBackground"
                                    anchors.left: parent.left
                                    anchors.right: parent.right
                                    anchors.bottom: parent.bottom
                                    height: Theme.scaled(6)
                                    radius: 2
                                    color: Theme.groupBackground
                                    opacity: 1 - waveStrip.shown
                                }
                                Item {
                                    id: cueStrip
                                    objectName: "rowCueStrip"
                                    anchors.left: parent.left
                                    anchors.right: parent.right
                                    anchors.bottom: parent.bottom
                                    height: Theme.scaled(6)
                                    opacity: 1 - waveStrip.shown
                                    Repeater {
                                        model: laneItem.visible && trackDelegate.durationSeconds > 0 ? trackDelegate.cues : []
                                        delegate: Rectangle {
                                            required property var modelData
                                            readonly property bool memory: modelData.kind !== "hot"
                                            x: Math.min(cueStrip.width - width,
                                                        modelData.positionMs / (trackDelegate.durationSeconds * 1000) * cueStrip.width)
                                            width: Theme.scaled(3)
                                            height: cueStrip.height
                                            color: memory ? Theme.memoryCue : Theme.cueColor(modelData)
                                        }
                                    }
                                }
                                // Extra large: the overview waveform with the cues on
                                // it, an image from the C++ provider.
                                RowWaveformStrip {
                                    id: waveStrip
                                    objectName: "rowWaveformLane"
                                    anchors.fill: parent
                                    wanted: trackDelegate.wantsWaveform
                                    layoutSettled: root.rowHeight === root.rowHeights[root.rowSizeStop]
                                    format: root.format
                                    libraryPath: root.currentPath()
                                    sourceId: trackDelegate.sourceId
                                    durationMs: trackDelegate.durationSeconds * 1000
                                    revision: playbackController.analysisRevision
                                    cues: trackDelegate.cues
                                }
                                // The waveform's file is damaged (#366): the
                                // badge on the lane, but only where a
                                // waveform is wanted and none was drawn, so a
                                // row with a waveform never starts a check.
                                DamagedWaveformBadge {
                                    objectName: "rowDamagedWaveformBadge"
                                    anchors.right: parent.right
                                    anchors.verticalCenter: parent.verticalCenter
                                    damageState: {
                                        DamagedAnalysisMarks.revision;
                                        return waveStrip.wanted && !waveStrip.ready
                                            && trackDelegate.filePath.length > 0
                                            ? DamagedAnalysisMarks.stateFor(root.format, root.currentPath(),
                                                                           trackDelegate.filePath)
                                            : "";
                                    }
                                    filePath: trackDelegate.filePath
                                    rekordboxPath: root.rekordboxPath
                                    enginePath: root.enginePath
                                    repairer: root.trackImportController
                                    experimental: root.trackImportEnabled
                                }
                            }
                        }

                        Label {
                            textFormat: Text.PlainText
                            objectName: "rowCell_myTags"
                            visible: root.myTagsColumnShown && root.browseTier >= 2
                            text: myTagNames
                            elide: Text.ElideRight
                            color: trackDelegate.mutedInk
                            Layout.preferredWidth: root.myTagsColumnWidth
                        }
                        // A folder's list: the first playlist the track is in,
                        // and how many more.
                        Label {
                            textFormat: Text.PlainText
                            objectName: "rowCell_folderPlaylist"
                            visible: root.playlistColumnShown && root.browseTier >= 2
                            text: folderPlaylist
                            elide: Text.ElideRight
                            color: trackDelegate.mutedInk
                            Layout.preferredWidth: root.folderColumnWidth
                        }
                        KeyBadge {
                            objectName: "rowCell_key"
                            visible: root.browseTier >= 2
                            keyName: key
                            notation: root.appSettingsController.keyNotation
                            Layout.preferredWidth: root.keyColumnWidth
                            Layout.preferredHeight: Math.min(implicitHeight, Math.floor(root.rowHeight))
                        }
                        Label {
                            textFormat: Text.PlainText
                            objectName: "rowCell_bpm"
                            visible: root.browseTier >= 2
                            text: root.formatBpm(bpm)
                            Layout.preferredWidth: root.bpmColumnWidth
                        }
                        Label {
                            textFormat: Text.PlainText
                            objectName: "rowCell_duration"
                            visible: root.browseTier >= 2
                            text: root.formatDuration(durationSeconds)
                            Layout.preferredWidth: root.timeColumnWidth
                        }
                        // Empty while the cue pass runs, rather than a 0
                        // that would read as "this track has no cues".
                        Label {
                            textFormat: Text.PlainText
                            objectName: "cueCountLabel"
                            visible: root.browseTier >= 2
                            text: scanController.cuesPending || trackDelegate.recording ? "" : cueCount
                            Layout.preferredWidth: root.cuesColumnWidth
                            Rectangle {
                                objectName: "rowCuesUnsaved"
                                visible: trackDelegate.cuesUnsaved
                                x: parent.contentWidth + Theme.scaled(4)
                                anchors.verticalCenter: parent.verticalCenter
                                width: Theme.scaled(8)
                                height: width
                                radius: width / 2
                                color: Theme.warnText
                                HoverHandler { id: cuesUnsavedHover }
                                ToolTip.visible: cuesUnsavedHover.hovered
                                ToolTip.delay: 400
                                ToolTip.text: "Hot cues not saved yet"
                            }
                        }
                        Label {
                            textFormat: Text.PlainText
                            objectName: "rowCell_plays"
                            visible: root.browseTier >= 2 && root.showPlayCount
                            text: trackDelegate.recording ? "" : playCount >= 0 ? playCount : "-"
                            Layout.preferredWidth: root.playsColumnWidth
                        }
                        // The header row's spacer, for the same tier.
                        Item {
                            visible: root.browseTier === 0
                            Layout.fillWidth: true
                        }
                        // The row's actions in one menu: merging, finding
                        // matches, and (a playlist shown) taking the
                        // track out of that playlist. A right
                        // click on the row, a press and hold and the Menu
                        // key open the same menu, so the narrowest list
                        // leaves the button out (#564).
                        IconToolButton {
                            id: rowMenuButton
                            objectName: "trackRowMenuButton"
                            visible: root.browseTier >= 1
                            text: "Track actions"
                            iconName: "application-menu"
                            Layout.preferredWidth: root.actionsColumnWidth
                            Layout.preferredHeight: root.rowButtonHeight(implicitHeight)
                            // By Tab on the current row only: the list is
                            // one stop, not one for every row in sight.
                            focusPolicy: trackDelegate.ListView.isCurrentItem ? Qt.TabFocus : Qt.NoFocus
                            enabled: !trackDelegate.awaitingRead
                            ToolTip.visible: hovered
                            ToolTip.text: trackDelegate.recording ? qsTr("Save as FLAC, show on the Recordings page")
                                : trackDelegate.importChangeId.length > 0 ? root.dontImportText(trackDelegate)
                                : "Merge, find matching tracks" + (root.shownPlaylist.length > 0
                                ? ", remove from this playlist" : "")
                            onClicked: root.openMenuOf(trackDelegate, rowMenuButton)
                            // Where the list is too narrow for the Cues
                            // column; on the arrow where it is too narrow
                            // for this button.
                            Rectangle {
                                parent: root.browseTier >= 1 ? rowMenuButton : rowDetailsButton
                                objectName: "rowCuesUnsavedNarrow"
                                visible: trackDelegate.cuesUnsaved && root.browseTier < 2
                                anchors.right: parent.right
                                anchors.top: parent.top
                                width: Theme.scaled(8)
                                height: width
                                radius: width / 2
                                color: Theme.warnText
                            }
                        }
                        // Opens the track's details, which come in from the
                        // right; lit on the row whose details are shown, and
                        // closes them there. Always in sight. No Tab stop of
                        // its own on every row.
                        Item {
                            Layout.preferredWidth: root.detailsColumnWidth
                            Layout.preferredHeight: root.rowButtonHeight(rowDetailsButton.implicitHeight)
                            // Under the button, whose own background a style
                            // draws as it likes.
                            Rectangle {
                                objectName: "rowDetailsShownMark"
                                anchors.fill: parent
                                visible: rowDetailsButton.shown
                                radius: Theme.cornerRadius
                                color: Theme.primary
                                border.color: Theme.accent
                                border.width: 1
                            }
                            IconToolButton {
                                id: rowDetailsButton
                                objectName: "trackRowDetailsButton"
                                anchors.fill: parent
                                readonly property bool shown: root.showsDetailsOf(trackDelegate)
                                text: shown ? qsTr("Close details of \"%1\"").arg(trackDelegate.title)
                                            : qsTr("Show details of \"%1\"").arg(trackDelegate.title)
                                iconName: "go-next"
                                iconColor: shown ? Theme.accent : Theme.text
                                focusPolicy: Qt.NoFocus
                                Accessible.checkable: true
                                Accessible.checked: rowDetailsButton.shown
                                // A row without details says why itself, over
                                // its whole width (waitTipShown above).
                                enabled: root.hasDetails(trackDelegate)
                                HoverHandler { id: rowDetailsHover }
                                ToolTip.visible: rowDetailsHover.hovered
                                ToolTip.delay: 400
                                ToolTip.text: shown ? qsTr("Close track details") : qsTr("Show track details")
                                onClicked: root.toggleDetails(trackDelegate)
                            }
                        }
                    }
                }

                // A search that matches nothing says so, and where: in the
                // playlist shown, or in the whole library.
                EmptyState {
                    objectName: "trackListEmptyState"
                    visible: trackListView.count === 0 && !scanController.busy
                    iconName: "edit-find"
                    readonly property bool tagLookedFor: !root.showingRecordings
                        && (searchField.text.length > 0 || root.shownMyTags.length > 0)
                    readonly property bool tagsUnread: root.myTagsUnreadHint.length > 0
                    text: (searchField.text.length === 0 ? (root.showingRecordings ? qsTr("No recordings found.")
                        : root.folderShown ? qsTr("No tracks under this folder.")
                        // One may be from a streaming service, and hidden.
                        : root.appSettingsController.hideStreamingTracks ? qsTr("No tracks found.")
                        : root.shownMyTags.length > 1 ? (tagsUnread ? qsTr("No track found with all of these tags.")
                                                                   : qsTr("No track has all of these tags."))
                        : root.shownMyTags.length > 0 ? (tagsUnread ? qsTr("No track found with this tag.")
                                                                    : qsTr("No track has this tag."))
                        : qsTr("No tracks found."))
                        : root.showingRecordings ? qsTr("No recordings match.")
                        : root.shownPlaylist.length > 0 ? qsTr("No tracks in this playlist match.")
                        : qsTr("No tracks match.")) + (tagLookedFor ? root.myTagsUnreadHint : "")
                }

                // Dropping a track of the playlist shown between two rows
                // moves it there: the drag item carries the
                // row's roles (Drag.keys ["seabass/track"]). Over the list
                // itself, not its content, so they stay put as it scrolls.
                DropArea {
                    id: trackDropArea
                    objectName: "trackDropArea"
                    parent: trackListView
                    anchors.fill: parent
                    // A folder's list takes nothing dropped on it, nor does a
                    // view's.
                    enabled: !root.folderShown && !root.viewShown
                    keys: ["seabass/track"]
                    // The page's drag card only, as the playlist rows.
                    onEntered: drag => {
                        if (!drag.source || drag.source.sourceId === undefined) {
                            drag.accepted = false;
                        }
                    }
                    // Several with some that the playlist shown lacks: those
                    // go to its end, and none is moved in it.
                    readonly property bool takesSeveral: trackDrag.several && root.shownPlaylist.length > 0
                        && trackDrag.missingFrom(root.shownPlaylist).length > 0
                    onDropped: (drop) => {
                        if (trackDropArea.takesSeveral) {
                            trackDrag.dropOn(root.shownPlaylist, root.dropSourceFor(root.shownPlaylist));
                            drop.accept(Qt.CopyAction);
                        } else if (dropGap.release()) {
                            drop.accept(Qt.MoveAction);
                        }
                    }
                }
                // Audio files from the computer dropped on the track
                // list (the track import): into the playlist shown, at the
                // row they are dropped before when the list is in the
                // playlist's own order, else at its end; into no playlist
                // on "All tracks". The list wears an outline meanwhile, and
                // a line marks the place.
                DropArea {
                    id: fileDropArea
                    objectName: "trackFileDropArea"
                    parent: trackListView
                    anchors.fill: parent
                    // On Own Recordings the files go into its playlist.
                    enabled: root.trackImportEnabled && !root.folderShown && !root.viewShown
                    keys: ["text/uri-list"]
                    // The place counts only where a row's place is its
                    // place in the playlist, and nothing staged moves it.
                    readonly property bool placed: root.shownPlaylist.length > 0 && dropGap.orderShown
                        && root.newPlaylistNames.indexOf(root.shownPlaylist) < 0
                        && (!root.showingRecordings || root.ownRecordingsPlaylistOnStick)
                    // The row the files would go before; the count for the end.
                    readonly property int targetIndex: {
                        if (!containsDrag || !placed) {
                            return -1;
                        }
                        const y = drag.y + trackListView.contentY;
                        const at = trackListView.indexAt(trackListView.width / 2, y);
                        if (at < 0 || at >= dropGap.rowCount) {
                            return dropGap.rowCount;
                        }
                        const row = trackListView.itemAtIndex(at);
                        return row !== null && y > row.y + row.height / 2 ? at + 1 : at;
                    }
                    readonly property real lineY: {
                        if (targetIndex < 0) {
                            return 0;
                        }
                        const last = targetIndex >= dropGap.rowCount;
                        const row = trackListView.itemAtIndex(last ? dropGap.rowCount - 1 : targetIndex);
                        return row === null ? 0 : row.y + (last ? row.height : 0) - trackListView.contentY;
                    }
                    onDropped: drop => {
                        if (!drop.hasUrls) {
                            return;
                        }
                        const to = fileDropArea.targetIndex;
                        drop.accept(Qt.CopyAction);
                        root.importFiles(drop.urls, root.shownPlaylist, false,
                                         to >= 0 && to < dropGap.rowCount ? to : -1);
                    }
                    Rectangle {
                        objectName: "trackFileDropOutline"
                        anchors.fill: parent
                        visible: fileDropArea.containsDrag
                        color: "transparent"
                        border.color: Theme.accent
                        border.width: 2
                        radius: Theme.cornerRadius
                    }
                    Rectangle {
                        objectName: "trackFileDropLine"
                        visible: fileDropArea.targetIndex >= 0
                        x: root.trackRowInset
                        width: parent.width - 2 * root.trackRowInset
                        y: Theme.snap(fileDropArea.lineY) - 1
                        height: 3
                        radius: 1
                        color: Theme.accent
                    }
                }
                PlaylistDropGap {
                    id: dropGap
                    objectName: "playlistDropGap"
                    parent: trackListView
                    anchors.fill: parent
                    rowHeight: root.rowHeight
                    draggedTrack: trackDropArea.containsDrag && !trackDropArea.takesSeveral ? trackDropArea.drag.source
                                                                                            : null
                    draggedIndex: draggedTrack && draggedTrack.sourceId !== undefined
                        ? scanController.tracks.indexOfSourceId(draggedTrack.sourceId) : -1
                    draggedRows: draggedTrack && trackDrag.several
                        ? trackDrag.tracks.map(track => scanController.tracks.indexOfSourceId(track.sourceId))
                            .filter(row => row >= 0).sort((a, b) => a - b) : []
                    playlist: root.shownPlaylist
                    // The playlist whole, in its own order: sorted, searched
                    // or with rows hidden, a row's place is not its place in
                    // the playlist.
                    orderShown: root.sortField === "playlist" && root.sortAscending && searchField.text.length === 0
                        && !root.appSettingsController.hideStreamingTracks
                    hovering: trackDropArea.containsDrag
                    pointerY: trackDropArea.drag.y
                    contentY: trackListView.contentY
                    originY: trackListView.originY
                    // The playlist's rows: Own Recordings' recordings come
                    // after them and have no place in it.
                    rowCount: trackListView.count - (root.showingRecordings ? scanController.recordingRowsShown : 0)
                    // A track from elsewhere gets a place too; the card then
                    // asks, holding the gap open meanwhile.
                    takesOtherTracks: true
                    heldIndex: trackDrag.confirming && trackDrag.targetIndex >= 0 ? trackDrag.targetIndex : root.settleGap
                    heldTrack: trackDrag.confirming && trackDrag.targetIndex >= 0 ? trackDrag : root.settleTrack
                    onPlaceRequested: toIndex => trackDrag.dropOn(root.shownPlaylist, root.dropSourceFor(root.shownPlaylist),
                                                                  toIndex)
                    onMoveRequested: (filePath, title, toIndex) => {
                        root.settle(dropGap.releasedIndex);
                        // More than its own move: others moved before it
                        // would not stay where they are shown.
                        const moves = trackDrag.filePath === filePath
                            ? scanController.movesToGap([trackDrag.sourceId], dropGap.releasedIndex) : [];
                        if (moves.length > 1) {
                            root.moveShownTracks(moves);
                            return;
                        }
                        root.playlistEditController.moveInPlaylist(root.rekordboxPath, root.enginePath,
                                                                   root.shownPlaylist, filePath, title, toIndex,
                                                                   root.playlistTitles(root.shownPlaylist));
                    }
                    onSeveralMoveRequested: gap => {
                        root.settle(dropGap.releasedIndex);
                        root.moveShownTracks(scanController.movesToGap(trackDrag.tracks.map(track => track.sourceId), gap));
                    }
                }
            }

            // Step 1 of "Merge with...": search for the second track.
            // Deliberately searches ScanController's full unfiltered
            // m_allTracks (via findMergeCandidates()), never the page's
            // own filtered/sorted `tracks` model or scanController.search()
            // Typing here must not disturb whatever's shown on the page
            // underneath once this closes.
            PanelPopup {
                id: mergePickerPopup
                objectName: "mergePickerPopup"
                modal: true
                // Open long: the window's card holds its time (#546).
                onVisibleChanged: visible ? WindowToast.modalOpened(mergePickerPopup) : WindowToast.modalClosed(mergePickerPopup)
                Component.onDestruction: WindowToast.modalClosed(mergePickerPopup)
                focus: true
                // Centred on the window, like every dialog.
                parent: Overlay.overlay
                x: parent ? Theme.snap((parent.width - width) / 2) : 0
                y: parent ? Theme.snap((parent.height - height) / 2) : 0
                width: 480
                height: 420

                property string trackASourceId: ""
                property string trackATitle: ""
                property string trackAArtist: ""

                function showFor(delegate) {
                    mergePickerPopup.trackASourceId = delegate.sourceId;
                    mergePickerPopup.trackATitle = delegate.title;
                    mergePickerPopup.trackAArtist = delegate.artist;
                    mergeSearchField.text = "";
                    mergeCandidatesList.model = [];
                    mergePickerPopup.open();
                    mergeSearchField.forceActiveFocus();
                }

                ColumnLayout {
                    anchors.fill: parent
                    spacing: 8

                    Label {
                        textFormat: Text.PlainText
                        Layout.fillWidth: true
                        wrapMode: Text.WordWrap
                        text: "Merge “" + mergePickerPopup.trackATitle + " - " + mergePickerPopup.trackAArtist + "” with:"
                        font.bold: true
                    }
                    TextField {
                        id: mergeSearchField
                        Layout.fillWidth: true
                        placeholderText: "Search title or artist..."
                        onTextChanged: mergeCandidatesList.model =
                            scanController.findMergeCandidates(text, mergePickerPopup.trackASourceId)
                    }
                    ListView {
                        id: mergeCandidatesList
                        interactive: contentHeight > height
                        Layout.fillWidth: true
                        Layout.fillHeight: true
                        clip: true
                        model: []
                        spacing: 2

                        ScrollBar.vertical: BigScrollBar {}

                        delegate: ItemDelegate {
                            width: ListView.view.width
                            required property var modelData

                            contentItem: ColumnLayout {
                                spacing: 1
                                Label {
                                    textFormat: Text.PlainText
                                    text: modelData.title + " - " + modelData.artist
                                    font.bold: true
                                    elide: Text.ElideRight
                                    Layout.fillWidth: true
                                }
                                Label {
                                    textFormat: Text.PlainText
                                    text: modelData.filePath
                                    color: Theme.textMuted
                                    elide: Text.ElideMiddle
                                    Layout.fillWidth: true
                                    font.pointSize: Theme.fontSmall
                                }
                            }
                            onClicked: {
                                var a = { sourceId: mergePickerPopup.trackASourceId, title: mergePickerPopup.trackATitle,
                                    artist: mergePickerPopup.trackAArtist };
                                mergePickerPopup.close();
                                mergeReviewPopup.showFor(a, modelData);
                            }
                        }

                        Label {
                            textFormat: Text.PlainText
                            anchors.centerIn: parent
                            visible: mergeSearchField.text.length === 0
                            text: "Type to search for the track to merge with."
                            color: Theme.textMuted
                        }
                        Label {
                            textFormat: Text.PlainText
                            anchors.centerIn: parent
                            visible: mergeSearchField.text.length > 0 && mergeCandidatesList.count === 0
                            text: "No matches."
                            color: Theme.textMuted
                        }
                    }
                    Button {
                        text: "Cancel"
                        Layout.alignment: Qt.AlignRight
                        onClicked: mergePickerPopup.close()
                    }
                }
            }

            // Step 2: review the plan (survivor, cues to merge, playlist
            // note) before actually applying, exactly the same
            // DuplicateCleanupPlanner output and apply() path Clean Up
            // Duplicates uses for an auto-detected group, just seeded with
            // this one manually-chosen pair via planManualMerge().
            PanelPopup {
                id: mergeReviewPopup
                objectName: "mergeReviewPopup"
                modal: true
                // Open long: the window's card holds its time (#546).
                onVisibleChanged: visible ? WindowToast.modalOpened(mergeReviewPopup) : WindowToast.modalClosed(mergeReviewPopup)
                Component.onDestruction: WindowToast.modalClosed(mergeReviewPopup)
                focus: true
                // Centred on the window, like every dialog.
                parent: Overlay.overlay
                x: parent ? Theme.snap((parent.width - width) / 2) : 0
                y: parent ? Theme.snap((parent.height - height) / 2) : 0
                width: 520

                property string trackALabel: ""
                property string trackBLabel: ""

                function showFor(trackA, trackB) {
                    mergeReviewPopup.trackALabel = trackA.title + " - " + trackA.artist;
                    mergeReviewPopup.trackBLabel = trackB.title + " - " + trackB.artist;
                    mergeController.planManualMerge(root.format, root.currentPath(), trackA.sourceId, trackB.sourceId);
                    mergeReviewPopup.open();
                }

                onClosed: root.rescan()

                ColumnLayout {
                    width: parent.width
                    spacing: 10

                    PageTitle {
                        text: "Merge Tracks"
                    }
                    Label {
                        textFormat: Text.PlainText
                        Layout.fillWidth: true
                        wrapMode: Text.WordWrap
                        color: Theme.textMuted
                        text: "“" + mergeReviewPopup.trackALabel + "” + “" + mergeReviewPopup.trackBLabel + "”"
                    }

                    RowLayout {
                        visible: mergeController.busy
                        Layout.alignment: Qt.AlignHCenter
                        spacing: 8
                        SeabassBusyIndicator { running: mergeController.busy; implicitWidth: 24; implicitHeight: 24 }
                        Label { textFormat: Text.PlainText; text: mergeController.writing ? "Merging..." : "Comparing tracks..."; color: Theme.textMuted }
                    }

                    Label {
                        textFormat: Text.PlainText
                        visible: mergeController.errorMessage.length > 0
                        text: mergeController.errorMessage
                        color: Theme.danger
                        wrapMode: Text.WordWrap
                        Layout.fillWidth: true
                    }
                    Label {
                        textFormat: Text.PlainText
                        visible: mergeController.statusMessage.length > 0
                        text: mergeController.statusMessage
                        color: Theme.good
                        wrapMode: Text.WordWrap
                        Layout.fillWidth: true
                    }

                    Repeater {
                        // statusMessage only ever gets set once apply()
                        // finishes, once it's non-empty, hide the plan
                        // preview even though apply() -> onWriteFinished()
                        // triggers its own trailing rescan() that briefly
                        // repopulates `plans` with the full auto-detected
                        // list (the same refresh CleanupPage.qml relies on
                        // after every apply, not worth special-casing
                        // away just for this dialog).
                        model: mergeController.statusMessage.length === 0
                            ? mergeController.plans : null

                        delegate: ColumnLayout {
                            id: planRow
                            Layout.fillWidth: true
                            spacing: 6

                            required property int index
                            required property var survivor
                            required property var toRemove
                            required property bool differs
                            required property string wastedBytesHuman
                            required property int newCueCount
                            required property bool included

                            RowLayout {
                                Layout.fillWidth: true
                                SeabassCheckBox {
                                    checked: planRow.included
                                    onToggled: mergeController.setIncluded(planRow.index, checked)
                                }
                                Label {
                                    textFormat: Text.PlainText
                                    text: "Keeps: " + planRow.survivor.title + " - " + planRow.survivor.artist
                                    font.bold: true
                                    elide: Text.ElideRight
                                    Layout.fillWidth: true
                                }
                            }
                            Label {
                                textFormat: Text.PlainText
                                text: planRow.wastedBytesHuman + " freed"
                                    + (planRow.newCueCount > 0 ? " - " + root.plural(planRow.newCueCount, "cue", "cues") + " merged onto the survivor" : "")
                                color: Theme.textMuted
                            }
                            Label {
                                textFormat: Text.PlainText
                                Layout.fillWidth: true
                                wrapMode: Text.WordWrap
                                text: "Cues: the kept copy keeps its own, and the removed copy's others are added to it, except a hot cue whose slot is taken or a memory cue within half a second of one it has. "
                                    + "No cues are added when the two copies could not be lined up, and a cue that would fall outside the kept copy is left out. "
                                    + "Every playlist the removed copy was in now points at the kept copy instead. "
                                    + "Not carried over yet: rating, color tag, genre and other tag fields."
                                color: Theme.textMuted
                                font.pointSize: Theme.fontSmall
                            }
                            Label {
                                textFormat: Text.PlainText
                                visible: planRow.differs
                                wrapMode: Text.WordWrap
                                Layout.fillWidth: true
                                text: "These copies differ in quality and length. The higher-bitrate copy isn't the "
                                    + "longest one. Check the box above if you still want to merge them."
                                color: Theme.conflictText
                            }
                        }
                    }

                    RowLayout {
                        Layout.fillWidth: true
                        Item { Layout.fillWidth: true }
                        Button {
                            text: "Merge These Tracks"
                            visible: mergeController.statusMessage.length === 0
                            enabled: !mergeController.busy && mergeController.includedCount > 0
                            onClicked: mergeController.apply()
                        }
                        Button {
                            text: mergeController.statusMessage.length > 0 ? "Done" : "Cancel"
                            enabled: !mergeController.writing
                            onClicked: mergeReviewPopup.close()
                        }
                    }
                }
            }
        }

        TrackDetailPanel {
            id: trackDetailPanel
            objectName: "trackDetailPanel"
            visible: root.trackPanelOpen
            SplitView.preferredWidth: root.detailsWidth
            SplitView.minimumWidth: 360
            addCueController: addCueController
            playbackController: root.playbackController
            trackEditController: root.hasTrackEditing ? root.trackEditController : null
            cuePadController: root.cuePadController
            repairer: root.trackImportController
            rekordboxPath: root.rekordboxPath
            enginePath: root.enginePath
            format: root.format
            libraryPath: root.currentPath()
            scanController: scanController
            keyNotation: root.appSettingsController.keyNotation
            appSettingsController: root.appSettingsController
            onCloseRequested: root.closeDetails()
            onRescanRequested: root.rescan()
            onMyTagPicked: key => root.showView(key)
        }

        // The Matching panel's pane: the page lives in it, and moves into
        // its own window (MatchingPopupWindow, #372) while that is open,
        // leaving this pane empty and out of the way.
        Item {
            id: matchingPanelPane
            objectName: "matchingPanelPane"
            visible: root.matchingBeside
            SplitView.preferredWidth: root.matchingWidth
            SplitView.minimumWidth: 420
        MatchingPage {
            id: matchingPage
            objectName: "matchingPage"
            anchors.fill: parent
            visible: root.matchingPanelOpen
            scanController: scanController
            keyNotation: root.appSettingsController.keyNotation
            browseSelectedPlaylistIndex: root.selectedPlaylistIndex
            pendingAdditions: root.pendingAdditions
            pendingRemovals: ("pendingRemovals" in root.playlistEditController) ? root.playlistEditController.pendingRemovals : ({})
            lastAddPlaylist: ("lastAddPlaylist" in root.playlistEditController) ? root.playlistEditController.lastAddPlaylist : ""
            anchorSourceId: root.anchorSourceId
            anchorTitle: root.anchorTitle
            anchorArtist: root.anchorArtist
            anchorKey: root.anchorKey
            anchorBpm: root.anchorBpm
            anchorArtworkPath: root.anchorArtworkPath
            anchorFallbackArtworkPath: root.anchorFallbackArtworkPath
            anchorPlaylistNames: root.anchorPlaylistNames
            experimentalFeaturesEnabled: root.appSettingsController.experimentalFeaturesEnabled === true
            mixFitController: scanController.mixFit
            onCloseRequested: {
                // The page is in its own window when that is open: the
                // Close there closes the window and the panel both.
                if (root.matchingPopup !== null) {
                    root.closeMatchingPopup();
                }
                root.matchingPanelOpen = false;
            }
            onPopupRequested: root.openMatchingPopup()
            onPopupDragStarted: payload => { root.lastMatchingDragPayload = payload; }
            // A track dragged onto the panel is the Source, as the edit
            // button of its row makes it.
            onAnchorDropped: track => root.setAnchor(track)
            onMenuRequested: (candidate, at) => root.openTrackMenu(candidate, at)
            trackDrag: root.trackDragCard
            // Just play it: the detail panel a Browse row opens shares
            // this side of the page with Matching, which stays.
            onPlayRequested: candidate => root.playbackController.load(root.format, root.currentPath(),
                candidate.sourceId, candidate.filePath, candidate.title, candidate.artist,
                candidate.artworkPath, candidate.cues)
        }
        } // Item matchingPanelPane
        } // SplitView
    }

    // A cancelled scan takes the user back to where they came from; the
    // next visit scans from scratch (nothing partial is ever kept).
    Connections {
        target: scanController
        function onScanCancelled() { root.StackView.view.pop(); }
        // The cues have landed in the rows (they update where they stand);
        // the details pane holds a copy of its track's, taken when it was
        // opened, so it is handed the real ones too. Only the cues: a cue
        // being placed there stays. So does the player, for a track
        // played before they landed: it takes them without stopping.
        function onTracksPublished(cuesLanded) {
            if (!cuesLanded) {
                return;
            }
            root.handThePlayerItsCues();
            if (!root.trackPanelOpen || trackDetailPanel.trackSourceId.length === 0) {
                return;
            }
            // From the whole library: a search made since may hide its row.
            const full = root.libraryRow(trackDetailPanel.trackSourceId);
            if (full !== null) {
                trackDetailPanel.trackCues = full.cues;
            }
        }
    }

    // While the drag card asks what a drop should do, a press anywhere
    // else lets it go and does nothing besides: the user is answering the
    // card, not carrying on with the page. Pressing the row again counts.
    MouseArea {
        objectName: "trackDropDismissArea"
        anchors.fill: parent
        z: trackDrag.z - 1
        visible: trackDrag.confirming
        acceptedButtons: Qt.AllButtons
        onPressed: trackDrag.close()
    }

    // A track dragged out of a playlist popup, over this page: a system
    // drag, taken only when it carries this page's token, and fed to the
    // drag card at this window's coordinates. A drag of the card's own
    // (from a row here) and anything else (files, text) pass by to the
    // drop areas under it.
    DropArea {
        id: popupDropArea
        objectName: "popupDropArea"
        anchors.fill: parent
        z: trackDrag.z + 10
        keys: ["seabass/track"]
        onEntered: drag => {
            if (drag.source === trackDrag || drag.hasUrls
                || !root.popupDropEnter(drag.x, drag.y, drag.getDataAsString("seabass/track"))) {
                drag.accepted = false;
                return;
            }
            drag.accept(drag.proposedAction);
        }
        onPositionChanged: drag => root.popupDropMove(drag.x, drag.y)
        onExited: root.popupDropExit()
        onDropped: drop => {
            if (root.popupDropRelease(drop.x, drop.y)) {
                drop.accept(drop.proposedAction);
            } else {
                drop.accepted = false;
            }
        }
    }

    TrackDragItem {
        id: trackDrag
        objectName: "trackDragItem"
        keyNotation: root.appSettingsController.keyNotation
        // Over the track list the card and the gap are one thing: while
        // the pointer waits out the gap's delay the card says to hold; once
        // the gap is open the faded row in it ("Move track here") is where
        // the track lands, and the card stands back, smaller and dimmed,
        // as the pointer. Only for a place that moves it: the gaps either
        // side of its own row say nothing.
        // Over a playlist that takes the drop, the card says so (the row
        // wears the outline too); over a place in the list that would
        // move the track, the gap is the sign.
        // A playlist the drag opened says so until the gap takes over.
        // Several that it lacks get no place in it, only its end.
        readonly property string openedHint: (trackDrag.several && trackDrag.missingFrom(root.springOpened).length > 0
            ? qsTr("Opened \"%1\": drop to add them at its end")
            : qsTr("Opened \"%1\": drop it where it goes")).arg(root.springOpened)
        hint: trackDrag.confirming ? ""
            : playlistSidebarList.hoveredDropTarget.length > 0
            ? (playlistSidebarList.hoveredDropTarget === root.springOpened
               ? trackDrag.openedHint
               : trackDrag.missingFrom(playlistSidebarList.hoveredDropTarget).length === 0
               ? qsTr("Already in \"%1\"").arg(playlistSidebarList.hoveredDropTarget)
               : qsTr("Drop to add to \"%1\"").arg(playlistSidebarList.hoveredDropTarget))
            : trackDropArea.containsDrag && trackDropArea.takesSeveral
            ? qsTr("Drop to add at the end of \"%1\"").arg(root.shownPlaylist)
            : dropGap.gapIndex < 0 && dropGap.hovering && dropGap.applies && dropGap.toIndexFor(dropGap.pending) >= 0
            ? (dropGap.addsTrack ? qsTr("Hold to add it here") : qsTr("Hold to move it here"))
            : dropGap.gapIndex < 0 && root.springOpened.length > 0
            ? trackDrag.openedHint : ""
        dimmed: dropGap.gapIndex >= 0
        leavesPlaylist: (playlist, filePath) => root.playlistEditController.isRemovalStaged(playlist, filePath) === true
            && root.leavesPlaylist(playlist, filePath)
        // Staged like an "Add to" from the row menu; Save writes it. Let go
        // at a place in the list, the add carries that place.
        onAddChosen: playlist => root.addDraggedTrack(playlist)
        // Shift or Ctrl at the drop skipped the question: say what it did
        // once the add is staged (the controller looks the playlist up
        // first, and may refuse or ask instead).
        onChosenAtDrop: (moved, playlist) => {
            // Of several the number staged by this drop: not one that waited
            // to be added before.
            const missing = trackDrag.missingFrom(playlist);
            const files = !trackDrag.several ? [trackDrag.filePath]
                : missing.map(track => track.filePath)
                    .filter(file => root.playlistEditController.isAdditionStaged(playlist, file) !== true);
            const title = trackDrag.title;
            const already = trackDrag.several ? trackDrag.tracks.length - missing.length : 0;
            const rest = [already === 0 ? ""
                          : already === 1 ? qsTr("1 is in it already and stays where it is.")
                          : qsTr("%1 are in it already and stay where they are.").arg(already),
                          trackDrag.leftOut].filter(sentence => sentence.length > 0);
            const main = trackDrag.several
                ? count => (count === 1 ? (moved ? qsTr("1 track moved to \"%1\"") : qsTr("1 track added to \"%1\""))
                                        : (moved ? qsTr("%1 tracks moved to \"%2\"") : qsTr("%1 tracks added to \"%2\""))
                                            .arg(count)).arg(playlist)
                : () => (moved ? qsTr("\"%1\" moved to \"%2\"") : qsTr("\"%1\" added to \"%2\"")).arg(title).arg(playlist);
            root.awaitedDropNote = {
                text: count => [main(count)].concat(rest).join("\n"),
                playlist: playlist, files: files, moveFrom: moved ? trackDrag.moveFrom : "",
                at: trackDrag.mapToItem(root, trackDrag.Drag.hotSpot.x, trackDrag.Drag.hotSpot.y)};
            dropNoteWait.restart();
        }
        // The halves staged in this order: the add is looked up first.
        // The removal from the source is staged with the add, after it,
        // or not at all when the add is not (see missingLibrariesDialog).
        onMoveChosen: (playlist, fromPlaylist) => root.addDraggedTrack(playlist, fromPlaylist)
        // Already in the playlist: a move to its last place, as a drag
        // within the playlist stages it.
        onMoveToEndChosen: playlist => {
            const moves = scanController.movesToEnd(playlist, trackDrag.filePath);
            if (moves.length > 1) {
                root.playlistEditController.moveTracksInPlaylist(root.rekordboxPath, root.enginePath, playlist, moves,
                                                                 root.playlistTitles(playlist));
                return;
            }
            // Of the rows as shown: places count those to be taken out too.
            const count = scanController.playlistTracks(playlist).length
                || (scanController.playlistTrackCounts[playlist] ?? 0) + playlistSidebarList.trackCountChange(playlist);
            root.playlistEditController.moveInPlaylist(root.rekordboxPath, root.enginePath, playlist,
                                                       trackDrag.filePath, trackDrag.title, Math.max(0, count - 1),
                                                       root.playlistTitles(playlist));
        }
    }
    // What movesToGap() has for the playlist shown.
    function moveShownTracks(moves) {
        if (moves.length === 0
            || !root.playlistEditController.moveTracksInPlaylist(root.rekordboxPath, root.enginePath, root.shownPlaylist,
                                                                 moves, root.playlistTitles(root.shownPlaylist))) {
            root.settled();
        }
    }

    // While a track is dragged, the sidebar and the track list scroll when
    // the pointer is held at their top or bottom edge, so a playlist or a
    // place out of sight can still be reached. The pointer is the card's
    // hot spot; `x` and `y` are the card's, read so the binding follows it.
    function dragPointIn(view, x, y) {
        return trackDrag.mapToItem(view, trackDrag.Drag.hotSpot.x, trackDrag.Drag.hotSpot.y);
    }
    function dragIsOver(view, at) {
        return at.x >= 0 && at.x < view.width && at.y >= 0 && at.y < view.height;
    }
    DragAutoScroller {
        id: listAutoScroller
        objectName: "trackListAutoScroller"
        property point at: root.dragging ? root.dragPointIn(trackListView, trackDrag.x, trackDrag.y) : Qt.point(-1, -1)
        view: trackListView
        active: root.dragging && root.dragIsOver(trackListView, at)
        pointerY: at.y
    }
    DragAutoScroller {
        id: sidebarAutoScroller
        objectName: "sidebarAutoScroller"
        property point at: root.dragging ? root.dragPointIn(playlistSidebarList, trackDrag.x, trackDrag.y)
                                         : Qt.point(-1, -1)
        view: playlistSidebarList
        active: root.dragging && root.dragIsOver(playlistSidebarList, at)
        pointerY: at.y
    }

    // One add, at the place the track was let go when it was (-1: at the
    // end): one change on the Save button, not an add and a move.
    function addDraggedTrack(playlist, moveFrom) {
        if (trackDrag.targetIndex >= 0) {
            root.settle(trackDrag.targetIndex);
        }
        const asked = trackDrag.several
            ? root.addTracksToPlaylist(playlist, trackDrag.missingFrom(playlist), moveFrom ?? "")
            : root.addTrackToPlaylist(playlist, trackDrag.filePath, trackDrag.title, trackDrag.targetIndex,
                                      moveFrom ?? "");
        if (!asked) {
            // Refused at once: nothing was staged, nothing to say.
            root.forgetAwaitedDropNote();
            root.settled();
        }
    }

    BusyOverlay {
        anchors.fill: parent
        busy: scanController.busy
        current: scanController.scanCurrent
        total: scanController.scanTotal
        label: "Scanning library..."
        cancellable: scanController.scanCancellable
        onCancelRequested: scanController.cancelScan()
    }
}
