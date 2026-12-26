// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtTest
import SeabassGui

// The page's Save button over the zoomed waveform (#498): it is the same
// button, a click on it or Ctrl+S saves with the waveform
// staying open, and it goes back to the page when the waveform closes. On a
// real stick, with the pads used again after the save: tst_QuitKeepsUnsaved.
TestCase {
    id: testCase
    name: "SaveOverWaveform"
    width: 1200
    height: 800
    visible: true
    when: windowShown

    Component {
        id: sessionComponent
        QtObject {
            property string libraryId: "EB9F-F032"
            property string stickLabel: "A3"
            property string state: "dirty"
            property bool dirty: true
            property bool writing: false
            property int pendingCount: 2
            property var pendingDescriptions: ["Hot cue 1 set", "Hot cue 2 set"]
            property string editorOwner: "addcue"
            property string writeLabel: ""
            property int writeCurrent: 0
            property int writeTotal: 0
            property bool cancelRequested: false
            property bool stickPresent: true
            property string stickIdentityStrength: "hardware"
            property string backgroundTag: ""
            property var calls: []
            signal saveFinished(var summary)
            signal lockRefused(var holder)
            signal writeRefused(string message)
            property bool interruptedSave: false
            property bool saveFinishesInterruptedFirst: false
            function save() { calls = calls.concat("save"); }
            function saveInBackground() { calls = calls.concat("saveInBackground"); }
            function discard() { calls = calls.concat("discard"); dirty = false; pendingCount = 0; state = "idle"; }
        }
    }
    Component {
        id: registryComponent
        QtObject {
            property var session: null
            property string refusal: ""
            property int writesRunning: 0
            property bool stickJobRunning: refusal.length > 0
            function jobRefusal(id, what) { return refusal; }
            function stickJobKind(id) { return refusal.length > 0 ? "backup" : ""; }
            function openSession(id, label, rb, engine) { return session; }
            function closeSession(id) {}
            function removeLock(id) {}
        }
    }
    Component {
        id: playerComponent
        QtObject {
            property bool hasTrack: true
            property string currentFormat: "rekordbox"
            property string currentSourceId: "7"
            property string currentLibraryPath: "/fixture/PIONEER"
            property string currentFilePath: "/fixture/Contents/a.mp3"
            property string title: "Major Tom"
            property string artist: "DJ Amador"
            property real duration: 240000
            property real position: 60000
            property bool playing: false
            property var waveform: []
            property string waveformLook: "rekordbox-3band"
            property var cues: []
            property var stickCues: []
            property int trackSerial: 1
            property int durationSerial: 1
            property var beatTimesMs: []
            property bool hasDrawnBeats: false
            property var seeks: []
            function nearestBeat(ms) { return -1; }
            function beatTicksAt(durationMs, widthPx) { return []; }
            function cuesOnGridTimeline(format, path, cues) { return cues; }
            function jumpToHotCue(number) { return false; }
            function seek(ms) { seeks = seeks.concat([ms]); }
            function togglePlay() { playing = !playing; }
            signal trackChanged()
            signal seeked(real ms)
        }
    }
    // As the app: a page with its host, and the player's bar under it.
    Component {
        id: pageComponent
        Item {
            id: page
            property var registry: null
            property var player: null
            property alias host: pageHost
            property alias popup: pagePopup
            width: testCase.width
            height: testCase.height
            EditSessionHost {
                id: pageHost
                width: page.width
                height: page.height - 80
                feature: "addcue"
                registry: page.registry
                libraryId: "EB9F-F032"
                stickLabel: "A3"
            }
            WaveformZoomPopup {
                id: pagePopup
                playbackController: page.player
                frameClock: false
            }
        }
    }

    function init() {
        // The session goes before its page at a test's end, which the page's
        // texts warn of.
        failOnWarning(/TypeError: (?!Cannot read property '\w+' of null)/);
        failOnWarning(/ReferenceError/);
        failOnWarning(/Binding loop/);
    }

    function open() {
        const session = createTemporaryObject(sessionComponent, testCase);
        const registry = createTemporaryObject(registryComponent, testCase, {session: session});
        const player = createTemporaryObject(playerComponent, testCase);
        const page = createTemporaryObject(pageComponent, testCase, {registry: registry, player: player});
        testCase.Window.window.requestActivate();
        tryCompare(testCase.Window.window, "active", true);
        tryVerify(() => page.host.session !== null);
        const overlay = findChild(page, "saveOverlay");
        verify(overlay !== null && overlay.visible);
        waitForPolish(testCase.Window.window);
        const place = overlay.mapToItem(null, 0, 0);
        page.popup.openLoaded();
        tryCompare(page.popup, "opened", true);
        waitForPolish(testCase.Window.window);
        return {session: session, registry: registry, player: player, page: page, popup: page.popup, overlay: overlay,
                button: findChild(overlay, "saveButton"), place: place};
    }

    function test_aClickSavesAndTheWaveformStays() {
        const t = open();
        const at = t.overlay.mapToItem(null, 0, 0);
        compare(at.x, t.place.x, "as far right as on the page");
        fuzzyCompare(at.y, t.place.y + 80, 0.5, "in the window's corner");
        if (screenshotDir && screenshotDir.length > 0) {
            grabImage(t.popup.parent).save(screenshotDir + "/save-over-waveform.png");
        }
        mouseClick(t.button);
        compare(t.session.calls, ["save"]);
        compare(t.popup.opened, true);
        keySequence(StandardKey.Save);
        compare(t.session.calls, ["save", "save"], "and Ctrl+S, once");
        compare(t.popup.opened, true);
        // Its Cancel beside it asks over the waveform.
        mouseClick(findChild(t.popup.savePlace, "cancelOverlayButton"));
        const dialog = findChild(t.page, "discardDialog");
        tryCompare(dialog, "opened", true);
        compare(t.popup.opened, true);
        dialog.close();
        tryCompare(dialog, "visible", false);

        // A click beside both closes the waveform, and the button is the
        // page's again.
        mouseClick(testCase, 3, 3);
        tryCompare(t.popup, "visible", false);
        compare(t.overlay.mapToItem(null, 0, 0), t.place);
        compare(t.player.seeks, []);
        mouseClick(t.button);
        keySequence(StandardKey.Save);
        compare(t.session.calls, ["save", "save", "save", "save"], "one button and one key");
    }

    // One change is discarded with the first click, and the buttons are gone.
    function test_twoClicksOnCancelLeaveTheWaveform() {
        const t = open();
        t.session.pendingCount = 1;
        waitForPolish(testCase.Window.window);
        const cancel = findChild(t.popup.savePlace, "cancelOverlayButton");
        const at = cancel.mapToItem(testCase, cancel.width / 2, cancel.height / 2);
        mouseClick(testCase, at.x, at.y);
        compare(t.session.calls, ["discard"]);
        compare(t.overlay.visible, false);
        mouseClick(testCase, at.x, at.y);
        compare(t.popup.opened, true, "the second is not one beside the waveform");
        // Later it is.
        tryCompare(findChild(t.popup.savePlace, "saveCornerGuard"), "visible", false);
        mouseClick(testCase, at.x, at.y);
        tryCompare(t.popup, "visible", false);
    }

    // Every state of the button is the page's.
    function test_itIsThePagesButton() {
        const t = open();
        t.registry.refusal = "A backup of A3 is running.";
        tryCompare(t.overlay, "locked", true);
        mouseClick(t.button);
        keySequence(StandardKey.Save);
        compare(t.session.calls, [], "locked");
        compare(t.popup.opened, true, "a click on a locked Save is not one beside the waveform");
        t.registry.refusal = "";
        t.page.host.saveHeld = true;
        mouseClick(t.button);
        keySequence(StandardKey.Save);
        compare(t.session.calls, [], "held");
        compare(t.popup.opened, true, "nor on a held one");
        t.page.host.saveHeld = false;
        t.page.host.savesInBackground = true;
        mouseClick(t.button);
        compare(t.session.calls, ["saveInBackground"]);
        t.session.state = "writing";
        mouseClick(t.button);
        compare(t.session.calls, ["saveInBackground"], "while it saves");
        compare(t.popup.opened, true, "nor on one that saves");
        t.session.state = "dirty";
        t.page.host.savesInBackground = false;
        t.page.host.saveConfirmText = "3 files, removed for good.";
        mouseClick(t.button);
        const dialog = findChild(t.page, "saveConfirmDialog");
        tryCompare(dialog, "opened", true);
        compare(t.session.calls.length, 1, "asked first");
        dialog.close();
        tryCompare(dialog, "visible", false);
        t.page.host.saveConfirmText = "";

        t.session.pendingCount = 0;
        t.session.dirty = false;
        compare(t.overlay.visible, false, "nothing to save, no button");
        compare(t.popup.opened, true);
    }

    // It keeps to the page's side.
    function test_thePageChangesItsSize() {
        const t = open();
        t.page.width -= 100;
        fuzzyCompare(t.overlay.mapToItem(null, 0, 0).x, t.place.x - 100, 0.5);
        t.page.visible = false;
        verify(t.overlay.parent.parent !== t.popup.savePlace, "a page not shown has none in it");
        t.page.visible = true;
        // The page goes while the waveform is open, and so does the waveform.
        t.page.destroy();
        tryVerify(() => OpenWaveform.popup === null);
    }
}
