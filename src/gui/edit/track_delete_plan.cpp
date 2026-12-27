// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/edit/track_delete_plan.hpp"

#include <algorithm>
#include <optional>
#include <vector>

#include "application/path_key.hpp"
#include "application/ports/cancellation_token.hpp"
#include "application/use_cases/tracks_to_delete.hpp"
#include "gui/stick_catalogs.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/twin_names.hpp"

namespace seabass::gui
{

TrackDeletePlan planTrackDelete(const QString &rekordboxPath, const QString &enginePath, const QString &filePath)
{
    TrackDeletePlan plan;
    plan.entry.filePath = filePath.toStdString();

    const std::string libraryPath = (rekordboxPath.isEmpty() ? enginePath : rekordboxPath).toStdString();
    const StickCatalogRead stick = readAllStickCatalogTracks(libraryPath, application::CancellationToken::none());
    for (const std::string &failed : stick.failed) {
        plan.unreadable << QString::fromStdString(failed);
    }
    const std::string key = application::normalizedPathKey(plan.entry.filePath);
    struct Library
    {
        const char *format;
        const std::optional<std::vector<domain::Track>> &tracks;
        std::vector<const domain::Track *> rows;  // those of the key
    };
    Library libraries[] = {{"rekordbox", stick.catalogs.rekordbox, {}},
                           {"onelibrary", stick.catalogs.oneLibrary, {}},
                           {"engine", stick.catalogs.engine, {}}};
    std::vector<std::vector<std::string>> spellings;  // of each library
    for (Library &library : libraries) {
        if (!library.tracks) {
            continue;
        }
        std::vector<std::string> &own = spellings.emplace_back();
        for (const domain::Track &row : *library.tracks) {
            if (!row.filePath.empty() && application::normalizedPathKey(row.filePath) == key) {
                library.rows.push_back(&row);
                own.push_back(row.filePath);
            }
        }
    }
    const auto others = application::spellingsOfOtherFiles(plan.entry.filePath, spellings, {}, &plan.twoFiles,
                                                           &plan.cannotOpen);
    plan.fileUnsure = !others;
    plan.entry.otherFiles = others.value_or(std::vector<std::string>());
    for (const Library &library : libraries) {
        if (!library.tracks) {
            continue;
        }
        bool has = false;
        for (const domain::Track *track : library.rows) {
            const domain::Track &row = *track;
            if (std::find(plan.entry.otherFiles.begin(), plan.entry.otherFiles.end(), row.filePath) != plan.entry.otherFiles.end()) {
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
            plan.having << QString::fromLatin1(library.format);
            continue;
        }
        domain::Track row;
        row.format = library.format;
        row.filePath = plan.entry.filePath;
        plan.entry.rows.push_back(std::move(row));
        plan.entry.standIns.push_back(library.format);
    }
    return plan;
}

bool trackDeleteUnsure(const TrackDeletePlan &plan)
{
    return plan.unreadable.isEmpty() && !plan.having.isEmpty() && !plan.streaming && plan.fileUnsure;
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
    if (plan.fileUnsure && plan.cannotOpen) {
        return QStringLiteral("\"%1\" is not deleted: %2.")
            .arg(title, QString::fromStdString(
                            infrastructure::nameTroubleCode(infrastructure::NameTrouble::Unopenable).message()));
    }
    if (plan.fileUnsure && plan.twoFiles) {
        return QStringLiteral("\"%1\" is not deleted: two files on the stick have almost the same name, and Seabass "
                              "cannot tell which one it means.\n"
                              "1. Rename or remove one of them %2.\n"
                              "2. Check the stick again, settle what Library Health lists as missing, and Save.\n"
                              "3. Then delete the track.")
            .arg(title, QLatin1String(infrastructure::paths::RenameTwinWhere));
    }
    if (plan.fileUnsure) {
        return QStringLiteral("\"%1\" is not deleted: the stick may have more than one file of this name, with other "
                              "accents or capitals, and Seabass cannot tell which one each library means.\n"
                              "1. If a file is missing, copy it back to its folder, or settle it in Library Health "
                              "and Save.\n"
                              "2. Check the stick again, then delete the track.\n"
                              "You can also delete it in rekordbox or Engine DJ, where the library was made.")
            .arg(title);
    }
    return {};
}

}  // namespace seabass::gui
