// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Going back down a StackView past several pages at once, as the player
// bar's details button does: every page between the top and the target
// is asked in turn, as its own Back would ask it, so changes waiting for
// Save on a page in the middle are not dropped unasked.
.pragma library

// What asks a page before it is left: the page itself when it has
// requestLeave(), else its EditSessionHost child, else null (the page
// holds nothing and can simply go).
function hostOf(item) {
    if (!item) {
        return null;
    }
    if (typeof item.requestLeave === "function") {
        return item;
    }
    for (const child of item.contentChildren ?? item.children) {
        if (child && typeof child.requestLeave === "function") {
            return child;
        }
    }
    return null;
}

// Asks the top page to leave; once it agrees it is popped and the next
// one is asked, down to page, then done() runs with page on top. A page
// that says no (Cancel) stops the walk there, on that page, as Back
// would. Nothing runs when page is no longer on the stack.
function leaveDownTo(stackView, page, done) {
    if (stackView.find(item => item === page) === null) {
        return;
    }
    const top = stackView.currentItem;
    if (top === page) {
        done();
        return;
    }
    const next = () => {
        // The page may already be gone (its leave popped it itself).
        if (stackView.currentItem === top) {
            stackView.pop();
        }
        leaveDownTo(stackView, page, done);
    };
    const host = hostOf(top);
    if (host !== null) {
        host.requestLeave(next);
    } else {
        next();
    }
}
