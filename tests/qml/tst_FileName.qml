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

    // Several copies' names (#606).
    function test_ofSeveral_data() {
        return [
            {tag: "names that differ", windows: false, paths: ["/m/A/a.mp3", "/m/B/b.mp3"], names: ["a.mp3", "b.mp3"]},
            {tag: "equal names", windows: false, paths: ["/m/Live/a.mp3", "/m/Studio/a.mp3"],
             names: ["Live/a.mp3", "Studio/a.mp3"]},
            {tag: "equal last folders", windows: false, paths: ["/m/One/CD 1/a.mp3", "/m/Two/CD 1/a.mp3"],
             names: ["One/CD 1/a.mp3", "Two/CD 1/a.mp3"]},
            {tag: "only two of three alike", windows: false, paths: ["/m/A/a.mp3", "/m/B/a.mp3", "/m/B/b.mp3"],
             names: ["A/a.mp3", "B/a.mp3", "b.mp3"]},
            {tag: "each as much as it needs", windows: false, paths: ["/m/One/CD/a.mp3", "/m/Two/CD/a.mp3", "/m/X/a.mp3"],
             names: ["One/CD/a.mp3", "Two/CD/a.mp3", "X/a.mp3"]},
            {tag: "another depth", windows: false, paths: ["/m/a.mp3", "/m/A/B/a.mp3"], names: ["m/a.mp3", "B/a.mp3"]},
            {tag: "one folder ends the other", windows: false, paths: ["/A/a.mp3", "/m/A/a.mp3"],
             names: ["/A/a.mp3", "m/A/a.mp3"]},
            {tag: "a backslash in a name", windows: false, paths: ["/m/A\\a.mp3", "/m/B/a.mp3"],
             names: ["A\\a.mp3", "a.mp3"]},
            {tag: "windows", windows: true, paths: ["E:\\Live\\a.mp3", "E:\\Studio\\a.mp3"],
             names: ["Live\\a.mp3", "Studio\\a.mp3"]},
            {tag: "windows, equal last folders", windows: true, paths: ["E:\\One\\CD 1\\a.mp3", "E:/Two/CD 1/a.mp3"],
             names: ["One\\CD 1\\a.mp3", "Two/CD 1/a.mp3"]},
            {tag: "windows, two drives", windows: true, paths: ["D:\\a.mp3", "E:\\a.mp3"], names: ["D:\\a.mp3", "E:\\a.mp3"]},
            {tag: "windows, one file in both slashes", windows: true, paths: ["E:\\A/a.mp3", "E:/A\\a.mp3", "E:/B/a.mp3"],
             names: ["A/a.mp3", "A\\a.mp3", "B/a.mp3"]},
            {tag: "windows, one file in other capitals", windows: true, paths: ["E:\\A\\a.mp3", "e:/a/A.mp3"],
             names: ["a.mp3", "A.mp3"]},
            {tag: "one without a path", windows: false, paths: ["", "/m/a.mp3"], names: ["", "a.mp3"]},
            {tag: "none", windows: false, paths: [], names: []},
        ];
    }

    function test_ofSeveral(row) {
        compare(FileName.tellingNames(row.paths, row.windows), row.names);
    }
}
