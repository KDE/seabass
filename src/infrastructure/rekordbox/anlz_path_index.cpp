// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/rekordbox/anlz_path_index.hpp"
#include "application/path_key.hpp"
#include "infrastructure/paths/utf8_path.hpp"

#include <filesystem>
#include <fstream>
#include <stdexcept>

#include "infrastructure/rekordbox/generated/rekordbox_pdb.h"
#include "infrastructure/rekordbox/pdb_lookup.hpp"
#include "infrastructure/work_counters.hpp"

namespace seabass::infrastructure::rekordbox
{

using Pdb = rekordbox_pdb_t;

AnlzPathIndex::AnlzPathIndex(const std::string &pioneerRoot)
{
    const std::filesystem::path pdbPath = pathFromUtf8(pioneerRoot) / "rekordbox" / "export.pdb";
    std::ifstream ifs(pdbPath, std::ifstream::binary);
    if (!ifs.is_open()) {
        throw std::runtime_error("could not open " + pathToUtf8(pdbPath));
    }

    WorkCounters::instance().noteTrackDatabaseParse();
    kaitai::kstream ks(&ifs);
    Pdb pdb(false, &ks);

    for (const auto &table : *pdb.tables()) {
        if (table->type() != Pdb::PAGE_TYPE_TRACKS) {
            continue;
        }
        const auto indexPage = [&](Pdb::page_t *page) {
            for (const auto &group : *page->row_groups()) {
                for (const auto &row : *group->rows()) {
                    if (!row->present()) {
                        continue;
                    }
                    auto *rowTrack = dynamic_cast<Pdb::track_row_t *>(row->body());
                    if (!rowTrack) {
                        continue;
                    }
                    std::string analyzePath = sqlText(rowTrack->analyze_path());
                    if (!analyzePath.empty()) {
                        m_paths.insert(analyzePath);
                        m_keys.insert(application::normalizedPathKey(analyzePath));
                        m_pathById.emplace(rowTrack->id(), std::move(analyzePath));
                    }
                }
            }
        };
        // A track on a page that is not the table's own has no path here,
        // as the list does not have the track (#568).
        forEachDataPage(*table, indexPage, [](std::uint32_t) {});
    }
}

bool AnlzPathIndex::names(const std::string &analyzePath) const
{
    return m_keys.count(application::normalizedPathKey(analyzePath)) > 0;
}

std::optional<std::string> AnlzPathIndex::pathFor(uint32_t trackId) const
{
    auto it = m_pathById.find(trackId);
    if (it == m_pathById.end()) {
        return std::nullopt;
    }
    return it->second;
}

}  // namespace seabass::infrastructure::rekordbox
