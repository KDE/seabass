// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import SeabassGui

// What StickOffers has to say about a stick, on the start page and on the
// folder player's (#553).
AskStrip {
    id: root
    // The window's StickOffers; null where a page is used without one.
    property var offers: null
    readonly property var offer: root.offers !== null && root.offers !== undefined ? root.offers.offer : null

    objectName: "stickOfferStrip"
    visible: root.offer !== null
    title: root.offer?.title ?? ""
    text: root.offer?.text ?? ""
    acceptText: "Show the Tools"
    // An unfinished save or restore is not put off.
    declineText: root.offer?.kind === "stick" ? "Not Now" : ""
    onAccepted: root.offers.showTools()
    onDeclined: root.offers.notNow()
}
