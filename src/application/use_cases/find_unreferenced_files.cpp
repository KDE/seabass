// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "application/use_cases/find_unreferenced_files.hpp"

#include "application/path_key.hpp"
#include "domain/product_names.hpp"

#include <algorithm>
#include <filesystem>
#include <set>

namespace seabass::application
{

namespace
{

namespace fs = std::filesystem;

void collect(const std::optional<std::vector<domain::Track>> &catalog, std::set<std::string> &referenced)
{
    if (!catalog) {
        return;
    }
    for (const auto &track : *catalog) {
        if (!track.filePath.empty()) {
            referenced.insert(normalizedPathKey(track.filePath));
        }
    }
}

}  // namespace

std::vector<std::string> CatalogTracks::present() const
{
    std::vector<std::string> names;
    if (rekordbox) {
        names.push_back("rekordbox");
    }
    if (engine) {
        names.push_back("engine");
    }
    if (oneLibrary) {
        names.push_back("onelibrary");
    }
    return names;
}

std::vector<CatalogTracks::UnreadPath> CatalogTracks::unreadPaths() const
{
    std::vector<UnreadPath> unread;
    for (const auto &[name, catalog] : {std::pair{"rekordbox", &rekordbox}, std::pair{"engine", &engine},
                                        std::pair{"onelibrary", &oneLibrary}}) {
        if (!*catalog) {
            continue;
        }
        for (const domain::Track &track : **catalog) {
            if (track.pathUnread && track.streamingSource.empty()) {
                unread.push_back({name, &track});
            }
        }
    }
    return unread;
}

std::string unreadPathProblem(const std::vector<CatalogTracks::UnreadPath> &unread)
{
    const domain::Track &track = *unread.front().track;
    std::string name;
    if (!track.title.empty()) {
        name = "\"" + track.title + "\"" + (track.artist.empty() ? "" : " by " + track.artist);
    } else if (!track.filename.empty()) {
        name = "\"" + track.filename + "\"";
    } else {
        name = "track number " + track.sourceId;
    }
    if (unread.size() > 1) {
        name += " (the first of " + std::to_string(unread.size()) + " such tracks)";
    }
    const std::string &catalog = unread.front().catalog;
    const std::string_view library = catalog == "engine" ? domain::product_names::kEngineDj
        : catalog == "onelibrary"                        ? std::string_view("OneLibrary")
                                                         : domain::product_names::kRekordbox;
    return "the file path of " + name + " in the " + std::string(library) + " library on this stick could not be read";
}

std::string unreadPathRemedy(const std::vector<CatalogTracks::UnreadPath> &unread)
{
    // OneLibrary is written by rekordbox's export.
    const std::string_view program = unread.front().catalog == "engine" ? domain::product_names::kEngineDjDesktop
                                                                        : domain::product_names::kRekordbox;
    return "Remove that track and add it again in " + std::string(program);
}

UnreferencedFileScan findUnreferencedFiles(const std::vector<AudioFileOnDisk> &filesOnDisk,
                                             const CatalogTracks &catalogs)
{
    UnreferencedFileScan result;
    result.catalogsConsulted = catalogs.present();
    result.audioFilesSeen = filesOnDisk.size();

    if (result.catalogsConsulted.empty()) {
        // No catalog at all: every file would look unreferenced, which
        // would propose deleting the entire stick. Report "unusable" and
        // nothing else.
        return result;
    }
    result.usable = true;

    std::set<std::string> referenced;
    collect(catalogs.rekordbox, referenced);
    collect(catalogs.engine, referenced);
    collect(catalogs.oneLibrary, referenced);
    result.referencedPathsSeen = referenced.size();

    for (const auto &file : filesOnDisk) {
        if (file.filePath.empty()) {
            continue;
        }
        if (!referenced.contains(normalizedPathKey(file.filePath))) {
            result.unreferenced.push_back(file);
        }
    }
    return result;
}

}  // namespace seabass::application
