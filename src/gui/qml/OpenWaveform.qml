// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

pragma Singleton
import QtQuick

// The zoomed waveform that is open, if one is (#498). It is modal, so the page
// under it gets no clicks and no keys: EditSessionHost puts its Save button
// into it, onto `popup.savePlace`, for as long.
QtObject {
    property var popup: null
}
