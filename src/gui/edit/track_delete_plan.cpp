// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/edit/track_delete_plan.hpp"

#include <algorithm>
#include <optional>
#include <vector>

#include "application/path_key.hpp"
#include "application/ports/cancellation_token.hpp"
#include "gui/edit/stick_trouble_notes.hpp"
#include "gui/edit/stick_write_costs.hpp"
#include "gui/stick_catalogs.hpp"

namespace seabass::gui
{

TrackDeletePlan planTrackDelete(const QString &rekordboxPath, const QString &enginePath, const QString &filePath,
                                const QString &mountPoint, const QString &stickLabel)
{
    TrackDeletePlan plan;
    plan.entry.filePath = filePath.toStdString();
    plan.readErrors = readErrorsNoted(stickWriteKeyFor(mountPoint.toStdString(), stickLabel.toStdString()));

    const std::string libraryPath = (rekordboxPath.isEmpty() ? enginePath : rekordboxPath).toStdString();
    const StickCatalogRead stick = readAllStickCatalogTracks(libraryPath, application::CancellationToken::none());
    for (const std::string &failed : stick.failed) {
        plan.unreadable << QString::fromStdString(failed);
    }
    const std::string key = application::normalizedPathKey(plan.entry.filePath);
    const auto take = [&](const char *format, const std::optional<std::vector<domain::Track>> &tracks) {
        if (!tracks) {
            return;
        }
        bool has = false;
        for (const domain::Track &row : *tracks) {
            if (row.filePath.empty() || application::normalizedPathKey(row.filePath) != key) {
                continue;
            }
            has = true;
            if (plan.entry.title.empty()) {
                plan.entry.title = row.title;
                plan.entry.artist = row.artist;
            }
            plan.bytes = std::max(plan.bytes, row.fileSizeBytes);
            plan.streaming = plan.streaming || !row.streamingSource.empty();
            for (const auto &membership : row.playlists) {
                plan.playlists.insert(membership.name);
            }
            plan.entry.rows.push_back(row);
        }
        if (has) {
            plan.having << QString::fromLatin1(format);
            return;
        }
        domain::Track row;
        row.format = format;
        row.filePath = plan.entry.filePath;
        plan.entry.rows.push_back(std::move(row));
        plan.entry.standIns.push_back(format);
    };
    take("rekordbox", stick.catalogs.rekordbox);
    take("onelibrary", stick.catalogs.oneLibrary);
    take("engine", stick.catalogs.engine);
    return plan;
}

QString trackDeleteRefusal(const TrackDeletePlan &plan, const QString &title)
{
    if (!plan.unreadable.isEmpty()) {
        QStringList names;
        for (const QString &library : plan.unreadable) {
            names << (library == QLatin1String("onelibrary") ? QStringLiteral("OneLibrary")
                      : library == QLatin1String("engine")   ? QStringLiteral("Engine DJ")
                                                             : QStringLiteral("DeviceLibrary"));
        }
        return QStringLiteral("\"%1\" is not deleted: %2 on this stick could not be read, and a track goes from every "
                              "library or from none. Check the stick in Library Health, then try again.")
            .arg(title, names.join(QStringLiteral(" and ")));
    }
    if (plan.readErrors) {
        return QStringLiteral("\"%1\" is not deleted: reading this stick failed in the last months, so what it holds may "
                              "not be read right. Make a stick backup, restore it to another stick, and delete the "
                              "track there.")
            .arg(title);
    }
    if (plan.having.isEmpty()) {
        return QStringLiteral("\"%1\" is not deleted: no library on the stick lists it. If it is waiting to be imported, "
                              "Save first, then delete it.")
            .arg(title);
    }
    if (plan.streaming) {
        return QStringLiteral("\"%1\" is not deleted: it is a streaming track, with no file on this stick. Take it out of "
                              "its playlists instead.")
            .arg(title);
    }
    return {};
}

}  // namespace seabass::gui
