// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtTest
import SeabassGui

// One library is edited by one page at a time. The C++ session refuses a
// change from a second page outright; this covers the UI half: the page
// knows it is read-only before the user tries, and the refusal explains
// itself when they do.
TestCase {
    id: testCase
    name: "EditorOwnership"
    width: 900
    height: 700
    visible: true
    when: windowShown

    Component {
        id: sessionComponent
        QtObject {
            property string libraryId: "EB9F-F032"
            property string stickLabel: "A3"
            property string state: "idle"
            property bool dirty: false
            property bool writing: false
            property int pendingCount: 0
            property var pendingDescriptions: []
            property string writeLabel: ""
            property int writeCurrent: 0
            property int writeTotal: 0
            property bool cancelRequested: false
            property bool stickPresent: true
            property string stickIdentityStrength: "hardware"
            // "" while nothing is staged; the owning page once something is.
            property string editorOwner: ""
            // Every page with changes staged (#471): Free Up Space's beside
            // another's.
            property var stagedOwners: []
            // What each page staged, by its feature (#471).
            property var descriptionsOf: ({})
            property var saved: []
            property var discarded: []
            // The session refuses a discard (a save writes, and is not one
            // waiting for its stick).
            property bool refusesDiscard: false
            signal saveFinished(var summary)
            signal lockRefused(var holder)
            signal editorConflict(string owner, string attempted)
            // The part a page's Save saves, named with the save.
            function save(part) { saved = saved.concat([part === undefined ? "" : part]); }
            function saveInBackground(part) { save(part); }
            function discard() { discarded = discarded.concat(["all"]); }
            function discardPart(owner) {
                if (refusesDiscard) {
                    return false;
                }
                discarded = discarded.concat([owner]);
                return true;
            }
            function pendingCountOf(owner) {
                return descriptionsOf[owner] === undefined ? pendingCount : descriptionsOf[owner].length;
            }
            function pendingDescriptionsOf(owner) {
                return descriptionsOf[owner] === undefined ? pendingDescriptions : descriptionsOf[owner];
            }
            function cancelWrite() {}
        }
    }

    Component {
        id: registryComponent
        QtObject {
            property var session: null
            property bool quitAfterSave: false
            function openSession(id, label, rb, engine) { return session; }
            function closeSession(id) {}
            function removeLock(id) {}
        }
    }

    Component {
        id: hostComponent
        EditSessionHost { width: 900; height: 700 }
    }

    function findByObjectName(item, name) {
        if (!item) return null;
        if (item.objectName === name) return item;
        var kids = [];
        if (item.contentItem) kids.push(item.contentItem);
        if (item.footer) kids.push(item.footer);
        var children = item.children ? item.children : [];
        for (var i = 0; i < children.length; ++i) kids.push(children[i]);
        var resources = item.resources ? item.resources : [];
        for (var r = 0; r < resources.length; ++r) kids.push(resources[r]);
        for (var j = 0; j < kids.length; ++j) {
            var found = findByObjectName(kids[j], name);
            if (found) return found;
        }
        return null;
    }

    Component { id: spyComponent; SignalSpy {} }

    function makeHost(feature) {
        var session = createTemporaryObject(sessionComponent, testCase);
        var registry = createTemporaryObject(registryComponent, testCase, {session: session});
        var host = createTemporaryObject(hostComponent, testCase,
                                         {registry: registry, libraryId: "EB9F-F032", stickLabel: "A3",
                                          feature: feature});
        waitForRendering(host);
        return {session: session, host: host};
    }

    // A page that shows its own "done" (Sync Cue Points with an empty
    // list) asks for no summary on a save that landed whole. Anything
    // short of whole still opens it: that is news the page does not carry.
    function test_aCleanSaveCanGoWithoutTheSummary() {
        var t = makeHost("sync");
        var summary = findChild(t.host, "summaryDialog");
        var dismissed = createTemporaryObject(spyComponent, testCase, {target: t.host, signalName: "summaryDismissed"});
        t.host.quietCleanSaves = true;
        t.session.saveFinished({written: 12, total: 12, unit: "tracks", cancelled: false, error: ""});
        wait(300);
        verify(!summary.opened, "a save that landed whole opens nothing");
        compare(dismissed.count, 1, "and the page is told as if the summary had been dismissed");

        t.session.saveFinished({written: 5, total: 12, unit: "tracks", cancelled: true, error: ""});
        tryCompare(summary, "opened", true, 2000);
        summary.close();
        tryCompare(summary, "opened", false, 2000);

        t.session.saveFinished({written: 12, total: 12, unit: "tracks", cancelled: false, error: "",
                                warning: "Engine could not be told"});
        tryCompare(summary, "opened", true, 2000);
        summary.close();
        tryCompare(summary, "opened", false, 2000);

        // Whole, but with notes (what copying rekordbox's analysis along
        // with a sync did): the dialog says them, a toast has no room.
        const noted = {written: 12, total: 12, unit: "tracks", cancelled: false, error: "",
                       notes: "From rekordbox, 12 beat grids copied."};
        compare(t.host.landsQuietly(noted), false, "a save with notes does not land quietly");
        t.session.saveFinished(noted);
        tryCompare(summary, "opened", true, 2000);
        summary.close();
        tryCompare(summary, "opened", false, 2000);
        compare(t.host.landsQuietly({written: 12, total: 12, unit: "tracks", cancelled: false, error: "", notes: ""}),
                true, "empty notes are none");

        // Without the flag every save gets its summary, as before.
        t.host.quietCleanSaves = false;
        t.session.saveFinished({written: 12, total: 12, unit: "tracks", cancelled: false, error: ""});
        tryCompare(summary, "opened", true, 2000);
        summary.close();
    }

    function test_nothingStagedMeansNobodyIsBlocked() {
        var t = makeHost("sync");
        compare(t.host.editorOwner, "");
        compare(t.host.blockedByOtherPage, false);
    }

    function test_thePageThatOwnsTheBatchIsNotBlocked() {
        var t = makeHost("sync");
        t.session.editorOwner = "sync";
        t.session.dirty = true;
        compare(t.host.blockedByOtherPage, false);
    }

    function test_anotherPagesBatchBlocksThisOne() {
        var t = makeHost("cleanup");
        t.session.editorOwner = "library-health";
        t.session.dirty = true;
        compare(t.host.blockedByOtherPage, true);

        // ...and stops being blocked as soon as that page is done.
        t.session.editorOwner = "";
        t.session.dirty = false;
        compare(t.host.blockedByOtherPage, false);
    }

    // Free Up Space takes ticks beside another page's staged changes, and
    // another page edits beside Free Up Space's (#471): its Save saves its
    // own as a part of their own.
    function test_freeUpSpaceTakesTicksBesideAnotherPage() {
        const t = makeHost("free-up-space");
        t.session.editorOwner = "sync";
        t.session.stagedOwners = ["sync"];
        t.session.dirty = true;
        compare(t.host.blockedByOtherPage, false);
        compare(t.host.ownsStagedChanges, false, "nothing of its own staged yet");
        t.session.stagedOwners = ["sync", "free-up-space"];
        compare(t.host.ownsStagedChanges, true, "its own ticks are its to save or discard");
    }

    function test_anotherPageEditsBesideFreeUpSpace() {
        const t = makeHost("sync");
        t.session.editorOwner = "free-up-space";
        t.session.stagedOwners = ["free-up-space"];
        t.session.dirty = true;
        compare(t.host.blockedByOtherPage, false);
        compare(t.host.ownsStagedChanges, false);
    }

    // Each page saves and discards its own part, never the other's.
    function test_eachPageSavesAndDiscardsItsOwnPart_data() {
        return [{tag: "free up space", feature: "free-up-space"}, {tag: "the other page", feature: "sync"}];
    }
    function test_eachPageSavesAndDiscardsItsOwnPart(data) {
        const t = makeHost(data.feature);
        t.session.editorOwner = "sync";
        t.session.stagedOwners = ["sync", "free-up-space"];
        t.session.pendingCount = 1;
        t.session.dirty = true;
        verify(t.host.ownsStagedChanges);
        findByObjectName(t.host, "saveOverlay").saveNow();
        compare(t.session.saved, [data.feature]);
        t.host.requestDiscard();
        compare(t.session.discarded, [data.feature]);
    }

    // The Save button's tooltip and the discard question list what this
    // page's Save saves and its Cancel discards, not the other page's
    // part (#471).
    function test_theSaveListsOnlyThisPagesPart_data() {
        return [{tag: "free up space", feature: "free-up-space", own: "Remove 2 files", other: "Rating of Track"},
                {tag: "the other page", feature: "sync", own: "Rating of Track", other: "Remove 2 files"}];
    }
    function test_theSaveListsOnlyThisPagesPart(data) {
        const t = makeHost(data.feature);
        t.session.descriptionsOf = {"sync": ["Rating of Track", "Rating of Other"], "free-up-space": ["Remove 2 files"]};
        t.session.pendingDescriptions = ["Rating of Track", "Rating of Other", "Remove 2 files"];
        t.session.pendingCount = 3;
        t.session.editorOwner = "sync";
        t.session.stagedOwners = ["sync", "free-up-space"];
        t.session.dirty = true;
        const overlay = findByObjectName(t.host, "saveOverlay");
        verify(overlay.toolTipText.indexOf(data.own) >= 0, overlay.toolTipText);
        verify(overlay.toolTipText.indexOf(data.other) < 0, overlay.toolTipText);
        const dialog = findByObjectName(t.host, "discardDialog");
        if (dialog.count > 0) {
            verify(dialog.detailText.indexOf(data.own) >= 0, dialog.detailText);
            verify(dialog.detailText.indexOf(data.other) < 0, dialog.detailText);
        }
    }

    // Discard on leaving, refused by the session (a save is writing that
    // part): the page stays, as it does for a leave asked during a save,
    // and does not go as if its changes were gone (#471).
    function test_aRefusedDiscardDoesNotLeave() {
        const t = makeHost("free-up-space");
        t.session.editorOwner = "sync";
        t.session.stagedOwners = ["sync", "free-up-space"];
        t.session.pendingCount = 2;
        t.session.dirty = true;
        let left = 0;
        const dialog = findByObjectName(t.host, "unsavedDialog");
        t.host.requestLeave(() => { left += 1; });
        tryCompare(dialog, "opened", true, 5000);
        t.session.refusesDiscard = true;
        dialog.discardRequested();
        compare(left, 0, "a refused discard does not leave");
        dialog.close();
        tryCompare(dialog, "opened", false, 5000);
        t.session.refusesDiscard = false;
        t.host.requestLeave(() => { left += 1; });
        tryCompare(dialog, "opened", true, 5000);
        dialog.discardRequested();
        compare(left, 1, "a discard done leaves");
        compare(t.session.discarded, ["free-up-space"]);
    }

    // A page with no feature set (Browse before a cue is staged, or a page
    // that never stages) must not be blocked by anything.
    function test_aPageWithoutAFeatureIsNeverBlocked() {
        var t = makeHost("");
        t.session.editorOwner = "sync";
        t.session.dirty = true;
        compare(t.host.blockedByOtherPage, false);
    }

    function test_aRefusedStageExplainsWhichPageHoldsIt() {
        var t = makeHost("cleanup");
        var dialog = findByObjectName(t.host, "otherPageDialog");
        verify(dialog !== null);
        compare(dialog.opened, false);

        t.session.editorConflict("library-health", "cleanup");
        tryCompare(dialog, "opened", true, 5000);
        var message = findByObjectName(dialog, "messageLabel");
        verify(message.text.indexOf("Library Health") >= 0);
        // The reassurance is its own, quieter line now, not part of the
        // consequence sentence.
        verify(findByObjectName(dialog, "messageDetailLabel").text.indexOf("Nothing was changed") >= 0);

        findByObjectName(dialog, "understoodButton").clicked();
        tryCompare(dialog, "opened", false, 5000);
    }

    // Every owner the C++ side can produce maps to a name a user knows.
    function test_everyOwnerHasAPageName() {
        var t = makeHost("sync");
        var owners = ["settings", "sync", "library-health", "cleanup", "dup", "localcue", "addcue"];
        for (var i = 0; i < owners.length; ++i) {
            var name = t.host.pageNameFor(owners[i]);
            verify(name.length > 0);
            compare(name, t.host.pageNameFor(owners[i]));
            verify(name !== "another page", "owner " + owners[i] + " has no page name");
        }
        compare(t.host.pageNameFor("something-new"), "another page");
        // Free Up Space's Save (#388), by the name on its breadcrumb.
        compare(t.host.pageNameFor("free-up-space"), "Free Up Space");
    }

    // Hot cues are set from Browse Library only (#102): on every other page
    // the player bar's popup gets no pads to edit with.
    Component { id: otherPageComponent; Page {} }
    Component { id: editingPageComponent; Page { readonly property bool editsHotCues: true } }
    function test_thePlayerBarEditsOnlyOverBrowse() {
        const comp = Qt.createComponent("qrc:/qt/qml/SeabassGui/src/gui/qml/Main.qml");
        compare(comp.status, Component.Ready, comp.errorString());
        const w = createTemporaryObject(comp, null, {});
        verify(w !== null);
        const bar = findChild(w, "playerBar");
        const stack = findChild(w, "stackView");
        const popup = findChild(bar, "waveformZoomPopup");
        verify(bar !== null && stack !== null && popup !== null);
        compare(popup.cuePads, null, "home");
        stack.push(editingPageComponent);
        tryVerify(() => popup.cuePads !== null, 5000, "Browse Library");
        tryCompare(stack, "busy", false);
        stack.push(otherPageComponent);
        tryVerify(() => popup.cuePads === null, 5000, "a page over it");
    }
}
