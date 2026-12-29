// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtTest
import "../../src/gui/qml/common/FileName.js" as FileName

// The name and the folder a page takes from a file's path: on Windows both
// slashes separate, elsewhere a backslash belongs to the name. Both rules
// are tried on every system.
TestCase {
    name: "FileName"

    function test_ofAPath_data() {
        return [
            {tag: "windows", path: "C:\\Music\\a.mp3", windows: true, name: "a.mp3", folder: "C:\\Music"},
            {tag: "windows, slashes", path: "C:/Music/a.mp3", windows: true, name: "a.mp3", folder: "C:/Music"},
            {tag: "windows, slash last", path: "C:\\Music/a.mp3", windows: true, name: "a.mp3", folder: "C:\\Music"},
            {tag: "windows, backslash last", path: "C:/Music\\a.mp3", windows: true, name: "a.mp3", folder: "C:/Music"},
            {tag: "windows, on the drive", path: "D:\\a.zip", windows: true, name: "a.zip", folder: "D:\\"},
            {tag: "windows, a share", path: "\\\\nas\\music\\a.mp3", windows: true, name: "a.mp3",
             folder: "\\\\nas\\music"},
            {tag: "elsewhere", path: "/home/dj/a.mp3", windows: false, name: "a.mp3", folder: "/home/dj"},
            {tag: "elsewhere, backslash in the name", path: "/home/dj/a\\b.mp3", windows: false, name: "a\\b.mp3",
             folder: "/home/dj"},
            {tag: "elsewhere, at the root", path: "/a.zip", windows: false, name: "a.zip", folder: "/"},
            {tag: "a name alone", path: "a.mp3", windows: true, name: "a.mp3", folder: "a.mp3"},
            {tag: "nothing", path: "", windows: true, name: "", folder: ""},
        ];
    }

    function test_ofAPath(row) {
        compare(FileName.fileNameOf(row.path, row.windows), row.name);
        compare(FileName.folderOf(row.path, row.windows), row.folder);
    }
}
