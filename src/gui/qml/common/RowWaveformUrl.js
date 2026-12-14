// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

.pragma library

// The id of a row waveform strip (gui/row_waveform_image_provider.hpp):
// everything the strip is drawn from, as JSON, written in hex as UTF-16
// units, so that no character of it can be changed on the way through the
// URL. The size is the Image's sourceSize, not part of the id.
// RowWaveformImageProvider::idFor() makes the same.
//
// `cues` are the rows' cue maps: positionMs, kind ("hot" or not), color,
// loopEndMs (isLoop), hotCueNumber.
function url(format, libraryPath, sourceId, durationMs, revision, cues) {
    const list = [];
    for (const cue of cues || []) {
        list.push([
            Number(cue.positionMs) || 0,
            cue.kind === "hot" ? 1 : 0,
            cue.isLoop === true && cue.loopEndMs > 0 ? Number(cue.loopEndMs) : -1,
            cue.color && String(cue.color).charAt(0) === "#" ? String(cue.color) : "",
            Number(cue.hotCueNumber) || 0
        ]);
    }
    const text = JSON.stringify({f: format, p: libraryPath, s: sourceId, d: durationMs, r: revision, c: list});
    let id = "";
    for (let i = 0; i < text.length; ++i) {
        id += (text.charCodeAt(i) + 0x10000).toString(16).substring(1);
    }
    return "image://rowwave/" + id;
}
