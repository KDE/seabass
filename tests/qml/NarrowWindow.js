// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Whether a page's controls fit a narrow window (#616).
.pragma library

// Pages in the main window at its least width (Main.qml's minimumWidth), at that
// of the larger font, and wider.
function mainWindows() {
    return [{tag: "880", width: 880, points: 0}, {tag: "640", width: 640, points: 0},
            {tag: "896, larger font", width: 896, points: 14}];
}

// 340 is as narrow as #615 goes: a tiling window manager may force it.
function windows() {
    return [{tag: "880", width: 880, points: 0}, {tag: "620", width: 620, points: 0},
            {tag: "460", width: 460, points: 0}, {tag: "340", width: 340, points: 0},
            {tag: "880, larger font", width: 880, points: 14}, {tag: "460, larger font", width: 460, points: 14},
            {tag: "340, larger font", width: 340, points: 14}];
}

function isInside(item, outer) {
    for (let at = item.parent; at; at = at.parent) {
        if (at === outer) {
            return true;
        }
    }
    return false;
}

// What is wrong with the controls named, "" when nothing is: outside the
// page's margins, one over another, or a text cut or running out of its room.
// mayBeCut: texts that say the whole of it on hover.
function problems(testCase, page, names, margin, mayBeCut) {
    const wrong = [];
    const seen = [];
    for (const name of names) {
        const item = testCase.findChild(page, name);
        if (item === null) {
            wrong.push(name + " is not there");
            continue;
        }
        if (!item.visible) {
            wrong.push(name + " does not show");
            continue;
        }
        const at = item.mapToItem(page, 0, 0);
        const box = {name: name, item: item, left: at.x, top: at.y, right: at.x + item.width, bottom: at.y + item.height};
        if (item.width <= 0 || item.height <= 0) {
            wrong.push(name + " has no size");
        }
        // A flat button's words are on the left line, its padding outside it.
        const outside = item.flat === true ? item.leftPadding : 0;
        if (box.left < margin - outside - 0.5 || box.right > page.width - margin + 0.5) {
            wrong.push(name + " goes from " + box.left + " to " + box.right + " of " + page.width);
        }
        if (item.truncated === true && (mayBeCut || []).indexOf(name) < 0) {
            wrong.push(name + " is cut");
        }
        if (item.contentWidth !== undefined && item.truncated === false && item.contentWidth > item.width + 0.5) {
            wrong.push(name + "'s text is " + item.contentWidth + " wide in " + item.width);
        }
        for (const other of seen) {
            if (isInside(item, other.item) || isInside(other.item, item)) {
                continue;  // a row and what is in it
            }
            if (box.left < other.right - 0.5 && other.left < box.right - 0.5
                    && box.top < other.bottom - 0.5 && other.top < box.bottom - 0.5) {
                wrong.push(name + " is over " + other.name);
            }
        }
        seen.push(box);
    }
    return wrong.join("; ");
}

// The page at a width and in a font, laid out: the desktop's font is the
// application's too. The test puts generalPointSizeOverride back.
function show(testCase, page, metrics, data) {
    metrics.generalPointSizeOverride = data.points;
    if (data.points > 0) {
        page.font.pointSize = data.points;
    } else {
        page.font = undefined;  // the application's again
    }
    page.width = data.width;
    testCase.waitForRendering(page);
}

// problems(), once the layout has come to rest.
function settledProblems(testCase, page, names, margin, mayBeCut) {
    let found = problems(testCase, page, names, margin, mayBeCut);
    for (let i = 0; i < 40 && found.length > 0; ++i) {
        testCase.wait(25);
        found = problems(testCase, page, names, margin, mayBeCut);
    }
    return found;
}
