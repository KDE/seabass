// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtTest
import SeabassGui

// FormatLabels, headless: the one place a format's display name and the
// product names come from (#358). The names are spelled once in
// domain/product_names.hpp; this pins what QML gets: "Engine DJ" as the
// format's name in a list or combo, "Engine DJ OS" only for the
// players' system, and "rekordbox" lowercase everywhere.
TestCase {
    name: "FormatLabels"
    width: 400
    height: 300
    visible: true
    when: windowShown

    function test_productNames() {
        compare(FormatLabels.engineDj, "Engine DJ");
        compare(FormatLabels.engineDjLibrary, "Engine DJ library");
        compare(FormatLabels.engineDjOs, "Engine DJ OS");
        compare(FormatLabels.engineDjDesktop, "Engine DJ Desktop");
        compare(FormatLabels.rekordbox, "rekordbox");
    }

    function test_formatLabels() {
        compare(FormatLabels.label("engine"), "Engine DJ");
        compare(FormatLabels.label("rekordbox"), "DeviceLibrary");
        compare(FormatLabels.label("onelibrary"), "OneLibrary");
        compare(FormatLabels.label("disk"), "Not in any catalog");
    }
}
