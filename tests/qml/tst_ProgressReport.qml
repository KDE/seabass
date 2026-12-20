// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtTest
import SeabassGui

// The step strip above a progress bar keeps every step inside the report.
//
// It was one row: Restore onto a stick names four steps, and in the
// progress dialog's width the last one ran off its edge as "Checking t".
TestCase {
    id: testCase
    name: "ProgressReport"
    width: 800
    height: 400
    visible: true
    when: windowShown

    Component {
        id: reportComponent
        ProgressReport {
            phases: ["analyzing", "writing", "removing", "checking"]
            phase: "analyzing"
            phaseLabel: function(phase) {
                switch (phase) {
                case "analyzing": return "Comparing with the drive";
                case "writing": return "Restoring files";
                case "removing": return "Removing extras";
                case "checking": return "Checking the library";
                }
                return phase;
            }
        }
    }

    function test_everyStepFitsInANarrowReport_data() {
        return [{tag: "wide", width: 760}, {tag: "narrow", width: 360}];
    }

    function test_everyStepFitsInANarrowReport(row) {
        const report = createTemporaryObject(reportComponent, testCase, {width: row.width});
        verify(report);
        waitForRendering(report);
        const strip = findChild(report, "phaseStrip");
        verify(strip, "no phase strip");
        let chips = 0;
        for (let i = 0; i < strip.children.length; ++i) {
            const chip = strip.children[i];
            if (chip.modelData === undefined) {
                continue;
            }
            ++chips;
            const right = chip.mapToItem(report, chip.width, 0).x;
            verify(right <= report.width + 0.5,
                   "\"" + chip.modelData + "\" ends at " + right + " in a report " + report.width + " wide");
        }
        compare(chips, 4, "one chip per step");
        if (screenshotDir) {
            grabImage(report).save(screenshotDir + "/ProgressReport-steps-" + row.tag + ".png");
        }
    }

    // unitName "%" says how far along the work is, never the count: 100%
    // only at the end.
    function test_aShareInsteadOfTheCount_data() {
        return [
            {tag: "start", done: 0, total: 171922, text: "0%"},
            {tag: "middle", done: 85412, total: 171922, text: "49%"},
            {tag: "nearly", done: 171921, total: 171922, text: "99%"},
            {tag: "end", done: 171922, total: 171922, text: "100%"},
        ];
    }

    function test_aShareInsteadOfTheCount(row) {
        const report = createTemporaryObject(reportComponent, testCase,
                                             {width: 400, unitName: "%", unitsDone: row.done, unitsTotal: row.total});
        verify(report);
        compare(findChild(report, "unitsLabel").text, row.text);
    }

    function test_otherwiseTheCount() {
        const report = createTemporaryObject(reportComponent, testCase,
                                             {width: 400, unitName: "files", unitsDone: 3, unitsTotal: 10});
        verify(report);
        compare(findChild(report, "unitsLabel").text, "3 / 10 files");
    }

    // What Cancel does can be said on its tooltip instead of as text in the
    // remaining line: the slot lands on the button, and the remaining line
    // stays empty (#389).
    function test_theCancelToolTipLandsOnTheButton() {
        const report = createTemporaryObject(reportComponent, testCase,
                                             {width: 400, cancellable: true,
                                              cancelToolTip: "Stops after the current file."});
        verify(report);
        const cancel = findChild(report, "cancelButton");
        verify(cancel, "the cancel button");
        compare(cancel.ToolTip.text, "Stops after the current file.");
        compare(cancel.Accessible.description, "Stops after the current file.");
        compare(findChild(report, "remainingLabel").text, "", "nothing said as text beside Cancel");
        // Empty says nothing: no tooltip text, no description.
        const plain = createTemporaryObject(reportComponent, testCase, {width: 400, cancellable: true});
        verify(plain);
        const plainCancel = findChild(plain, "cancelButton");
        compare(plainCancel.ToolTip.text, "");
        compare(plainCancel.Accessible.description, "");
    }
}
