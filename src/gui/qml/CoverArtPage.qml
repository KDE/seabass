// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import SeabassGui
import "common/SaveSummary.js" as SaveSummary

// Cover art, from Library Health's own card: what a player can find, what
// it cannot, and the one action that fixes it.
//
// Its own page rather than a row among the missing-file findings, because
// it is a property of the Engine library as a whole and it is the fault
// nobody goes looking for: the art simply never appears on the player.
// The fix is one press -- stage, save, read the summary, back to the hub
// with its cards already re-counted.
Page {
    id: root
    required property string stickLabel
    required property string rekordboxPath
    required property string enginePath

    // A count with its noun in English, singular or plural.
    function plural(n, one, many) {
        return n === 1 ? "1 " + one : n + " " + many;
    }

    // Library Health hands over the controller that just scanned this
    // library, so this page reports that scan rather than repeating work
    // that reads three catalogs. Opened on its own, it scans for itself.
    // Object-typed and read through ?., for the reason HealthCheckPage
    // gives: the hub's controller can go before this page does.
    property QtObject sharedController: null
    readonly property QtObject consistencyController: root.sharedController !== null
        ? root.sharedController : ownController

    LibraryConsistencyController {
        id: ownController
    }

    EditSessionHost {
        id: editHost
        objectName: "coverArtEditHost"
        // Back to the hub once the save the user asked for has been read,
        // with its cards re-counted from what was just written. Only then:
        // a cancelled or failed save leaves the page as it is.
        //
        // A save that landed whole opens no summary to read (#113): the
        // page goes back at once and the hub says what was written with
        // its toast, since this page and anything shown on it are gone.
        quietCleanSaves: true
        onSummaryDismissed: {
            if (consistencyController?.artworkRepairStaged) {
                return;
            }
            const view = root.StackView.view;
            // Save in the unsaved-changes dialog on the way out: the leave
            // the user asked for has already gone (Back to the hub, Home to
            // Home), and going back again would land a page short of it. The
            // host says that save where the user now is.
            if (!view || root.StackView.status !== StackView.Active) {
                return;
            }
            const summary = editHost.session ? editHost.session.lastSummary : null;
            const said = summary && summary.written > 0 && editHost.landsQuietly(summary)
                ? SaveSummary.wholeSaveText(summary) : "";
            view.pop();
            const below = view.currentItem;
            if (said.length > 0 && below && typeof below.sayDone === "function") {
                // Where it went, so the card names the stick (#546).
                below.sayDone(said, {savedTo: root.enginePath.length > 0 ? root.enginePath : root.rekordboxPath});
            }
        }
        feature: "library-health"
        anchors.fill: parent
        libraryId: typeof EditSessionRegistry !== "undefined"
            ? EditSessionRegistry.libraryIdForPath(root.enginePath.length > 0 ? root.enginePath : root.rekordboxPath) : ""
        stickLabel: root.stickLabel
        rekordboxPath: root.rekordboxPath
        enginePath: root.enginePath
        saveLabel: "Fix Cover Art"
    }

    // The window's line about a stick changed elsewhere (OldRowsLine, #628).
    readonly property bool showsReadBelow: root.sharedController !== null
    function leaveForStart() { editHost.requestLeave(() => root.StackView.view.pop(null)); }

    Component.onCompleted: {
        if (root.sharedController === null || root.sharedController === undefined) {
            consistencyController?.scan(root.rekordboxPath, root.enginePath);
        }
    }

    header: ToolBar {
        leftPadding: 0
        rightPadding: 0
        topPadding: 0
        bottomPadding: Theme.headerBottomPadding
        background: Rectangle { color: Theme.surface }

        RowLayout {
            anchors.fill: parent
            anchors.margins: Theme.pageMargin
            spacing: 12

            // One level up is Library Health, so the middle segment
            // names it, as on every other check's page (HealthCheckPage).
            BackBreadcrumb {
                stack: root.StackView.view
                stickLabel: root.stickLabel
                middleLabel: "Library Health"
                title: "Cover Art"
                backEnabled: !consistencyController?.busy && !consistencyController?.writing
                backWhileBackgroundSave: editHost.backgroundSaveRunning && !(consistencyController?.busy ?? false)
                onHomeRequested: editHost.requestLeave(() => root.StackView.view.pop(null))
                onBackRequested: editHost.requestLeave(() => root.StackView.view.pop())
            }
            Item { Layout.fillWidth: true }
        }
    }

    ColumnLayout {
        anchors.fill: parent
        anchors.margins: Theme.pageMargin
        spacing: 12

        Label {
            textFormat: Text.PlainText
            objectName: "coverArtHeadline"
            Layout.fillWidth: true
            wrapMode: Text.WordWrap
            font.family: Theme.titleFamily
            font.pointSize: Theme.subtitleSize
            text: consistencyController?.busy
                ? "Checking where each Engine track's cover art is stored..."
                : consistencyController?.artworkError.length > 0
                    ? "Seabass could not check this library's cover art"
                    : consistencyController?.artworkTracksWithArt === 0
                        ? "No Engine library on this stick, or no track carries cover art."
                        : consistencyController?.artworkUnreadableCount === 0
                            ? (consistencyController?.artworkPlayerOnlyCount > 0
                                ? consistencyController?.artworkPlayerOnlyCount + " of "
                                  + consistencyController?.artworkTracksWithArt + " Engine "
                                  + (consistencyController?.artworkPlayerOnlyCount === 1
                                      ? "track shows its cover on a Denon player and not in Engine DJ"
                                      : "tracks show their cover on a Denon player and not in Engine DJ")
                                : consistencyController?.artworkUncheckedCount === 0
                                ? "Every Engine track's cover art is stored where a player can find it."
                                : root.plural(consistencyController?.artworkUncheckedCount, "stored cover",
                                              "stored covers") + " could not be read to check them")
                            : (consistencyController?.artworkOtherCoverCount ?? 0) > 0
                            ? consistencyController?.artworkUnreadableCount + " of "
                              + consistencyController?.artworkTracksWithArt + " Engine "
                              + (consistencyController?.artworkUnreadableCount === 1
                                  ? "track shows another picture on a player than rekordbox has"
                                  : consistencyController?.artworkUnreadableCount === consistencyController?.artworkOtherCoverCount
                                  ? "tracks show another picture on a player than rekordbox has"
                                  : "tracks have a cover no player can show, or another picture than rekordbox has")
                            : consistencyController?.artworkUnreadableCount + " of "
                              + consistencyController?.artworkTracksWithArt + " Engine "
                              + (consistencyController?.artworkUnreadableCount === 1
                                  ? "track has cover art no player can show"
                                  : "tracks have cover art no player can show")
        }

        Label {
            textFormat: Text.PlainText
            objectName: "coverArtExplanation"
            Layout.fillWidth: true
            wrapMode: Text.WordWrap
            color: Theme.textMuted
            visible: text.length > 0
            // One self-contained sentence per fault, each carrying its own
            // advice: an imported path is repairable from the rekordbox art
            // beside it, a missing cached file is a row that is already
            // right whose image was deleted, and a row with no hash has
            // nothing to look for at all.
            text: {
                if (consistencyController?.busy) {
                    return "";
                }
                if (consistencyController?.artworkError.length > 0) {
                    return consistencyController?.artworkError;
                }
                var imported = consistencyController?.artworkImportedCount;
                var missing = consistencyController?.artworkMissingFileCount;
                var broken = consistencyController?.artworkBrokenRowCount;
                var fixable = consistencyController?.artworkRepairableCount;
                var parts = [];
                const playerOnly = consistencyController?.artworkPlayerOnlyCount;
                const notCompared = consistencyController?.artworkNotComparedCount ?? 0;
                const toCopy = consistencyController?.artworkPlayerOnlyToCopyCount ?? 0;
                if (playerOnly > 0) {
                    const label = consistencyController?.artworkPlayerOnlyLabel;
                    if (label.length > 0) {
                        parts.push(playerOnly + " covers are shown by a player only while this stick is called "
                            + label + ".");
                    }
                    parts.push(playerOnly + " keep their cover as the path a Denon player wrote when it imported "
                        + "the rekordbox library (/media/<stick name>/PIONEER/Artwork/...). Every Denon player "
                        + "mounts the stick there and shows them, for as long as the stick keeps its name. Engine "
                        + "DJ on a computer does not."
                        + (toCopy === 0 ? "" : (notCompared > 0 ? " " : " Nothing is broken; ") + "Seabass can copy "
                            + (toCopy === playerOnly ? "them" : toCopy + " of them")
                            + " into Engine Library/Artwork so they show everywhere."));
                    if (notCompared > 0) {
                        parts.push(notCompared + (notCompared === 1 ? " of these does not match" : " of these do not match")
                            + " rekordbox's own list on this stick, or could not be compared with it, so "
                            + "Seabass cannot tell whether each is the right cover."
                            + (toCopy > playerOnly - notCompared
                                ? " Where there is nothing to compare with and the song has its cover inside it, Seabass "
                                  + "copies that one." : "")
                            + (toCopy < playerOnly
                                ? " " + (playerOnly - toCopy) + " of them stay as they are, so they can still be "
                                  + "checked later." : "")
                            + " If one is wrong, import the rekordbox library again on the player.");
                    }
                }
                const otherCover = consistencyController?.artworkOtherCoverCount ?? 0;
                if (otherCover > 0) {
                    parts.push(root.plural(otherCover, "shows", "show") + " another picture on a player than rekordbox "
                        + "has for the song. Most likely rekordbox has numbered this stick's pictures anew since the "
                        + "player imported them. Seabass puts back the cover rekordbox has for the same song.");
                }
                const unknown = consistencyController?.artworkCoverUnknownCount ?? 0;
                if (unknown > 0) {
                    parts.push(root.plural(unknown, "points", "point") + " at a picture on another stick or computer, and "
                        + "Seabass cannot tell which cover belongs to the song. This stick has a picture with the same "
                        + "number, but rekordbox gives out new numbers with every export, so it may be another song's. "
                        + "Nothing is changed for these. To get the right cover, export the song to this stick again in "
                        + "rekordbox, or put a cover into the song's own tags, and check again here.");
                }
                if (imported > 0) {
                    parts.push(imported + " point at a folder on the computer that ran Engine's "
                        + "\"import rekordbox library\", which a player does not have."
                        + (fixable > 0
                            ? " Seabass takes the cover rekordbox has for the same song on this stick, or else "
                              + "the one in the song itself or in a stick backup on this computer, and stores it the "
                              + "way Engine stores its own."
                            : " No other copy of their covers was found, so Seabass cannot put them back; "
                              + "re-importing in Engine DJ would rebuild them."));
                }
                if (missing > 0) {
                    parts.push(missing + " are stored the way Engine stores its own, but the image file is gone "
                        + "from Engine Library/Artwork. Engine DJ writes those again the next time it analyses "
                        + "or re-imports them.");
                }
                var emptied = consistencyController?.artworkEmptyFileCount;
                if (emptied > 0) {
                    parts.push(emptied + " have their image file sitting in Engine Library/Artwork with nothing in "
                        + "it: the name is right and the file is empty, which is what a stick pulled out "
                        + "mid-write leaves behind. A player draws its own grey placeholder for those, so they "
                        + "look like art that was never there. Engine DJ writes them again when it next analyses "
                        + "or re-imports those tracks.");
                }
                if (broken > 0) {
                    parts.push(broken + " point at an art row with nothing in it, so there is no name to look the "
                        + "image up by. The track still says which file it is, though, so a cover can come back from "
                        + "the file's own tags or from a backup that knows it.");
                }
                const emptyInDatabase = consistencyController?.artworkEmptyInDatabaseCount;
                if (emptyInDatabase > 0) {
                    parts.push(emptyInDatabase + " keep their cover inside the Engine database, the way older "
                        + "Engine libraries do, and the image stored there is empty. Seabass fills it in; a track "
                        + "that shares its row with others gets a row of its own in the database instead.");
                }
                const leftAlone = consistencyController?.artworkLeftAloneCount;
                if (leftAlone > 0) {
                    parts.push(leftAlone + " keep their cover inside the Engine database in a form Seabass leaves "
                        + "alone: an image in a format players may not show, or data that is no picture. Seabass "
                        + "never writes over those.");
                }
                const unchecked = consistencyController?.artworkUncheckedCount;
                if (unchecked > 0) {
                    parts.push("Seabass could not read the stored cover of " + unchecked + " to check it. "
                        + "Nothing is changed for those; a later check may read them.");
                }
                if (consistencyController?.artworkUnreadableCount > 0) {
                    const backupProblem = consistencyController?.artworkBackupProblem ?? "";
                    parts.push(fixable > 0
                        ? fixable + " of " + consistencyController?.artworkUnreadableCount + " can be put back: Seabass "
                          + "takes the image from the rekordbox art on this stick, the track's own tags, or a stick "
                          + "backup on this computer, whichever still has a copy, in that order."
                        : backupProblem.length > 0
                        ? "None of them has a copy left on this stick or in the tracks themselves."
                        : "None of them has a copy left on this stick, in the tracks themselves, or in a backup on this "
                          + "computer. Re-importing or re-analysing in Engine DJ is what would rebuild them.");
                    if (backupProblem.length > 0) {
                        parts.push(backupProblem);
                    }
                }
                return parts.join(" ");
            }
        }

        RowLayout {
            Layout.fillWidth: true
            Layout.topMargin: 6
            spacing: Theme.rowSpacing

            Button {
                objectName: "fixCoverArtButton"
                text: consistencyController?.artworkRepairStaged ? "Unstage" : "Fix Cover Art"
                visible: consistencyController?.artworkRepairableCount > 0
                    || (consistencyController?.artworkRepairStaged ?? false)
                // Staging a fix onto a stick that refuses writes only
                // moves the failure to the Save press.
                enabled: !consistencyController?.busy && !consistencyController?.writing
                    && !consistencyController?.stickReadOnly
                ToolTip.visible: hovered
                ToolTip.text: consistencyController?.stickReadOnly
                    ? "This stick cannot be written to. Library Health says why, and what to do."
                    : consistencyController?.artworkRepairStaged
                    ? "Take this back out of the changes to save"
                    : "Stage copying each image into Engine Library/Artwork and pointing the track at it, or into "
                        + "the database for a library that keeps its covers there. Save writes it to the stick."
                // Staging only. Save is the press that writes, like
                // everywhere else in this app.
                onClicked: consistencyController?.artworkRepairStaged
                    ? consistencyController?.unstageArtworkRepair()
                    : consistencyController?.repairArtwork()
            }
            Button {
                objectName: "embedCoverArtButton"
                text: "Copy Covers Into the Library"
                visible: (consistencyController?.artworkPlayerOnlyToCopyCount ?? 0) > 0
                    && !(consistencyController?.artworkRepairStaged ?? false)
                enabled: !consistencyController?.busy && !consistencyController?.writing
                    && !consistencyController?.stickReadOnly
                ToolTip.visible: hovered
                ToolTip.text: consistencyController?.stickReadOnly
                    ? "This stick cannot be written to. Library Health says why, and what to do."
                    : "Stage copying each cover into Engine Library/Artwork and pointing the track at it, the way "
                      + "Engine stores its own, so Engine DJ on a computer shows them too. Save writes it."
                onClicked: consistencyController?.embedPlayerOnlyArtwork()
            }
            Label {
                textFormat: Text.PlainText
                objectName: "coverArtStagedNote"
                visible: consistencyController?.artworkRepairStaged ?? false
                color: Theme.warnText
                text: "staged, not saved yet. Press Save to write it to the stick"
            }
            Item { Layout.fillWidth: true }
        }

        Label {
            textFormat: Text.PlainText
            objectName: "coverArtNothingToDo"
            Layout.fillWidth: true
            wrapMode: Text.WordWrap
            color: Theme.textMuted
            visible: !consistencyController?.busy && consistencyController?.artworkUnreadableCount > 0
                && consistencyController?.artworkRepairableCount === 0
            text: "There is nothing for Seabass to copy in here, so this page has no action to offer."
        }

        Item { Layout.fillHeight: true }
    }

    BusyOverlay {
        anchors.fill: parent
        busy: consistencyController?.busy ?? false
        current: consistencyController?.scanCurrent ?? 0
        total: consistencyController?.scanTotal ?? 0
        label: "Checking cover art..."
        currentItem: consistencyController?.scanPhase ?? ""
        cancellable: consistencyController?.scanCancellable ?? false
        onCancelRequested: consistencyController?.cancelScan()
    }
}
