// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

.pragma library

// A local file goes through the cover cache (gui/cover_cache.hpp): a cover
// read once is not read from the stick again, in this run or the next, and
// one that is only in a browsed stick backup's archive is read from there
// (#226). Anything else loads as it is.
function cached(url) {
    const text = url.toString();
    return text.startsWith("file:") ? "image://cover/" + encodeURIComponent(text) : text;
}
