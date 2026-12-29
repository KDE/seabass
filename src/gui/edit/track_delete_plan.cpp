// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "gui/edit/track_delete_plan.hpp"

#include <algorithm>
#include <map>
#include <optional>
#include <set>
#include <utility>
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
    return std::move(planTrackDeletes(rekordboxPath, enginePath, {filePath}).front());
}

std::vector<TrackDeletePlan> planTrackDeletes(const QString &rekordboxPath, const QString &enginePath,
                                              const QStringList &filePaths)
{
    const std::string libraryPath = (rekordboxPath.isEmpty() ? enginePath : rekordboxPath).toStdString();
    const StickCatalogRead stick = readAllStickCatalogTracks(libraryPath, application::CancellationToken::none());
    QStringList unreadable;
    for (const std::string &failed : stick.failed) {
        unreadable << QString::fromStdString(failed);
    }
    using Rows = std::vector<const domain::Track *>;
    struct Library
    {
        const char *format;
        const std::optional<std::vector<domain::Track>> &tracks;
        std::map<std::string, Rows> rows;  // those of each key asked about
    };
    Library libraries[] = {{"rekordbox", stick.catalogs.rekordbox, {}},
                           {"onelibrary", stick.catalogs.oneLibrary, {}},
                           {"engine", stick.catalogs.engine, {}}};
    std::vector<std::string> keys;
    keys.reserve(filePaths.size());
    for (const QString &filePath : filePaths) {
        keys.push_back(application::normalizedPathKey(filePath.toStdString()));
    }
    const std::set<std::string> asked(keys.begin(), keys.end());
    for (Library &library : libraries) {
        if (!library.tracks) {
            continue;
        }
        for (const domain::Track &row : *library.tracks) {
            if (row.filePath.empty()) {
                continue;
            }
            if (std::string key = application::normalizedPathKey(row.filePath); asked.count(key) > 0) {
                library.rows[std::move(key)].push_back(&row);
            }
        }
    }
    infrastructure::NameListings namesListed;
    infrastructure::paths::FolderNames folders;
    std::vector<TrackDeletePlan> plans;
    plans.reserve(keys.size());
    for (std::size_t i = 0; i < keys.size(); ++i) {
        TrackDeletePlan &plan = plans.emplace_back();
        plan.entry.filePath = filePaths[static_cast<qsizetype>(i)].toStdString();
        plan.unreadable = unreadable;
        plan.enginePlaylistsUnread = stick.enginePlaylistsUnread;
        std::vector<std::vector<std::string>> spellings;  // of each library
        for (const Library &library : libraries) {
            if (!library.tracks) {
                continue;
            }
            std::vector<std::string> &own = spellings.emplace_back();
            if (const auto rows = library.rows.find(keys[i]); rows != library.rows.end()) {
                for (const domain::Track *row : rows->second) {
                    own.push_back(row->filePath);
                }
            }
        }
        const auto others = application::spellingsOfOtherFiles(plan.entry.filePath, spellings, {}, &plan.twoFiles,
                                                               &plan.cannotOpen, &namesListed, &folders);
        plan.fileUnsure = !others;
        plan.entry.otherFiles = others.value_or(std::vector<std::string>());
        for (const Library &library : libraries) {
            if (!library.tracks) {
                continue;
            }
            const auto rows = library.rows.find(keys[i]);
            bool has = false;
            for (const domain::Track *track : rows == library.rows.end() ? Rows() : rows->second) {
                const domain::Track &row = *track;
                if (std::find(plan.entry.otherFiles.begin(), plan.entry.otherFiles.end(), row.filePath)
                    != plan.entry.otherFiles.end()) {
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
    }
    return plans;
}

QString trackDeleteReason(const TrackDeletePlan &plan)
{
    if (!plan.unreadable.isEmpty()) {
        return QStringLiteral("a library on the stick could not be read");
    }
    if (plan.having.isEmpty()) {
        return QStringLiteral("no library on the stick lists it");
    }
    if (plan.streaming) {
        return QStringLiteral("a streaming track, with no file on this stick");
    }
    if (plan.fileUnsure && plan.cannotOpen) {
        return QStringLiteral("this computer cannot open its file");
    }
    if (plan.fileUnsure) {
        return QStringLiteral("the stick may have another file of almost the same name");
    }
    return {};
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
