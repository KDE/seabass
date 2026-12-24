// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <QString>
#include <QStringList>

#include <algorithm>
#include <string>
#include <vector>

#include "domain/metadata_backup_plan.hpp"
#include "domain/track.hpp"
#include "domain/unread_cues.hpp"

namespace seabass::gui
{

// The first few titles, and how many more there are.
inline QString namedTracks(const QStringList &titles)
{
    constexpr int Named = 3;
    const QString names = titles.mid(0, Named).join(QStringLiteral(", "));
    return titles.size() > Named ? names + QStringLiteral(" and %1 more").arg(titles.size() - Named) : names;
}

// What Metadata Backup says of the tracks with cues that could not be read.
inline QString unreadCuesText(const domain::MetadataBackupPlan &plan)
{
    // Those only unread for want of a sample rate have a sentence of their own.
    const auto atAGuess = [&plan](const std::string &format, const std::string &sourceId) {
        return std::any_of(plan.cuesAtAGuess.begin(), plan.cuesAtAGuess.end(),
                           [&](const domain::Track &row) { return row.format == format && row.sourceId == sourceId; });
    };
    const auto saidBelow = [&atAGuess](const domain::Track &track) {
        if (track.catalogRows.empty()) {
            return atAGuess(track.format, track.sourceId);
        }
        return std::none_of(track.catalogRows.begin(), track.catalogRows.end(), [&](const domain::CatalogRowRef &row) {
            return row.cuesDamaged && !atAGuess(row.format, row.sourceId);
        });
    };
    QStringList said;
    const auto titlesOf = [](const std::vector<domain::Track> &tracks, const auto &leaveOut) {
        QStringList titles;
        for (const domain::Track &track : tracks) {
            if (leaveOut(track)) {
                continue;
            }
            titles << QString::fromStdString(track.title.empty() ? track.filename : track.title);
        }
        titles.removeDuplicates();
        return titles;
    };
    const auto say = [&](const std::vector<domain::Track> &tracks, const QString &one, const QString &many) {
        const QStringList titles = titlesOf(tracks, saidBelow);
        if (!titles.isEmpty()) {
            said << (titles.size() == 1 ? one : many.arg(titles.size())) + namedTracks(titles) + QLatin1Char('.');
        }
    };
    say(plan.cuesKept,
        QStringLiteral("Some cues of 1 track could not be read, so the backup keeps the cues it has for it: "),
        QStringLiteral("Some cues of %1 tracks could not be read, so the backup keeps the cues it has for them: "));
    say(plan.cuesNotStored,
        QStringLiteral("Some cues of 1 track could not be read, so its cues are not in the backup yet: "),
        QStringLiteral("Some cues of %1 tracks could not be read, so their cues are not in the backup yet: "));
    const QStringList guessed = titlesOf(plan.cuesAtAGuess, [](const domain::Track &) { return false; });
    // Only where the backup has some of theirs.
    const bool someKept = std::any_of(plan.cuesKept.begin(), plan.cuesKept.end(), [&](const domain::Track &track) {
        return track.catalogRows.empty() ? atAGuess(track.format, track.sourceId)
                                         : std::any_of(track.catalogRows.begin(), track.catalogRows.end(), [&](const domain::CatalogRowRef &row) {
                                               return atAGuess(row.format, row.sourceId);
                                           });
    });
    if (guessed.size() == 1) {
        said << QStringLiteral("Seabass could not tell the sample rate of 1 track, so its Engine cue points are not "
                               "backed up this time: ")
                + guessed.first()
                + (someKept ? QStringLiteral(". The backup keeps the cue points it already has for it.") : QStringLiteral("."))
                + QStringLiteral(" Check that the track's file is on the stick and plays, then back up again. If this "
                                 "note comes back, have your player or Engine DJ analyse the track first.");
    } else if (!guessed.isEmpty()) {
        said << QStringLiteral("Seabass could not tell the sample rate of %1 tracks, so their Engine cue points are "
                               "not backed up this time: ")
                    .arg(guessed.size())
                + namedTracks(guessed)
                + (someKept ? QStringLiteral(". The backup keeps the cue points it already has for them.") : QStringLiteral("."))
                + QStringLiteral(" Check that their files are on the stick and play, then back up again. If this note "
                                 "comes back, have your player or Engine DJ analyse the tracks first.");
    }
    return said.join(QLatin1Char(' '));
}

// What to do next when cues could not be read, in one place so the pages
// and the left-alone reasons say the same (#288): Restore Metadata where a
// backup can bring them back, an export from rekordbox again where the
// analysis file is missing.
inline QString restoreMetadataBringsCuesBack()
{
    return QStringLiteral("If you have a metadata backup, Restore Metadata can bring them back.");
}

inline QString exportFromRekordboxAgainBringsThemBack(bool many = false)
{
    return many ? QStringLiteral("Exporting from rekordbox again brings them back.")
                : QStringLiteral("Exporting from rekordbox again brings it back.");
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
        (domain::rekordboxCuesUnread(track) ? rekordbox : engine) << title;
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
        QStringLiteral(" ") + restoreMetadataBringsCuesBack()
            + QStringLiteral(" Library Health can repair the analysis files."));
    say(engine, QStringLiteral("The Engine cues of 1 track could not be read"),
        QStringLiteral("The Engine cues of %1 tracks could not be read"), {});
    missing.removeDuplicates();
    say(missing, QStringLiteral("The analysis file for the cues of 1 track is missing"),
        QStringLiteral("The analysis files for the cues of %1 tracks are missing"),
        QStringLiteral(" ") + exportFromRekordboxAgainBringsThemBack(missing.size() > 1));
    return said.join(QLatin1Char(' '));
}

}  // namespace seabass::gui
