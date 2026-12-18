// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtQuick.Window
import SeabassGui

// The Matching panel opened as a window of its own (the panel header's
// "Open as popup", as "Open playlist as popup" does for playlists, see
// PlaylistPopupWindow.qml): the page itself moves into this window
// (ScanPage reparents it, adopt() below), so the Source, the filters
// and the results are the panel's own and stay in step with Browse.
// Closing the window moves the page back to the panel; closing Browse
// closes this window with it (it is a child of the page).
//
// A result dragged out of this window is a system drag of mime type
// seabass/track whose text is JSON {token, playlist: "matching", track}
// (see MatchingPage's rows): the window system carries it, and Browse's
// popupDropArea takes it when the token is its own, as for a playlist
// popup. A track dropped on this window (from any popup of the same
// page) becomes the Source: sourceDropped carries the payload to Browse.
Window {
    id: root
    objectName: "matchingPopupWindow"

    // The ScanPage, which owns the page while the window is closed, the
    // drag card, and the panel pane the page goes back to.
    property var host: null
    // Put in every drag's payload: Browse takes only its own.
    property string dragToken: ""
    // The MatchingPage while it is in this window.
    property var adoptedPage: null
    // A track was dropped on the window: its seabass/track payload.
    signal sourceDropped(string payload)

    title: qsTr("Matching Tracks")
    width: Theme.scaled(560)
    height: Theme.scaled(620)
    minimumWidth: Theme.scaled(360)
    minimumHeight: Theme.scaled(200)
    // Over Browse through transientParent (set by the page), not through
    // a stays-on-top hint: Wayland ignores that, and elsewhere it would
    // keep the window over every other program too.
    flags: Qt.Tool | Qt.WindowTitleHint | Qt.WindowCloseButtonHint | Qt.WindowSystemMenuHint
    color: Theme.background
    visible: false

    // The page moves in: it fills the window and its rows drag out as
    // system drags with this window's token.
    function adopt(page) {
        root.adoptedPage = page;
        page.parent = root.contentItem;
        page.inPopup = true;
        page.popupDragToken = root.dragToken;
        root.show();
        root.raise();
        root.requestActivate();
    }
    // The window closes: the page goes back to the panel in Browse.
    function releasePage() {
        if (root.adoptedPage === null || !root.host) {
            return;
        }
        const page = root.adoptedPage;
        root.adoptedPage = null;
        page.inPopup = false;
        page.popupDragToken = "";
        page.parent = root.host.matchingPanelPane;
    }

    // Escape closes the window, as its title bar's close button does: the
    // page goes back to the panel (closing() reaches ScanPage).
    Shortcut {
        sequence: "Esc"
        onActivated: root.close()
    }

    // A track dropped on the window becomes the Source: a system drag of
    // seabass/track carrying this page's token, from any popup of this
    // page. Anything else (files, text, another program) passes by.
    DropArea {
        objectName: "matchingPopupDropArea"
        anchors.fill: parent
        z: 1000
        keys: ["seabass/track"]
        onDropped: drop => {
            const payload = drop.getDataAsString("seabass/track");
            let data = null;
            try {
                data = JSON.parse(payload);
            } catch (e) {
                data = null;
            }
            if (data && data.token === root.dragToken && data.track) {
                drop.accept(drop.proposedAction);
                root.sourceDropped(payload);
            } else {
                drop.accepted = false;
            }
        }
    }
}
