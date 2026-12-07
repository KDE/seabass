// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// One wheel step on a list, waited for on what the step really changes (#190).
//
//     import "WheelStep.js" as WheelStep
//     WheelStep.wheelStep(testCase, list, -120);
//
// A handled wheel step can still leave the scrolled distance
// (contentY - originY) where it was: while the header folds, the list's
// own height grows and contentY and originY are re-estimated, so
// contentY alone is not the step's result. The step is therefore waited
// for on the scrolled distance or on the list reaching its end, never
// on a clock, and only once the list has room to scroll. It is re-sent
// at most once, and only once the list has come to rest with nothing
// moved: never while list.moving is true, or the re-send would add
// steps to a flick that is still running. A step lost twice in a row
// while the list is at rest fails the test: a wheel step that never
// lands is a regression, not a flake to wait out.
.pragma library

function wheelStep(testCase, list, delta) {
    testCase.tryVerify(() => list.contentHeight > list.height, 120000, "the list has room to scroll");
    const before = list.contentY - list.originY;
    let sent = 1;
    testCase.mouseWheel(list, list.width / 2, list.height / 2, 0, delta);
    testCase.tryVerify(() => {
        if (list.moving) {
            return false;
        }
        const moved = list.contentY - list.originY - before;
        if (delta < 0 ? moved > 0 || list.atYEnd : moved < 0 || list.atYBeginning) {
            return true;
        }
        if (sent >= 2) {
            testCase.verify(false, "a wheel step was lost twice in a row while the list was at rest");
            return true;
        }
        testCase.mouseWheel(list, list.width / 2, list.height / 2, 0, delta);
        ++sent;
        return false;
    }, 2000, "a wheel step scrolls the list");
}
