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

// Where each part of the path begins.
function partStarts(path, onWindows) {
    const starts = [];
    for (let i = 0; i < path.length; ++i) {
        const separates = c => c === "/" || (onWindows && c === "\\");
        if (!separates(path[i]) && (i === 0 || separates(path[i - 1]))) {
            starts.push(i);
        }
    }
    return starts;
}

// The names of several files, each with as much of its folder before it as
// tells it from the others: "a.mp3", or "Live/a.mp3" and "Studio/a.mp3".
// Where one's folder is the end of another's, there is no more to add to it,
// and it is its whole path. A path given twice, on Windows also in other
// slashes or capitals, is one file, which no folder tells from itself.
function tellingNames(paths, onWindows) {
    const files = paths.map(path => {
        const starts = partStarts(path, onWindows);
        const parts = starts.map((start, i) => {
            const part = path.substring(start, i + 1 < starts.length ? starts[i + 1] - 1 : path.length);
            return onWindows ? part.toLowerCase().replace(/[\\/]+$/, "") : part.replace(/\/+$/, "");
        });
        // From the end, so that one is the start of another when the paths
        // end alike.
        return {path: path, starts: starts, ending: parts.reverse()};
    });
    const endAlike = (a, b, count) => {
        for (let i = 0; i < count; ++i) {
            if (a.ending[i] !== b.ending[i]) {
                return false;
            }
        }
        return true;
    };
    return files.map(file => {
        const others = files.filter(other => other.ending.length !== file.ending.length
                                    || !endAlike(file, other, file.ending.length));
        for (let count = 1; count <= file.ending.length; ++count) {
            if (!others.some(other => endAlike(file, other, count))) {
                return file.path.substring(file.starts[file.starts.length - count]);
            }
        }
        return file.path;
    });
}
