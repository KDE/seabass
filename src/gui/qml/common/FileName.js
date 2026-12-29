// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

.pragma library

// The file name and the folder of a file's path, for showing or opening
// them. A library's paths have backslashes on Windows, and a person may type
// either slash there, so both separate. Elsewhere a backslash is a legal
// character of a name ("a\b.mp3" is one file), which the path alone does not
// tell: `onWindows` does, Qt.platform.os === "windows" for a page.

function lastSeparator(path, onWindows) {
    return onWindows ? Math.max(path.lastIndexOf("/"), path.lastIndexOf("\\")) : path.lastIndexOf("/");
}

function fileNameOf(path, onWindows) {
    return path.substring(lastSeparator(path, onWindows) + 1);
}

// Without its last separator, but for a root ("/", "C:\"). A path without a
// folder is returned as it is.
function folderOf(path, onWindows) {
    const at = lastSeparator(path, onWindows);
    if (at < 0) {
        return path;
    }
    const isRoot = at === 0 || (onWindows && at === 2 && path[1] === ":");
    return path.substring(0, isRoot ? at + 1 : at);
}
