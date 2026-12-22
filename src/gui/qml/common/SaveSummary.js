// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// What every page says about a finished save of its edit session
// (LibraryEditSession::saveFinished), where the words must not differ
// from one page to the next. Kept here once: the toasts of the pages that
// show their own saves and OperationSummaryDialog both read it.
.pragma library

// The save was Undo Last Save. The session says so in the summary
// (undo: true), so no page reads it from the unit's English.
function isUndo(summary) {
    return summary !== null && summary !== undefined && summary.undo === true;
}

// An undo that landed whole, on every page: no count. What the undo
// restored is backup records, a number that means nothing to the user
// (#98: it read "1 undo steps written"). An undo that failed or stopped
// part-way is reported as any save is.
function undoneText() {
    return "Changes undone.";
}

// What a page's toast says for a save that landed whole, in the summary's
// own words: "6 settings saved", "1 track restored", "3 tracks repaired,
// 2 unused cover rows removed", or the undo's. The
// unit is plural and one of them reads as one, by the rule
// OperationSummaryDialog uses.
function wholeSaveText(summary) {
    if (isUndo(summary)) {
        return undoneText();
    }
    const unitFor = n => {
        const unit = summary.unit;
        return n !== 1 ? unit
            : unit.endsWith("ies") ? unit.substring(0, unit.length - 3) + "y"
            : unit.endsWith("s") ? unit.substring(0, unit.length - 1) : unit;
    };
    // Informational clauses (SaveContext::addSummaryInfo) after the count.
    const clauses = summary.infoClauses ? Array.from(summary.infoClauses) : [];
    // Changes that found what they were for there already (#410: a track
    // the playlist held): never counted as done, said on their own.
    const already = summary.alreadyDone > 0 ? summary.alreadyDone : 0;
    const reordered = reorderedClause(summary);
    const count = already > 0 && summary.written === 0
        ? already + " " + unitFor(already) + " already there, nothing " + summary.verb
        : reordered.length > 0 && summary.written === 0 ? "Nothing " + summary.verb
        : summary.written + " " + unitFor(summary.written) + " " + summary.verb
            + (already === 0 ? "" : "; " + already + (already === 1 ? " was" : " were") + " already there");
    return [count + (reordered.length > 0 ? "; " + reordered : "")].concat(clauses).join(", ");
}

// A change found done that put a playlist's order in step on the way
// (#410 review): "1 playlist put in the same order in every library".
function reorderedClause(summary) {
    const n = summary && summary.reordered > 0 ? summary.reordered : 0;
    return n === 0 ? "" : (n === 1 ? "1 playlist" : n + " playlists") + " put in the same order in every library";
}

// The changes found done, as a sentence after the count of a summary that
// opens anyway: "2 were already there." Empty when there were none.
function alreadyDoneSentence(summary) {
    const already = summary && summary.alreadyDone > 0 ? summary.alreadyDone : 0;
    const reordered = reorderedClause(summary);
    return [already === 0 ? "" : already + (already === 1 ? " was" : " were") + " already there.",
            reordered.length === 0 ? "" : reordered.charAt(0).toUpperCase() + reordered.substring(1) + "."]
        .filter(part => part.length > 0).join(" ");
}
