// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QString>
#include <QStringList>

#include <algorithm>
#include <vector>

#include "domain/track.hpp"

namespace seabass::gui
{

// The first few titles, and how many more there are.
inline QString namedTracks(const QStringList &titles)
{
    constexpr int Named = 3;
    const QString names = titles.mid(0, Named).join(QStringLiteral(", "));
    return titles.size() > Named ? names + QStringLiteral(" and %1 more").arg(titles.size() - Named) : names;
}

// What a page says of the tracks it left alone because of their cues
// (#263). Empty for none. Restore Metadata is named only where it can help:
// nothing writes to an Engine row with a damaged blob.
inline QString unreadCuesText(const std::vector<domain::Track> &tracks)
{
    QStringList rekordbox;
    QStringList engine;
    QStringList missing;
    for (const domain::Track &track : tracks) {
        const QString title = QString::fromStdString(track.title.empty() ? track.filename : track.title);
        if (!track.cuesDamaged) {
            missing << title;
            continue;
        }
        const bool inRekordbox = track.catalogRows.empty()
            ? track.format != "engine"
            : std::any_of(track.catalogRows.begin(), track.catalogRows.end(), [](const domain::CatalogRowRef &row) {
                  return row.cuesDamaged && row.format != "engine";
              });
        (inRekordbox ? rekordbox : engine) << title;
    }
    QStringList said;
    const auto say = [&said](QStringList titles, const QString &one, const QString &many, const QString &hint) {
        titles.removeDuplicates();
        if (titles.isEmpty()) {
            return;
        }
        said << (titles.size() == 1 ? one + QStringLiteral(", so it was left as it is: ")
                                    : many.arg(titles.size()) + QStringLiteral(", so they were left as they are: "))
                + namedTracks(titles) + QLatin1Char('.') + hint;
    };
    say(rekordbox, QStringLiteral("The cues of 1 track could not be read"),
        QStringLiteral("The cues of %1 tracks could not be read"),
        QStringLiteral(" If you have a metadata backup, Restore Metadata can bring them back."));
    say(engine, QStringLiteral("The Engine cues of 1 track could not be read"),
        QStringLiteral("The Engine cues of %1 tracks could not be read"), {});
    say(missing, QStringLiteral("The analysis file for the cues of 1 track is missing"),
        QStringLiteral("The analysis files for the cues of %1 tracks are missing"),
        QStringLiteral(" Exporting from rekordbox again brings it back."));
    return said.join(QLatin1Char(' '));
}

}  // namespace seabass::gui
