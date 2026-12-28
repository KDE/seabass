// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

pragma Singleton
import QtQuick
import SeabassGui

// Single source of truth for every color and font size this app's own
// custom-drawn UI uses -- no other .qml file should have a literal
// "#xxxxxx" color or a hardcoded font.pixelSize/font.pointSize. Two
// concerns, kept together because both come down to "stop hardcoding
// values the platform or the user's own settings should own":
//
// Colors: when useSystemTheme is false ("Kelp" -- this app's own always-
// dark theme, named after the seabass palette's "Kelp" swatch), every
// color below comes from the fixed kelp* palette and is never sampled
// from Plasma/Material -- so "dark" always actually means dark,
// regardless of what light theme the desktop might be using elsewhere.
// When useSystemTheme is true, colors are derived from Material's own
// resolved palette (materialBackground/materialForeground/etc., pushed in
// by Main.qml via Binding, since only an Item inside the ApplicationWindow's
// tree can read the Material attached properties correctly) so this app's
// custom Rectangles match Material-styled Controls exactly and follow
// Plasma's light/dark choice.
//
// Fonts: every size is a multiple of the *system* font size
// (Qt.application.font.pointSize, which Qt's KDE platform theme
// integration already sets from Plasma's own font settings) rather than
// an absolute pixel/point number, so changing Plasma's font size setting
// resizes this app's text too.
QtObject {
    id: root

    // ---- Pushed in from Main.qml (see its Binding elements) ----
    property bool useSystemTheme: false
    property color materialBackground: "#121212"
    property color materialForeground: "#e0e0e0"
    property color materialDivider: "#33ffffff"

    // ---- "Kelp" -- this app's own always-dark palette ----
    // Its values live in C++ (gui/app_color_scheme.hpp), because the
    // colour scheme handed to KDE's style is written from the same ones:
    // one list, so the style's ink and these grounds cannot drift apart.
    readonly property color kelpBackground: KelpPalette.background
    readonly property color kelpSurface: KelpPalette.surface
    readonly property color kelpBorder: KelpPalette.border
    readonly property color kelpBorderSubtle: KelpPalette.borderSubtle
    readonly property color kelpText: KelpPalette.text
    readonly property color kelpAccent: KelpPalette.accent
    readonly property color kelpPrimary: KelpPalette.primary

    // ---- Resolved semantic surface roles -- read only these ----
    readonly property color background: useSystemTheme ? materialBackground : kelpBackground
    readonly property color surface: useSystemTheme ? Qt.tint(materialBackground, Qt.rgba(materialForeground.r, materialForeground.g, materialForeground.b, 0.03)) : kelpSurface
    readonly property color border: useSystemTheme ? materialDivider : kelpBorder
    readonly property color borderSubtle: border
    readonly property color text: useSystemTheme ? materialForeground : kelpText
    readonly property color textMuted: mix(background, text, 0.55)
    // Our own brand colors ("Current"/"Abyss") -- deliberately fixed
    // regardless of useSystemTheme, unlike the structural colors above.
    readonly property color accent: kelpAccent
    // Ink for text and marks drawn ON the accent (a selection, a highlighted
    // menu entry, a check mark). The accent is a light blue, so near-white
    // ink on it reads at 2.4:1; this dark ink reads at 6.8:1.
    readonly property color accentInk: "#0b1f2a"
    readonly property color primary: kelpPrimary

    // Interactive/row-shading states -- always a solid, opaque blend of
    // `surface` toward `text` (never a translucent overlay: compositing a
    // semi-transparent Rectangle over whatever happens to render beneath
    // it is what produced a visibly wrong tint once before). Blending
    // toward `text` rather than always darkening or always lightening is
    // what makes this correct in both directions: `text` is light in dark
    // themes and dark in light themes, so the blend naturally goes the
    // right way in both without special-casing which theme is active.
    readonly property color rowEven: surface
    readonly property color rowOdd: mix(surface, text, 0.045)
    readonly property color rowHover: mix(surface, text, 0.09)
    readonly property color rowPressed: mix(surface, text, 0.16)
    // A selected row, and the muted ink on it: textMuted is too dark there.
    readonly property color rowSelected: isLightBackground ? mix(surface, accent, 0.35) : "#17506f"
    readonly property color rowSelectedMuted: isLightBackground ? mix(text, surface, 0.2) : "#d3dde4"
    readonly property color groupBackground: mix(surface, background, 0.5)

    // Perceptual luminance of the *actual current* background -- not just
    // useSystemTheme, since useSystemTheme:true resolves to Material.System,
    // which can itself land on a dark Plasma color scheme. Deciding by real
    // luminance is correct in every combination (Kelp, light system theme,
    // dark system theme) instead of two.
    readonly property bool isLightBackground: (background.r * 0.299 + background.g * 0.587 + background.b * 0.114) > 0.5

    // ---- Status colors -- same semantic meaning in both modes (a warning
    // reads as a warning regardless of theme), but NOT the same literal
    // hex in both: the pastel shades below read clearly against Kelp's
    // always-dark background (what these were originally tuned against)
    // but wash out to near-illegible against a light background -- pastel
    // green/red/blue text on near-white has poor contrast even though the
    // hue is "right." Each gets a darker, more saturated light-mode
    // counterpart with the same hue family instead. ----
    readonly property color good: isLightBackground ? "#1e7d32" : "#8fce8f"
    readonly property color info: isLightBackground ? "#1456b0" : "#8ab4f8"
    readonly property color danger: isLightBackground ? "#c62828" : "#ff8080"
    readonly property color warnBg: isLightBackground ? "#fbeecb" : "#4a3510"
    readonly property color warnBorder: isLightBackground ? "#c99a2e" : "#c99a2e"
    readonly property color warnText: isLightBackground ? "#6b4f0a" : "#f0d080"
    readonly property color warnIcon: isLightBackground ? "#a3760a" : "#f0c040"
    readonly property color dangerBg: isLightBackground ? "#f8d7d7" : "#5c1a1a"
    readonly property color dangerBorder: "#e74c3c"
    readonly property color dangerText: isLightBackground ? "#5c1a1a" : "#ffffff"
    readonly property color conflictText: isLightBackground ? "#a85300" : "#ffa500"
    // The window's message card (#546, design A): a raised card a step
    // lighter than any surface under it, with an edge, white words and a
    // softer second line. Fixed, as the app is dark only.
    readonly property color toastGround: "#2b333a"
    readonly property color toastBorder: "#56626c"
    readonly property color toastTitle: "#ffffff"
    readonly property color toastLine: "#c3ccd3"
    readonly property color toastShadow: "#000000"
    // The memory cue flag on a waveform: one colour for every memory cue,
    // not the cue's own. rekordbox reports an uncoloured memory cue as
    // black, which drew as nothing on the dark waveform (WHALESHARK2's
    // "Buggy", one memory cue, "where is it?"). A hot cue keeps its pad
    // colour; a memory cue is the same kind of mark in every library, so
    // it gets one mark, ice on the dark ground and slate on the light.
    readonly property color memoryCue: isLightBackground ? "#3b4a5a" : "#e4eef7"
    readonly property color memoryCueInk: isLightBackground ? "#ffffff" : "#000000"
    // A hot cue's flag, dot and pad: its own colour, or yellow where its
    // library has none for it.
    function cueColor(cue) {
        return cue && cue.color && cue.color.length > 0 && cue.color.charAt(0) === "#" ? cue.color : "#ffcc00";
    }
    // The beat grid on a waveform (#40, drawn as a ruler since #104): a
    // lane above the waveform with a short tick at every mark and a tall,
    // numbered one at every stronger mark, and lines behind the bars, a
    // faint one at every mark and a stronger one at every stronger mark.
    // Nothing of it is drawn over the bars, and every cue is drawn over
    // all of it. The lines' ink is ice on the dark ground and slate on the
    // light, like the memory cue.
    readonly property color beatGridLine: isLightBackground ? "#1b2530" : "#ffffff"
    readonly property real beatGridLineOpacity: 0.10
    readonly property real beatGridStrongLineOpacity: 0.26
    // The lane's ground: the text colour laid thinly over whatever the
    // waveform stands on, so the lane is a shade off that ground, lighter
    // on a dark one.
    readonly property color beatRulerGround: Qt.rgba(text.r, text.g, text.b, 0.07)
    readonly property color beatRulerTick: textMuted
    readonly property real beatRulerTickOpacity: 0.9
    readonly property color beatRulerStrongTick: text
    readonly property real beatRulerStrongTickOpacity: 0.9
    // Sizes in pixels, and fractions of the view's or the lane's height.
    // A view lower than beatRulerMinimumViewHeight (a list row's
    // waveform, a 40 px card) has no lane and no numbers, only the lines.
    // The lane is a fifth of the view's height, between 12 and 20 px: the
    // details pane's 80 px view has 16, the popup's and the detail page's
    // the 20 of the most. Its numbers are half the lane, 8 to 10 px.
    readonly property real beatRulerHeightRatio: 0.2
    readonly property real beatRulerMinimumHeight: 12
    readonly property real beatRulerMaximumHeight: 20
    readonly property real beatRulerMinimumViewHeight: 44
    readonly property real beatRulerTickLength: 0.3
    readonly property real beatRulerNumberRatio: 0.5
    readonly property real beatRulerNumberMinimumSize: 8
    readonly property real beatRulerNumberMaximumSize: 10
    readonly property real beatRulerNumberInset: 3
    // The sliced grid (the player bar): gaps cut out of the bars and short
    // marks at their top and bottom edge, as drawn for a 92 px view and
    // scaled to the view's height. Stronger marks in the accent colour,
    // the others muted.
    readonly property real beatSlicedDesignHeight: 92
    readonly property real beatSlicedGap: 2
    readonly property real beatSlicedStrongGap: 4
    readonly property real beatSlicedMark: 4
    readonly property real beatSlicedStrongMark: 7
    readonly property real beatSlicedMarkOpacity: 0.8
    readonly property real beatSlicedMinimumSpacing: 12

    // A waveform is drawn in the look of the software whose analysis it
    // is (WaveformView.look). rekordbox 3Band (rekordbox 7.2's waveform):
    // blue lows, amber mids, white highs, sampled from photos of
    // rekordbox 7.2 on a laptop screen (2026-11-26); to be checked
    // against a screenshot before they are final.
    readonly property color waveformRekordboxLow: "#0050ff"
    readonly property color waveformRekordboxMid: "#e38a26"
    readonly property color waveformRekordboxHigh: "#f2f2ee"
    // How rekordbox puts its three bands together. In the photos blue
    // frames every column and white is the core, which layers each as
    // tall as its own band cannot give (lows and mids are about equally
    // loud in PWV6 and PWV7): the bands are stacked outward from the
    // centre line, high in the core, mid around it, low outside, as far
    // as the photos tell. One switch until a screenshot of the same
    // passage settles it.
    readonly property bool waveformRekordboxStacked: true
    // The stacked sum that fills the height: about the loudest low + mid
    // + high of PWV6 and PWV7 (each 0..1 of 127) on a loud track.
    readonly property real waveformRekordboxStackedFull: 1.2
    // rekordbox Blue (PWAV and PWV3, older exports): a blue going white
    // with each column's whiteness.
    readonly property color waveformRekordboxBlue: "#1e6cff"
    readonly property real waveformRekordboxBlueWhitest: 0.85
    // Engine's look (every waveform from an Engine library): how a Denon player
    // with Engine OS draws its scrolling waveform, three layers mirrored
    // around the centre line, each as tall as its own band, the low one
    // first and the high one on top: a blue envelope, green inside it, a
    // white core. Sampled from photos of a Prime 4 on Engine OS 5.x
    // (the most saturated pixels, against the screen's glare); not
    // official values.
    readonly property color waveformEngineLow: "#0b99e8"
    readonly property color waveformEngineMid: "#23d581"
    readonly property color waveformEngineHigh: "#e4eeee"
    // How opaque the waveform's bars themselves are (#206): translucent
    // enough that the beat grid's lines behind them stay visible through
    // loud passages, while the bars still read clearly. One alpha for
    // every view and every look; the played/unplayed split dims on top of
    // it (WaveformView.unplayedOpacity).
    readonly property real waveformBarOpacity: 0.8
    // How much of the ground lies over the part of a zoomed waveform
    // already played: the part ahead of the playhead is what a DJ reads.
    readonly property real waveformPlayedShade: 0.45
    // Where a track's audio is damaged, on its waveform (#197): the
    // stretch from where it is unreadable to the end shaded, in the danger
    // colour at this opacity, so the bars still show through it, over
    // every waveform look, in both themes.
    readonly property real waveformDamageShadeOpacity: 0.28
    // How long the player bar takes to blend from one track to the next.
    readonly property int playerBlendDuration: 250
    function mix(a, b, t) {
        return Qt.rgba(a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t, a.b + (b.b - a.b) * t, 1.0);
    }

    // ---- Number formatting shared by pages that talk about sizes and
    // durations (stick backup, statistics). Binary units, one decimal
    // above bytes: "23.4 GiB". ----
    // A backup whose last update did not finish, with the library from
    // before it still whole (status "update-unfinished").
    function unfinishedUpdateText(libraryFrom) {
        return "The last update was not finished. This backup holds your library "
            + (libraryFrom ? "from " + new Date(libraryFrom).toLocaleString(Qt.locale(), "d MMM yyyy, HH:mm") + "."
                           : "as it was before that.");
    }

    // A backup whose last run could not read a library ("partial-conflict",
    // "partial-db-too-large"). An update then keeps the copy it had, so the
    // libraries that are in it are named: it may be the only good backup.
    function libraryNotReadText(status, libraries) {
        const why = status === "partial-db-too-large"
            ? "A library's database was too large to back up safely; back it up by hand."
            : "A library could not be read: it was in use, kept changing or gave an error.";
        if (!libraries) {
            return why;
        }
        if (libraries.length === 0) {
            return why + " There is no whole library in this backup.";
        }
        const names = libraries.length === 1 ? libraries[0]
            : libraries.slice(0, -1).join(", ") + " and " + libraries[libraries.length - 1];
        return why + " This backup still holds: " + names
            + (libraries.length === 1 ? ". It may be from an earlier backup." : ". One of them may be from an earlier backup.");
    }

    // A full stick backup is picked by its file, so that is what a list
    // calls it: "SHAKEDOWN_8.zip" reads "SHAKEDOWN_8". The stick label in
    // its manifest is shown beside it only when it differs -- a copy
    // renamed for a new round keeps the old stick's label inside.
    function backupTitle(fileName) {
        return String(fileName || "").replace(/\.zip$/i, "");
    }

    function humanBytes(bytes) {
        if (!bytes || bytes <= 0) return "0 B";
        var units = ["B", "KiB", "MiB", "GiB", "TiB"];
        var value = bytes;
        var unitIndex = 0;
        while (value >= 1024 && unitIndex < units.length - 1) {
            value /= 1024;
            unitIndex++;
        }
        return value.toFixed(unitIndex === 0 ? 0 : 1) + " " + units[unitIndex];
    }

    // A position or length in a track, as a player shows it: "3:07",
    // minutes unbounded ("75:02"), never negative.
    function trackTime(ms) {
        const seconds = Math.floor(Math.max(0, ms) / 1000);
        const rest = seconds % 60;
        return Math.floor(seconds / 60) + ":" + (rest < 10 ? "0" : "") + rest;
    }

    // A tempo as a number: one decimal place, but only when there is one
    // ("128", "127.5"); "" for none (<= 0).
    function formatBpm(bpm) {
        if (bpm === undefined || bpm === null || bpm <= 0) {
            return "";
        }
        const oneDecimal = bpm.toFixed(1);
        return oneDecimal.endsWith(".0") ? oneDecimal.slice(0, -2) : oneDecimal;
    }

    // "~4 min", "~25 s", "~1 h 12 min"; "" for unknown (< 0).
    function humanDuration(seconds) {
        if (seconds === undefined || seconds === null || seconds < 0) return "";
        if (seconds < 60) return "~" + Math.max(1, Math.round(seconds)) + " s";
        var minutes = Math.round(seconds / 60);
        if (minutes < 60) return "~" + minutes + " min";
        var hours = Math.floor(minutes / 60);
        return "~" + hours + " h " + (minutes % 60) + " min";
    }

    // ---- Musical key -> Camelot wheel color. The wheel itself (12
    // positions arranged by the circle of fifths, each with a relative
    // major/minor pair) is a standard, vendor-neutral DJ convention, not
    // any one company's IP -- but the actual *colors* Mixed In Key/
    // Rekordbox/etc. paint each wedge are their own product design, so
    // this is an original palette, not a reproduction: hue is simply the
    // wheel position itself (camelot number 1..12 spread evenly around
    // the color wheel), so two keys that are close together on the
    // wheel -- i.e. harmonically compatible, safe to mix -- also look
    // close together in color. That visual-distance-mirrors-harmonic-
    // distance property is the actual creative idea here, not a
    // particular set of hex codes. Minor vs. major then reads as
    // "moodier, more saturated and darker" vs. "brighter" at the same
    // hue, rather than a hue change, so relative major/minor pairs
    // (e.g. Am/C, both camelot 8) stay visibly related too. ----

    // Pitch class (0=C .. 11=B) -> Camelot number, one table per mode.
    // Derived directly from the wheel's own relative-major/minor
    // pairing (e.g. camelot 8 is A minor *and* C major), not guessed.
    readonly property var camelotMinorByPitchClass: [5, 12, 7, 2, 9, 4, 11, 6, 1, 8, 3, 10]
    readonly property var camelotMajorByPitchClass: [8, 3, 10, 5, 12, 7, 2, 9, 4, 11, 6, 1]
    readonly property var pitchClassByName: ({
        "C": 0, "B#": 0,
        "C#": 1, "Db": 1,
        "D": 2,
        "D#": 3, "Eb": 3,
        "E": 4, "Fb": 4,
        "F": 5, "E#": 5,
        "F#": 6, "Gb": 6,
        "G": 7,
        "G#": 8, "Ab": 8,
        "A": 9,
        "A#": 10, "Bb": 10,
        "B": 11, "Cb": 11,
    })
    // Pitch class -> canonical note name, sharps preferred -- only used
    // to synthesize a note name when the input was already Camelot
    // notation (see parseCamelotKey()'s own comment), so "traditional"
    // notation mode has something to display. There's no "right" answer
    // for which enharmonic spelling to pick when working backwards from
    // a Camelot number alone (nothing in "10A" says whether it means
    // B minor or, enharmonically, Cb minor); sharps are the more common
    // convention in DJ software when one has to be chosen.
    readonly property var noteNameByPitchClassSharp:
        ["C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B"]

    // Parses a key string like "Dm", "F#m", "Bb", "C#" into
    // {camelotNumber: 1..12, isMinor: bool}, or null if it isn't a
    // recognized key spelling (never guessed at -- an unparseable key
    // just gets no color, same "don't fabricate it" stance as
    // conflictText/color-tag handling elsewhere in this codebase).
    //
    // "♯"/"♭" (U+266F/U+266D, the real Unicode music sharp/flat glyphs)
    // are normalized to ASCII "#"/"b" before the lookup -- confirmed via
    // real Engine data that this is not a hypothetical: libdjinterop's
    // own musical_key operator<< (third_party/libdjinterop/include/
    // djinterop/musical_key.hpp) emits these Unicode glyphs for every
    // accidental key ("F♯m", "D♭", ...), so every Engine track whose key
    // isn't a natural note used to fail this lookup and fall back to
    // KeyBadge's plain-text/"unrecognized" display -- not a rare edge
    // case, close to half of any real key distribution given accidentals
    // are as common as naturals.
    // notePart keeps the original ASCII-normalized note+accidental
    // spelling from the input (e.g. "Db" stays "Db", never respelled to
    // "C#") -- only camelotNumber/isMinor collapse enharmonic spellings
    // together. camelotLabel()/colorForKey() only need the latter;
    // traditionalLabel()/traditionalSpokenLabel() below need notePart
    // too, to render the key back out the way it actually reads.
    function parseCamelotKey(keyStr) {
        if (!keyStr || keyStr.length === 0) {
            return null;
        }
        var normalized = keyStr.replace(/♯/g, "#").replace(/♭/g, "b");

        // Camelot notation itself (e.g. "10A", "3B") -- some catalogs
        // store the key field this way already rather than as a musical
        // note name at all (confirmed on real rekordbox DeviceLibrary
        // data: Mixed In Key-style tagging, or a track re-keyed by hand
        // in Camelot terms, both land here as plain text same as any
        // other key). A leading digit is never a valid note-name start,
        // so this can't collide with the musical-notation branch below.
        var camelotMatch = normalized.match(/^(1[0-2]|[1-9])([AB])$/);
        if (camelotMatch) {
            var camelotNum = parseInt(camelotMatch[1], 10);
            var campIsMinor = camelotMatch[2] === "A";
            var byPc = campIsMinor ? camelotMinorByPitchClass : camelotMajorByPitchClass;
            var pc = byPc.indexOf(camelotNum);
            return {camelotNumber: camelotNum, isMinor: campIsMinor, notePart: noteNameByPitchClassSharp[pc]};
        }

        var isMinor = normalized.length > 1 && normalized.charAt(normalized.length - 1) === "m";
        var notePart = isMinor ? normalized.slice(0, -1) : normalized;
        var pitchClass = pitchClassByName[notePart];
        if (pitchClass === undefined) {
            return null;
        }
        var camelotNumber = isMinor ? camelotMinorByPitchClass[pitchClass] : camelotMajorByPitchClass[pitchClass];
        return {camelotNumber: camelotNumber, isMinor: isMinor, notePart: notePart};
    }

    function camelotLabel(keyStr) {
        var parsed = parseCamelotKey(keyStr);
        return parsed ? (parsed.camelotNumber + (parsed.isMinor ? "A" : "B")) : "";
    }

    function colorForKey(keyStr) {
        var parsed = parseCamelotKey(keyStr);
        if (!parsed) {
            return textMuted;
        }
        var hue = (parsed.camelotNumber - 1) / 12;
        return parsed.isMinor ? Qt.hsla(hue, 0.55, 0.38, 1.0) : Qt.hsla(hue, 0.65, 0.55, 1.0);
    }

    // Short badge label in proper musical (not Camelot) notation, e.g.
    // "F♯m", "D♭", "C" -- the real Unicode sharp/flat glyphs, not the
    // ASCII "#"/"b" this app's internal parsing normalizes to (or
    // whatever a given catalog format happens to store; rekordbox and
    // Engine don't even agree with each other -- see parseCamelotKey's
    // own comment on libdjinterop emitting these glyphs natively).
    function traditionalLabel(keyStr) {
        var parsed = parseCamelotKey(keyStr);
        if (!parsed) {
            return "";
        }
        var glyphed = parsed.notePart.replace("#", "♯").replace("b", "♭");
        return glyphed + (parsed.isMinor ? "m" : "");
    }

    // Full spoken form for a tooltip, e.g. "C major", "F♯ minor" -- pairs
    // with traditionalLabel()'s short badge form, spelling out
    // major/minor in full rather than the "m"/(nothing) suffix
    // shorthand, since a tooltip has the room and "how do I actually say
    // this" is the whole point of hovering for detail.
    function traditionalSpokenLabel(keyStr) {
        var parsed = parseCamelotKey(keyStr);
        if (!parsed) {
            return "";
        }
        var noteLetter = parsed.notePart.charAt(0);
        var accidental = parsed.notePart.length > 1 ? parsed.notePart.charAt(1) : "";
        var glyphedNote = noteLetter + accidental.replace("#", "♯").replace("b", "♭");
        return glyphedNote + " " + (parsed.isMinor ? "minor" : "major");
    }

    // Legible text color for a badge painted with colorForKey()'s output
    // -- computed from real luminance rather than assumed from the HSL
    // lightness that produced it, since the same lightness renders
    // visually lighter or darker depending on hue.
    function contrastingTextColor(bg) {
        var luminance = 0.299 * bg.r + 0.587 * bg.g + 0.114 * bg.b;
        return luminance > 0.6 ? "#000000" : "#ffffff";
    }
    // Black or white, whichever stands out more from `bg` (the contrast ratio
    // of WCAG): for text on a colour a player gave a cue, some of which leave
    // white on orange or black on blue hard to read by the rule above.
    function mostReadableOn(bg) {
        const linear = (c) => c <= 0.04045 ? c / 12.92 : Math.pow((c + 0.055) / 1.055, 2.4);
        const luminance = 0.2126 * linear(bg.r) + 0.7152 * linear(bg.g) + 0.0722 * linear(bg.b);
        return (luminance + 0.05) / 0.05 >= 1.05 / (luminance + 0.05) ? "#000000" : "#ffffff";
    }

    // ---- Font scale -- every size a multiple of the system's own font
    // point size, never an absolute number. Sourced from
    // SystemFontMetrics (system_font_metrics.hpp), which reads
    // QFontDatabase::systemFont() -- a direct, live query of the
    // platform theme's current font hint, not QGuiApplication::font()
    // (the app's own currently-set default font, which only reflects
    // the platform theme once something has copied it in there, at
    // timing that isn't guaranteed). A few desktops/build configs report
    // pointSize as -1 (pixel-size-only fonts), so fall back to a
    // conventional default rather than propagate a nonsensical negative
    // multiplier.
    //
    // A previous attempt at this (SystemFontWatcher, reverted -- see git
    // history around commit d32a548) read QGuiApplication::font()
    // through a QEvent::ApplicationFontChange event filter and produced
    // visibly undersized icons/text at startup: that event apparently
    // never fired for a platform-theme-driven change here, so the
    // binding latched onto whatever wrong value QGuiApplication::font()
    // held at first evaluation and nothing ever corrected it.
    // QFontDatabase::systemFont() has no such "has it been copied in
    // yet" gap to begin with -- confirmed via a temporary startup debug
    // print that it already reads correctly at Component.onCompleted --
    // and SystemFontMetrics.changed() (QEvent::ThemeChange, the event
    // for "the platform theme itself changed") keeps it live afterward.
    //
    // smallestReadablePointSize is the platform's own definition of the
    // smallest comfortably-readable UI text size (Plasma's own
    // "smallest font" setting on this platform, backed by whatever
    // QPlatformTheme is active elsewhere -- Windows/macOS included, no
    // platform-specific code needed here) -- a hard floor applied to
    // every font role below that can shrink smaller than the base size.
    // Roles that only ever scale up from the base can't go under the
    // floor once the base can't, so they don't need it applied again.
    readonly property real smallestReadablePointSize: SystemFontMetrics.smallestReadablePointSize > 0
        ? SystemFontMetrics.smallestReadablePointSize : 7
    readonly property real baseFontPointSize: Math.max(smallestReadablePointSize,
        SystemFontMetrics.generalPointSize > 0 ? SystemFontMetrics.generalPointSize : 10)
    readonly property real fontTiny: Math.max(smallestReadablePointSize, baseFontPointSize * 0.85)
    readonly property real fontSmall: Math.max(smallestReadablePointSize, baseFontPointSize * 0.92)
    readonly property real fontNormal: baseFontPointSize
    readonly property real fontMedium: baseFontPointSize * 1.15
    readonly property real fontLarge: baseFontPointSize * 1.4
    readonly property real fontXLarge: baseFontPointSize * 1.6
    readonly property real fontHuge: baseFontPointSize * 2.2

    // ---- Icon sizes -- linked to the same system font as the text
    // rather than to hardcoded pixels, so an icon scales the way the
    // text beside it does. iconScale is the one deliberate pt-to-px
    // conversion this needs (Item/Layout sizes are pixels, font sizes
    // are points).
    //
    // It divides a PIXEL size by a pixel reference. `baseFontPointSize
    // / 10.0` divided a point size by the point size Plasma happens to
    // default to, and a point is not the same number of pixels
    // everywhere: Qt reports a screen as 96 dpi on Linux and Windows
    // and 72 on macOS, so the same UI font arrives as 10 from Plasma
    // and 13 from Cocoa. Both are about 13 px and both are right, but
    // read as a scale, 13 against 10 made every icon, margin and
    // padding 30% bigger on macOS while the text -- which goes through
    // font.pointSize and converts properly -- stayed where it was. The
    // furniture grew around the words. (Measured on a Mac: 13pt at
    // 72 dpi, so scaled(32) came out 41.6 px against Linux's 32.)
    //
    // Linux and Windows are unchanged by construction rather than by
    // tuning: at 96 dpi, pt * 96/72 / (10 * 96/72) is exactly pt / 10
    // for every font size, so a Plasma user at 10pt or at 14pt gets
    // precisely what they got before. macOS comes to meet them.
    //
    // It goes through baseFontPointSize, not the raw system size, so
    // the smallest-readable floor still applies to the furniture as it
    // did; and it converts with this screen's own pt-to-px factor
    // rather than a hardcoded one, so generalPointSizeOverride still
    // grows every scaled() length the way its tests expect.
    readonly property real referenceFontPixelSize: 10 * 96 / 72
    readonly property real pixelsPerPoint: (SystemFontMetrics.generalPointSize > 0
        && SystemFontMetrics.generalPixelSize > 0)
        ? SystemFontMetrics.generalPixelSize / SystemFontMetrics.generalPointSize : 96 / 72
    readonly property real iconScale: baseFontPointSize * pixelsPerPoint / referenceFontPixelSize
    readonly property real iconSizeSmall: scaled(32)
    readonly property real iconSizeNormal: scaled(40)
    readonly property real iconSizeLarge: scaled(48)

    // The height of a page header's pickers: LibrarySourceToggle and the
    // Sort by combo on Browse, which sit one above the other at the right
    // of the header and read as a pair. Left to themselves they came out
    // at whatever their styles made of their contents, and never agreed:
    // 23 and 40 px under the pinned Basic style, 33 and 32 under KDE's
    // desktop style, at 10 pt. 32 is KDE's own combo height at 10 pt.
    readonly property real compactControlHeight: scaled(32)

    // The corner every box this app draws itself is rounded by. It was
    // the literal 4 repeated across the QML, which was fine while the
    // active style rounded its own controls to roughly the same amount
    // and wrong the moment one did not: Basic draws square, so a card
    // whose background came from the style sat square beside a badge
    // this app drew at 4. One number, and the controls that borrow their
    // background from the style get given one of their own.
    readonly property real cornerRadius: scaled(4)
    // Cover art's corners (ArtworkImage, and the placeholder tile behind
    // one): half the usual radius on a small cover, where the full one
    // eats too much of the picture, the usual one from iconSizeLarge up.
    function coverRadius(side) {
        return side < iconSizeLarge ? cornerRadius / 2 : cornerRadius;
    }
    // How far a control may draw outside itself, which a clipping
    // container has to leave room for: FluentWinUI3's keyboard-focus
    // frame sits 3 px around its control (FocusFrame.outerFrameSize),
    // and cards flush with a clip's edge lost that side of it. Not
    // scaled: the style's frame is not either.
    readonly property real focusRoom: 3
    // A popup floating over the page -- the Camelot wheel, a picker -- is
    // a layer above the cards, and rounds a little more than they do so
    // it reads as one.
    readonly property real popupRadius: scaled(8)

    // The width of the compact combos that sit in a page header -- the
    // library picker and Browse Library's sort combo. One number so the
    // two on one row are the same width; they were 160 and 140, and the
    // shorter one clipped "Playlist Order".
    readonly property real compactComboWidth: scaled(180)

    // The URL of a bundled Breeze icon (qml/icons/breeze/<name>.svg), for
    // a button's icon.source; SeabassIcon draws one on its own. The same
    // URL in the app and under test, since both register the icons at
    // this path (see the test module in the top-level CMakeLists.txt).
    function iconUrl(name) {
        return "qrc:/qt/qml/SeabassGui/qml/icons/breeze/" + name + ".svg";
    }

    // ---- pixel snapping --------------------------------------------
    //
    // Anything drawn at a fraction of a pixel comes out blurred: a
    // one-pixel separator becomes two half-lit rows, and a line of text
    // whose baseline lands mid-pixel fades out along the bottom instead
    // of ending, which reads on screen as the letters being shaved off
    // at the baseline.
    //
    // Centring is where most of it comes from -- (parent.width - width)
    // / 2 is a half pixel whenever those two differ by an odd number --
    // and a fractionally scaled display makes it worse, because there a
    // whole *logical* pixel is still a fraction of a device one: at
    // Plasma's 1.5 scaling every other logical pixel sits on a half
    // device pixel, so Math.round() alone is not enough.
    //
    // snap() therefore rounds to whole device pixels, which needs the
    // ratio pushed in from Main.qml: Screen is an attached property,
    // readable only from an Item or Window, and this is a QtObject
    // singleton -- the same reason the Material colours arrive by
    // Binding rather than being read here. The default of 1 leaves it a
    // plain Math.round() until that binding has run, never a divide by
    // zero.
    property real devicePixelRatio: 1
    function snap(value) {
        return Math.round(value * devicePixelRatio) / devicePixelRatio;
    }

    // A length drawn from the design's own pixel counts: taken to this
    // system's font scale and then onto the pixel grid in one step, so
    // `Theme.scaled(8)` stands where a bare 8 used to. Every length that
    // read `8 * Theme.iconScale` goes through here instead, because
    // that product is a fraction for any system font size that isn't the 10pt
    // default -- and a fraction is what puts a control's edge between two
    // pixels and its label half a pixel off the line above it.
    function scaled(px) {
        return snap(px * iconScale);
    }

    // ---- spacing scale --------------------------------------------
    //
    // One page, one left edge. These exist because the page they were
    // added for had four different left edges on screen at once -- a
    // header inset by 10, a body by 16, a card's contents by 30, and a
    // breadcrumb whose hover pill pushed its text out by another 8 --
    // and none of the four was a decision anyone had made.
    //
    // pageMargin insets a page's body AND its header, which is what
    // puts the breadcrumb and the first line of content on one vertical
    // line. On the header that line is the edge of BackBreadcrumb's
    // round Back button; the eyebrow and title beside it share a left
    // edge of their own, one button and one gap in. crumbTextInset is
    // the hover pill's padding where a list of pills (the home rail)
    // has to put the text inside them on a line.
    //
    // Unscaled on purpose. These are gaps between things, not type, and
    // the pages already in the tree use these same numbers literally --
    // so adopting the tokens moves nothing that was already right.
    // The gap a page's header leaves under itself, so the breadcrumb is
    // not sitting directly on the first line of the body. Set as a
    // ToolBar's bottomPadding by every page's header; the other three
    // sides stay zeroed so the header's horizontal inset is pageMargin
    // and nothing else (see any page's header comment for why).
    //
    // Twice the page margin, and the reason is the headers themselves, not
    // taste. Every page's header lays its row out with
    // `anchors.fill: parent; anchors.margins: Theme.pageMargin` inside a
    // ToolBar that sizes itself to that row's natural height. The top
    // margin pushes the row down by a page margin and nothing makes the
    // bar any taller for it, so the row overruns the bottom by exactly
    // that much -- into this padding. At 16 the overrun ate all 16 and the
    // breadcrumb sat flush on the bar's bottom edge on every page: 16 px
    // above it, 0 below (measured, tst_PagesCompile). It had been doubled
    // from 8 once already for looking crowded, which only filled the
    // overrun. A page margin of it is the overrun; the second is the room
    // below the crumb, matching the room above.
    readonly property real headerBottomPadding: pageMargin * 2

    // The room a reader sees under a breadcrumb: one page margin, on every
    // page. Not headerBottomPadding, which is that plus the overrun
    // described above and is only right as a ToolBar's bottomPadding. The
    // headers with a second row under the crumb (Browse, Duplicates, Clean
    // Up) space that row from the crumb with this. They used
    // headerBottomPadding for it, which was the same number until the
    // overrun was folded in, and then put 32 px between Browse's crumb and
    // its search field -- exactly the test's ceiling on a Mac, and over it
    // with Linux's fonts.
    readonly property real crumbGap: pageMargin
    readonly property real pageMargin: 16
    readonly property real cardPadding: 16
    readonly property real sectionSpacing: 14   // between blocks down a page
    // Room under a page's last item, so it never ends flush on the edge
    // (above the player bar while a track is loaded).
    readonly property real pageEndCushion: 16
    readonly property real rowSpacing: 10       // between controls across a row
    readonly property real tightSpacing: 6      // a label and the thing it labels
    // Charts (the cue points pie on Library Statistics): the colour key
    // beside a legend entry, and the gap cut between two slices so they
    // read as two even where they meet. The same gap parts the covers of
    // a playlist's mosaic (PlaylistCoverMosaic).
    readonly property real chartSwatchSize: scaled(10)
    readonly property real chartSliceGap: 2
    readonly property real crumbTextInset: scaled(8)
    // The round Back button at the start of every section page's header
    // (BackBreadcrumb): a circle this wide, sized with the type so it
    // stays a comfortable target beside the title it sits next to.
    readonly property real headerBackButtonSize: scaled(34)
    // How far a card's TEXT sits from the card's own left edge, and
    // therefore how far anything outside a card has to be inset to line
    // up with it. Named because two places have to agree: HealthCheckCard
    // sets its content margin from this, and a page putting a bare label
    // among cards insets it by the same amount. They were 20 and 0, so
    // "Checked <stick> just now." sat twenty pixels left of the card text
    // directly above it, and every card drew a second text column the
    // bare labels never joined.
    readonly property real cardTextInset: 20

    // ---- The home screen's three forms, by the window's width -------
    //
    // Wide: the rail as a column at the left, the cards two to a row.
    // Medium: the rail still a column, the cards one to a row. Narrow:
    // the rail as a grid of chips above the pane, the cards one to a row.
    //
    // The rail column's width (HomeRail's implicitWidth).
    readonly property real homeRailWidth: scaled(200)
    // The widest title a home card carries, and how wide that is in the
    // font the card draws it in (ActionCard's large title).
    //
    // Measured, not written down, because the font is not ours to know:
    // titleFamily is not bundled, so where Manrope is not installed a
    // title is drawn in the system's own sans, and the same words at the
    // same size are 235 px in Noto Sans SemiBold and 275 px in DejaVu
    // Sans Bold.
    // tst_StickListPage holds every card's title against this one, so a
    // longer title added later fails there.
    readonly property string homeCardWidestTitle: qsTr("Sync after %1 Export").arg(FormatLabels.rekordbox)
    readonly property real homeCardTitleSize: cardTitleSize * 1.1
    readonly property TextMetrics homeCardTitleMetrics: TextMetrics {
        text: root.homeCardWidestTitle
        font.family: root.titleFamily
        font.weight: root.cardTitleWeight
        font.pointSize: root.homeCardTitleSize
    }
    // The narrowest a home card may be: its padding, icon and gap (66 px
    // at 10 pt), the widest standard title on one line and the right
    // padding. Never under 300 px at 10 pt, so that the long subtitles
    // take two lines rather than three or four. The two widths below are
    // built on this one, so the forms change where the cards have room,
    // whatever the font.
    readonly property real homeCardMinWidth: Math.max(scaled(300),
        snap(cardPadding + iconSizeNormal + rowSpacing
             + Math.ceil(homeCardTitleMetrics.advanceWidth) + cardPadding))
    // From this width up, the medium form: the page margins, the rail
    // column, the gap beside it, the pane's room for a card's focus frame
    // on either side (focusRoom, StickListPage's homePane) and one card
    // column of the narrowest width. Below it, the narrow form.
    readonly property real homeMediumWidth: 2 * pageMargin + homeRailWidth + pageMargin + 2 * focusRoom
                                            + homeCardMinWidth
    // From this width up, the wide form: the medium form plus a second
    // card column and the gap between the two.
    readonly property real homeWideWidth: homeMediumWidth + rowSpacing + homeCardMinWidth

    // ---- Transport -- the player's play key (PlayerBar.qml) -------
    //
    // The key takes the form of the deck the track plays on: a round pad
    // for a track from either Rekordbox catalog, a wide flat key for one
    // from Engine. Forms and light evoke the hardware and reproduce
    // nothing of anyone's trade dress, the stance LibrarySourceToggle
    // takes with its glyphs. The pad is the height of the artwork square
    // beside it, which is a plain 64 today, so these are not scaled
    // either: the two would otherwise part at any font size but 10 pt.
    readonly property real transportPadSize: 64
    readonly property real transportKeyWidth: 100
    readonly property real transportKeyRadius: 9
    // The key's inset face, and how far in from the key's edge it sits.
    readonly property real transportFaceInset: 5
    readonly property real transportRimWidth: 2
    // A dark key on any ground, as it is on a deck of any colour, and lit
    // in transport green, the one colour every DJ reads as "playing".
    // Fixed regardless of useSystemTheme, like the brand colours above.
    readonly property color transportBody: "#0e1114"
    readonly property color transportFace: "#23282d"
    readonly property color transportInkOff: "#9aa5ad"
    readonly property color transportLit: "#35d97e"
    // Paused, the key gives the deck's own idle signal: the Pioneer form
    // blinks, on and off in equal halves, once a second; the Denon key
    // breathes on a sine. Both from memory of the decks, not measured.
    readonly property int transportBlinkHalfPeriod: 500
    readonly property int transportBreathHalfPeriod: 1100
    // The play triangle folds into the two pause bars, and back, rather
    // than swapping: long enough to be seen as a fold, short enough that
    // the key never lags the press.
    readonly property int transportMorphDuration: 220

    // ---- Titles -- a dedicated (non-bold) display face + scale, set once
    // here and consumed only via PageTitle.qml, so every page title stays
    // consistent. Falls back to the platform's default sans if "Manrope"
    // isn't installed -- no font is bundled with the app.
    readonly property string titleFamily: "Manrope"
    readonly property int titleWeight: Font.Medium
    readonly property real titleMedium: baseFontPointSize * 2.0
    readonly property real titleLarge: baseFontPointSize * 2.6
    // The breadcrumb row, a step down from titleMedium. That row carries
    // three pieces of text where the rest of a header carries one, and at
    // title size the three of them were what pushed the stick's name into
    // an ellipsis on a window nobody would call narrow. The house icon
    // that starts the row is deliberately NOT on this step -- an icon
    // reads smaller than text of the same nominal size, and it is the one
    // thing in the row a reader aims a click at.
    readonly property real titleCrumb: baseFontPointSize * 1.7

    // ---- Rest of the type system -- see docs/design/type-scale.html.
    // Subtitle/card title share the title family, just smaller than a
    // page title; table headers and stat values get their own dedicated
    // (mono, for tabular figures) family so numeric columns actually
    // line up. Card titles get their own weight, a step heavier than
    // titleWeight -- at card-title size, Medium next to the card's own
    // muted description text didn't read as distinct enough. ----
    readonly property real subtitleSize: baseFontPointSize * 1.3
    readonly property int cardTitleWeight: Font.DemiBold
    readonly property real cardTitleSize: baseFontPointSize * 1.15
    readonly property string dataFamily: "IBM Plex Mono"
    // The catalog glyphs (LibrarySourceToggle, FormatToggle): the one face
    // that is bundled, a three-glyph subset of Noto Sans Symbols2, because
    // their centring is measured against its metrics and a system
    // fallback (macOS and Windows have no Noto) puts them off by pixels.
    //
    // It is called "Seabass Symbols" and not "Noto Sans Symbols2", which
    // is what the subset declared until the QML suite moved onto a real
    // display and caught it. A Linux box with Noto installed then has
    // TWO faces answering to that one family name, the system's full one
    // and this three-glyph subset, and which one gets painted is not
    // ours to decide -- while TextMetrics, which the glyph's centring is
    // computed from, measures the other. That is a 4.5 px offset in the
    // toggle on a machine that has the font, and nothing at all on one
    // that does not, which is exactly the kind of difference a bundled
    // face exists to remove. A name nothing else can answer to settles
    // it. The fallback string below is the real Noto family, still worth
    // having where the resource fails to load at all.
    readonly property FontLoader symbolFont: FontLoader {
        source: "qrc:/qt/qml/SeabassGui/qml/fonts/NotoSansSymbols2-Seabass.ttf"
    }
    readonly property string symbolFamily: symbolFont.status === FontLoader.Ready
        ? symbolFont.font.family : "Noto Sans Symbols2"
    readonly property real dataSize: baseFontPointSize * 1.8
    readonly property real tableHeaderSize: baseFontPointSize * 0.85

    // ---- Motion -- one shared duration for small, frequent state
    // changes (a row fading in/out of relevance, a hover highlight)
    // rather than each call site picking its own number. Deliberately
    // short: this is for "smooth the edge off an instant change," not a
    // deliberate, noticeable animation -- see CamelotWheelPopup.qml's
    // wedge fade and MatchingPage.qml's row fade for the first
    // uses.
    readonly property int shortTransitionDuration: 120

    // Long enough to be followed by the eye rather than merely smoothed:
    // for a thing arriving or leaving that the user should SEE arrive,
    // such as a stick appearing in the list when it is plugged in. A
    // third of a second reads as a movement; the 120 above reads as a
    // screen that changed while you blinked.
    readonly property int arrivalTransitionDuration: 320
    // Leaving is a touch quicker than arriving. A thing going away has
    // nothing left to look at once it has gone, and matching the two
    // makes removal feel like the list is hesitating.
    readonly property int departureTransitionDuration: 240

    // Longer than any of those, for something whose fade is the point
    // rather than the cost: the fullscreen ring's controls coming out to
    // meet the pointer and sinking away again when it stops. Nobody is
    // waiting on the result, so there is nothing to hurry, and over
    // two thirds of a second the controls read as surfacing rather than
    // as a screen that switched. Used with an eased curve, so the fade
    // is not caught starting or stopping either.
    readonly property int fadeTransitionDuration: 700
}
