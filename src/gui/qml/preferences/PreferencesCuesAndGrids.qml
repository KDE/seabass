// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

import QtQuick
import QtQuick.Controls
import QtQuick.Layouts
import SeabassGui

// Preferences: what counts as the same recording, what counts as a cue, and
// what a sync carries from rekordbox to Engine besides the cues. These
// reach the parts of Seabass that read and write libraries
// (domain::MatchingPolicy, application::SyncAnalysisPolicy), not just what
// is drawn.
PreferencesCategory {
    id: root
    key: "cuesAndGrids"
    title: PreferencesCategories.cuesAndGrids
    settings: ["exactMatchSeconds", "compareAudioSeconds", "ignoreCuesAtStart", "correctMp3CueTiming",
        "copyBeatGridsOnSync", "copyWaveformsOnSync"]

    ColumnLayout {
        spacing: 6 * Theme.iconScale
        Subtitle {
            Layout.fillWidth: true
            wrapMode: Text.WordWrap
            text: "When two tracks are the same recording"
        }

        RowLayout {
            Layout.leftMargin: root.settingIndent
            Layout.fillWidth: true
            spacing: 8 * Theme.iconScale
            Label {
                textFormat: Text.PlainText
                Layout.fillWidth: true
                Layout.maximumWidth: Math.ceil(implicitWidth)
                wrapMode: Text.WordWrap
                text: "Same duration within"
            }
            SpinBox {
                objectName: "exactMatchSpin"
                editable: true
                from: 0
                // From the controller, not a literal: the policy
                // clamps to this, and a spin box offering more
                // would let someone set a number the app
                // silently refuses.
                to: root.appSettingsController.exactMatchMaxSeconds
                value: root.appSettingsController.exactMatchSeconds
                // onValueModified, not onValueChanged: the latter
                // also fires when the binding above writes the
                // value back, which turns a clamp in the
                // controller into a fight between the two.
                onValueModified: root.appSettingsController.exactMatchSeconds = value
            }
            Label {
                textFormat: Text.PlainText
                Layout.fillWidth: true
                Layout.maximumWidth: Math.ceil(implicitWidth)
                wrapMode: Text.WordWrap
                text: "sec is considered an exact match"
            }
            InfoButton {
                explanationTitle: "Exact match on length"
                summaryText: "Two tracks that agree on artist and title are treated as the same "
                    + "recording when their stored lengths are this close."
                explanationText:
                    qsTr("## Why it is not zero\n\n"
                    + "%1 and %2 record slightly different lengths for one and the same "
                    + "file, and a length read from a file's tags differs again from one its DJ "
                    + "software computed. Two seconds absorbs that without letting a radio edit pass "
                    + "for an extended mix.\n\n").arg(FormatLabels.rekordbox).arg(FormatLabels.engineDj)
                    + "## What it affects\n\n"
                    + "- Which copies Clean Up Duplicates groups together\n"
                    + "- Which tracks share their cue points when cues are consolidated\n"
                    + "- Which track in one catalog is matched to a track in another when cues are "
                    + "synced\n"
                    + "- Which stored track a cue or metadata backup is restored onto\n\n"
                    + "## Choosing a number\n\n"
                    + "Raise it and more copies are found, including some that are different edits. "
                    + "Lower it and only near identical lengths group, so genuine duplicates get "
                    + "missed. Nothing is ever written without asking you first, whichever way you "
                    + "set it.\n\n"
                    + "One exception, on purpose: raising it does not loosen what the cue and "
                    + "metadata backups treat as the same track. Those keep their two seconds, "
                    + "because a looser match there could let one track's backed up cues be "
                    + "overwritten by another's with nothing shown. Lowering it does apply to "
                    + "them, since a stricter match can only ever keep the two apart."
            }
        }

        RowLayout {
            Layout.leftMargin: root.settingIndent
            Layout.fillWidth: true
            spacing: 8 * Theme.iconScale
            Label {
                textFormat: Text.PlainText
                Layout.fillWidth: true
                Layout.maximumWidth: Math.ceil(implicitWidth)
                wrapMode: Text.WordWrap
                text: "Same duration within"
            }
            SpinBox {
                objectName: "compareAudioSpin"
                editable: true
                // Never below the exact match window: a wider
                // window narrower than the exact one describes an
                // empty band, so the setting would be on and
                // never do anything. The controller clamps it the
                // same way; this only keeps the page from
                // offering a number it will not get.
                from: root.appSettingsController.exactMatchSeconds
                to: root.appSettingsController.compareAudioMaxSeconds
                value: root.appSettingsController.compareAudioSeconds
                onValueModified: root.appSettingsController.compareAudioSeconds = value
            }
            Label {
                textFormat: Text.PlainText
                Layout.fillWidth: true
                Layout.maximumWidth: Math.ceil(implicitWidth)
                wrapMode: Text.WordWrap
                text: "sec will compare audio"
            }
            InfoButton {
                explanationTitle: "Comparing the audio"
                summaryText: "When two lengths are too far apart to call an exact match but no "
                    + "further apart than this, Seabass listens to the two files instead of "
                    + "trusting the numbers."
                explanationText:
                    "## What it does\n\n"
                    + "Both files are decoded, the silence at the start and at the end of each is "
                    + "measured, and the length of the music between them is compared. Two copies of "
                    + "one recording often differ by several seconds that are silence on one side: "
                    + "encoder padding, a run out kept by a rip, a re-export that trimmed the "
                    + "intro. Take the silence off and the music is the same length on both.\n\n"
                    + "## What it costs\n\n"
                    + "Decoding takes real time, so it only ever runs for a pair that is genuinely "
                    + "in doubt, never for the whole library. What it finds is written to a cache on "
                    + "the stick itself, so the next scan of that stick pays nothing and a stick "
                    + "carried to another computer keeps the answers.\n\n"
                    + "## Limits\n\n"
                    + "This measures silence. It cannot tell two different recordings of the same "
                    + "length apart, which is why it is only ever asked about a pair that already "
                    + "agrees on artist and title. Set it to the same number as the exact match "
                    + "window above to switch it off.\n\n"
                    + "## You can always merge by hand\n\n"
                    + "Whatever these two numbers find or miss, two tracks can still be merged "
                    + "manually: open Browse Library, use the Merge button on a track, and pick the "
                    + "other one. Nothing here ever merges anything on its own."
            }
        }
        Label {
            textFormat: Text.PlainText
            // Said on the page, not only in the help popup: a
            // build with no decoder cannot do this at all, and a
            // number that quietly does nothing is worse than an
            // absent one.
            visible: !root.appSettingsController.audioComparisonSupported
            Layout.leftMargin: root.settingIndent
            Layout.fillWidth: true
            wrapMode: Text.WordWrap
            color: Theme.textMuted
            text: "No audio decoder is available here, so lengths are compared but the audio is not. "
                + "Anything already measured and cached on a stick is still used."
        }
    }

    ColumnLayout {
        spacing: 6 * Theme.iconScale
        Subtitle { text: "Cue points" }
        RowLayout {
            Layout.leftMargin: root.settingIndent
            spacing: 8 * Theme.iconScale
            SeabassCheckBox {
                objectName: "ignoreCuesAtStartCheck"
                Layout.fillWidth: true
                Layout.maximumWidth: Math.ceil(implicitWidth)
                text: "Treat cues in the first second as accidental"
                checked: root.appSettingsController.ignoreCuesAtStart
                onToggled: root.appSettingsController.ignoreCuesAtStart = checked
            }
            InfoButton {
                explanationTitle: "Cues in the first second"
                summaryText: "A cue inside the first second of a track is treated as noise rather "
                    + "than as a marker you placed."
                explanationText:
                    "## Where they come from\n\n"
                    + "A stray press while a track was being analyzed, an artifact of an import, or "
                    + "a format's own \"no cue set\" value read back as a position. Engine DJ's "
                    + "automatic main cue also lands a few hundred milliseconds in rather than at "
                    + "sample zero, which still displays as 0:00.\n\n"
                    + "## What it affects\n\n"
                    + "With this on, such a cue is offered for cleanup in Library Health, left out "
                    + "of metadata backups, ignored when two catalogs are compared, and never "
                    + "written back onto a stick by a restore. A sync, a restore or a copy of "
                    + "cues leaves it on the track that has it. With it off, they count as ordinary cues everywhere.\n\n"
                    + "## When to turn it off\n\n"
                    + "If you deliberately keep a pad on the very start of a track. A loop starting "
                    + "on the first bar is never touched either way, and neither is a cue at a "
                    + "position before the start of the track: that one is a \"no cue set\" value "
                    + "with nowhere in the track to point, so it stays noise whatever you choose."
            }
        }
        RowLayout {
            Layout.leftMargin: root.settingIndent
            spacing: 8 * Theme.iconScale
            SeabassCheckBox {
                objectName: "correctMp3CueTimingCheck"
                Layout.fillWidth: true
                Layout.maximumWidth: Math.ceil(implicitWidth)
                text: "Correct MP3 cue timing between rekordbox and Engine"
                checked: root.appSettingsController.correctMp3CueTiming
                onToggled: root.appSettingsController.correctMp3CueTiming = checked
            }
            InfoButton {
                explanationTitle: "MP3 cue timing"
                summaryText: "rekordbox and Engine DJ start counting an MP3 at slightly different "
                    + "places, so the same cue is stored up to about 50 milliseconds apart."
                explanationText:
                    "## Why the two differ\n\n"
                    + "Most MP3 files begin with a header frame and a short stretch of silence the "
                    + "encoder added. rekordbox plays the header frame as silence and keeps the "
                    + "encoder's silence; Engine DJ skips both. How far apart that puts a cue depends "
                    + "on how the file was encoded: nothing, about 25 milliseconds, or about 50.\n\n"
                    + "## What it does\n\n"
                    + "With this on, Seabass reads the start of each MP3 and moves Engine's cue "
                    + "positions onto rekordbox's timing when it reads them, and back when it writes "
                    + "them, so a cue copied between the two lands on the same sound. Other formats "
                    + "are never moved.\n\n"
                    + "## When to turn it off\n\n"
                    + "If cues copied to Engine land noticeably off the sound they were set on. With "
                    + "it off, positions are copied exactly as each library stores them."
            }
        }
    }

    // On by default (Sebastian, 2026-11-30, #178). Read by Sync
    // after Rekordbox Export and Sync Cue Points when they stage a
    // save (the tracks they write to Engine also get rekordbox's
    // analysis, inside the same save, Undo and summary) and by
    // Create Engine Library when it starts (every track it
    // creates). Experimental (docs/experimental-features.md): shown
    // only with Experimental features on, and without them the
    // policy reads both off whatever is stored here
    // (AppSettingsController::applySyncAnalysisPolicy).
    ColumnLayout {
        objectName: "syncAnalysisSetting"
        visible: root.appSettingsController.experimentalFeaturesEnabled === true
        spacing: 6 * Theme.iconScale
        Subtitle { text: "Beat grids and waveforms" }
        SeabassCheckBox {
            objectName: "copyBeatGridsOnSyncCheck"
            Layout.fillWidth: true
            Layout.maximumWidth: Math.ceil(implicitWidth)
            Layout.leftMargin: root.settingIndent
            text: "Copy beat grids from rekordbox to Engine when syncing"
            checked: root.appSettingsController.copyBeatGridsOnSync
            onToggled: root.appSettingsController.copyBeatGridsOnSync = checked
        }
        SeabassCheckBox {
            objectName: "copyWaveformsOnSyncCheck"
            Layout.fillWidth: true
            Layout.maximumWidth: Math.ceil(implicitWidth)
            Layout.leftMargin: root.settingIndent
            text: "Copy waveforms from rekordbox to Engine when syncing"
            checked: root.appSettingsController.copyWaveformsOnSync
            onToggled: root.appSettingsController.copyWaveformsOnSync = checked
        }
        Label {
            textFormat: Text.PlainText
            objectName: "syncAnalysisExplanation"
            Layout.leftMargin: root.settingIndent
            Layout.fillWidth: true
            wrapMode: Text.WordWrap
            color: Theme.textMuted
            text: qsTr("Sync after %1 Export then also gives the tracks it adds to "
                + "%2 or updates there "
                + "%1's analysis, Sync Cue Points the tracks whose cues it copies to %2"
                + ", and Create Engine Library every track it creates. "
                + "%2's own analysis of a track is kept on the stick "
                + "first and can be put back on the Beat Grids & Waveforms page. A beat grid locked or moved "
                + "on the player is left alone, and a track the player has not analysed yet, a new one "
                + "included, is only completed with both on.").arg(FormatLabels.rekordbox).arg(FormatLabels.label("engine"))
        }
    }
}
