// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QLatin1Char>
#include <QString>
#include <QStringList>
#include <QVariantList>
#include <QVariantMap>

#include <vector>

#include "domain/replaced_values.hpp"
#include "domain/track.hpp"
#include "gui/qt_path.hpp"
#include "gui/stick_catalogs.hpp"

namespace seabass::gui
{

// The two strings every metadata row renders, in one place.
//
// Three lists show the same track in the same shape -- what is stored,
// what a restore would put back, what a backup would take -- through one
// delegate (MetadataTrackDelegate). They had three identical copies of
// these two functions between them, which is three chances for one list
// to start spelling a loop or a duration differently from its neighbour
// on the page.

// "6:01", and "--:--" for a length nothing could read. Not "0:00": a
// track of no length and a track of unknown length are different facts,
// and only one of them is alarming.
inline QString metadataDurationText(double seconds)
{
    if (seconds <= 0.0) {
        return QStringLiteral("--:--");
    }
    const int total = static_cast<int>(seconds + 0.5);
    return QStringLiteral("%1:%2").arg(total / 60).arg(total % 60, 2, 10, QLatin1Char('0'));
}

// "a", "a and b", "a, b and c".
inline QString metadataSpokenList(const QStringList &items)
{
    if (items.size() <= 1) {
        return items.join(QString());
    }
    return items.mid(0, items.size() - 1).join(QStringLiteral(", ")) + QStringLiteral(" and ") + items.last();
}

// "1 cue", "4 cues".
inline QString metadataCounted(int count, const char *one)
{
    return QStringLiteral("%1 %2%3").arg(count).arg(QLatin1String(one), count == 1 ? QString() : QStringLiteral("s"));
}

// "Aria - Overture", or the file's name where the title is missing.
inline QString metadataTrackName(const domain::Track &track)
{
    const QString name = QString::fromStdString(track.title.empty() ? track.filename : track.title);
    return track.artist.empty() ? name : QString::fromStdString(track.artist) + QStringLiteral(" - ") + name;
}

// "4 stars", or "ratings of 2 and 4 stars" where libraries differ.
inline QString metadataRatingsReplaced(const domain::ReplacedValues &replaced)
{
    if (replaced.moreRatings.empty()) {
        return metadataCounted(*replaced.rating, "star");
    }
    QStringList stars{QString::number(*replaced.rating)};
    for (const int more : replaced.moreRatings) {
        stars << QString::number(more);
    }
    return QStringLiteral("ratings of %1 stars").arg(metadataSpokenList(stars));
}

// "replaces 1 cue, 4 stars and the comment": what is there now and would go.
// Empty where nothing goes.
inline QString metadataReplacesText(const domain::ReplacedValues &replaced)
{
    QStringList gone;
    if (replaced.cues > 0) {
        gone << metadataCounted(replaced.cues, "cue");
    }
    if (replaced.engineCues > 0) {
        gone << QStringLiteral("%1 of Engine's own cues").arg(replaced.engineCues);
    }
    if (replaced.cueNames > 0) {
        gone << metadataCounted(replaced.cueNames, "cue name");
    }
    if (replaced.rating) {
        gone << metadataRatingsReplaced(replaced);
    }
    if (replaced.playCount) {
        gone << metadataCounted(*replaced.playCount, "play");
    }
    if (!replaced.comment.empty()) {
        gone << (replaced.moreComments.empty() ? QStringLiteral("the comment") : QStringLiteral("the comments"));
    }
    if (!replaced.genre.empty()) {
        gone << QStringLiteral("the genre");
    }
    if (replaced.playlists) {
        gone << QStringLiteral("the playlists");
    }
    return gone.isEmpty() ? QString() : QStringLiteral("replaces ") + metadataSpokenList(gone);
}

// The same as a sentence that starts with `opening`, with the comment's text,
// which a badge has no room for. `cueCount` is how many cues are there now;
// `onConflict` is added where the row is left to be ticked by hand, unless the
// reason is that nothing tells which is newer, or that a library could not be
// read, which the caller says itself: that one also counts where nothing goes.
inline QString metadataReplacesNote(const domain::ReplacedValues &replaced, int cueCount, const QString &opening,
                                    const QString &onConflict = {})
{
    QStringList gone;
    if (replaced.cues > 0) {
        gone << (replaced.cues < cueCount ? QStringLiteral("%1 of its %2 cues").arg(replaced.cues).arg(cueCount)
                                          : QStringLiteral("its ") + metadataCounted(replaced.cues, "cue"));
    }
    if (replaced.engineCues > 0) {
        gone << QStringLiteral("%1 of Engine's own cues").arg(replaced.engineCues);
    }
    if (replaced.cueNames > 0) {
        gone << (replaced.cueNames == 1 ? QStringLiteral("the name of 1 cue")
                                        : QStringLiteral("the names of %1 cues").arg(replaced.cueNames));
    }
    if (replaced.rating) {
        gone << QStringLiteral("its ") + metadataRatingsReplaced(replaced);
    }
    if (replaced.playCount) {
        gone << QStringLiteral("its ") + metadataCounted(*replaced.playCount, "play");
    }
    if (!replaced.comment.empty()) {
        const auto quoted = [](const std::string &comment) {
            return QStringLiteral("“%1”").arg(QString::fromStdString(comment).simplified());
        };
        QStringList comments{quoted(replaced.comment)};
        for (const std::string &more : replaced.moreComments) {
            comments << quoted(more);
        }
        gone << (comments.size() == 1 ? QStringLiteral("its comment ") : QStringLiteral("its comments ")) + metadataSpokenList(comments);
    }
    if (!replaced.genre.empty()) {
        gone << QStringLiteral("its genre “%1”").arg(QString::fromStdString(replaced.genre).simplified());
    }
    if (replaced.playlists) {
        gone << QStringLiteral("its playlists");
    }
    if (gone.isEmpty()) {
        return {};
    }
    // Concatenated: a comment may hold a "%1" of its own.
    return opening + QStringLiteral(": ") + metadataSpokenList(gone) + QLatin1Char('.')
        + (replaced.libraryUnread  ? QString()
           : replaced.orderUnknown ? QStringLiteral(" Seabass can't tell which is newer: compare the two before you tick this track.")
           : replaced.conflict   ? onConflict
                                 : QString());
}

// Every cue on a line, for the hover tooltip on a row's cue badge. Built
// from a list already in memory, so it costs nothing the scan did not
// already pay for -- unlike the browse list's version, which has to go
// back to the database and is therefore called on hover only.
inline QString metadataCueSummary(const std::vector<domain::CuePoint> &cues)
{
    if (cues.empty()) {
        return {};
    }
    QStringList lines;
    for (const auto &cue : cues) {
        QString line = cue.kind == domain::CuePoint::Kind::Hot
            ? QStringLiteral("Hot cue %1").arg(cue.hotCueNumber)
            : QStringLiteral("Memory cue");
        line += QStringLiteral(" at ") + metadataDurationText(cue.positionMs / 1000.0);
        if (cue.isLoop) {
            line += QStringLiteral(" (loop)");
        }
        if (!cue.comment.empty()) {
            line += QStringLiteral(": ") + QString::fromStdString(cue.comment);
        }
        lines << line;
    }
    return lines.join(QLatin1Char('\n'));
}

// The cues as WaveformView draws them: one map per cue, in the shape
// every other track list in Seabass hands it. The one conversion for all
// three metadata lists, the store's own browse list included.
inline QVariantList metadataCueList(const std::vector<domain::CuePoint> &cues)
{
    QVariantList list;
    for (const auto &cue : cues) {
        QVariantMap entry;
        entry[QStringLiteral("kind")] =
            cue.kind == domain::CuePoint::Kind::Hot ? QStringLiteral("hot") : QStringLiteral("memory");
        entry[QStringLiteral("hotCueNumber")] = cue.hotCueNumber;
        entry[QStringLiteral("positionMs")] = cue.positionMs;
        entry[QStringLiteral("positionText")] = metadataDurationText(cue.positionMs / 1000.0);
        entry[QStringLiteral("isLoop")] = cue.isLoop;
        entry[QStringLiteral("loopEndMs")] = cue.loopEndMs;
        entry[QStringLiteral("color")] = QString::fromStdString(cue.color);
        entry[QStringLiteral("comment")] = QString::fromStdString(cue.comment);
        list << entry;
    }
    return list;
}

// The catalog row a stick track's waveform can be read from, or null.
//
// A metadata backup holds no waveforms (docs/metadata-backup-plan.md),
// so a row on either metadata page can only show one the stick itself
// carries. rekordbox first, because its preview is an ANLZ file read on
// its own; Engine's needs its database opened. OneLibrary has no
// waveform reader at all, and a track only it lists has none to show.
inline const domain::CatalogRowRef *waveformCatalogRow(const domain::Track &track)
{
    for (const char *format : {"rekordbox", "engine"}) {
        for (const auto &row : track.catalogRows) {
            if (row.format == format && !row.sourceId.empty()) {
                return &row;
            }
        }
    }
    return nullptr;
}

// catalogPathForFormat(), as the QString path a page and a change hold.
inline QString catalogQtPathForFormat(const QString &libraryPath, const std::string &format)
{
    return qtPathFromUtf8(catalogPathForFormat(libraryPath.toStdString(), format));
}

// Where the waveform of `stickTrack` can be read, on the stick whose
// catalog `libraryPath` is: {format, libraryPath, sourceId} for
// PlaybackController::waveformFor, at the path for that row's own format,
// or an empty map when no catalog row has one to offer. What both
// metadata pages' waveformSourceAt() answer, for the row a page opened.
inline QVariantMap metadataWaveformSource(const domain::Track &stickTrack, const QString &libraryPath)
{
    if (libraryPath.isEmpty()) {
        return {};
    }
    const auto *catalogRow = waveformCatalogRow(stickTrack);
    if (catalogRow == nullptr) {
        return {};
    }
    return {
        {QStringLiteral("format"), QString::fromStdString(catalogRow->format)},
        {QStringLiteral("libraryPath"), catalogQtPathForFormat(libraryPath, catalogRow->format)},
        {QStringLiteral("sourceId"), QString::fromStdString(catalogRow->sourceId)},
    };
}

}  // namespace seabass::gui
