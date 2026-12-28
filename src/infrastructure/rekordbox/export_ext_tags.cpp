// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/rekordbox/export_ext_tags.hpp"

#include <cstddef>
#include <exception>
#include <filesystem>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <utility>
#include <vector>

#include "infrastructure/paths/presence.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/generated/rekordbox_pdb.h"
#include "infrastructure/rekordbox/pdb_lookup.hpp"
#include "infrastructure/whole_file.hpp"

namespace seabass::infrastructure::rekordbox
{

using Pdb = rekordbox_pdb_t;

namespace
{

// Sizes of the fixed parts, specs/rekordbox_pdb.ksy.
constexpr std::uint32_t SmallestPageSize = 76;  // the page's header and one group of its row index
constexpr std::int64_t TagRowSize = 31;
constexpr std::int64_t TagRowFarSize = 32;
constexpr std::int64_t TagTrackRowSize = 16;

// A row lost here could be anybody's, so the whole file is unread.
constexpr const char *LinkLost = "a row saying which track has which tag does not read";

// Every present row of one table, with where the page's rows end; `lost` for
// each row that does not read. Not forEachDataPage(): that one asks nothing of
// the pages it is led to, and a page of another table would read as one
// without rows here, as "no tags".
template<typename Visitor, typename Lost>
void forEachPresentRow(Pdb &pdb, Pdb::page_type_ext_t type, const char *what, Visitor visit, Lost lost)
{
    const std::string table = std::string("the table of ") + what;
    Pdb::table_t *found = nullptr;
    for (const auto &candidate : *pdb.tables()) {
        if (candidate->type_ext() == type) {
            found = candidate.get();
            break;
        }
    }
    if (!found) {
        throw std::runtime_error(table + " is not in the file");
    }
    const std::uint32_t last = found->last_page()->index();
    std::set<std::uint32_t> passed;
    for (Pdb::page_ref_t *ref = found->first_page();;) {
        const std::string at = "page " + std::to_string(ref->index()) + " of " + table;
        if (!passed.insert(ref->index()).second) {
            throw std::runtime_error(at + " comes twice, and its last page, " + std::to_string(last) + ", never does");
        }
        Pdb::page_t *page = nullptr;
        try {
            page = ref->body();
        } catch (const std::exception &) {
            throw std::runtime_error(at + " does not read");
        }
        // The page says its own number: a number past the end of the file can
        // come round to another page.
        if (page->page_index() != ref->index() || page->type_ext() != type) {
            throw std::runtime_error(at + " is a page of something else");
        }
        if (page->is_data_page()) {
            if (!pageRowsEnd(*page)) {
                throw std::runtime_error(at + " says it has more rows than fit on it");
            }
            forEachRowOnPage(
                *page,
                [&](Pdb::row_ref_t &row, std::int64_t rowsEnd) {
                    // The index has sixteen places in every group; the ones
                    // past the page's count are no rows.
                    const unsigned place = row._parent()->group_index() * 16u + row.row_index();
                    if (place < page->num_row_offsets() && row.present()) {
                        visit(row, rowsEnd);
                    }
                },
                [&](const std::exception &) { lost(); });
        } else if (passed.size() > 1) {
            // Only a table's first page holds no rows, in every export seen.
            throw std::runtime_error(at + " holds no rows");
        }
        if (ref->index() == last) {
            return;
        }
        ref = page->next_page();
    }
}

// Nothing for a row that does not read. One that throws is lost as well:
// forEachPresentRow() reads the rest of its page anew.
std::optional<domain::MyTagCatalog::Row> tagOf(Pdb::row_ref_t &row, std::int64_t rowsEnd)
{
    if (row.row_base() + TagRowSize > rowsEnd) {
        return std::nullopt;
    }
    auto *tag = dynamic_cast<Pdb::tag_row_t *>(row.body_ext());
    if (!tag) {
        return std::nullopt;
    }
    const bool longOffset = (tag->subtype() & 4) != 0;
    if (longOffset && row.row_base() + TagRowFarSize > rowsEnd) {
        return std::nullopt;
    }
    const std::int64_t nameAt = longOffset ? tag->ofs_name_far() : tag->ofs_name_near();
    if (nameAt < (longOffset ? TagRowFarSize : TagRowSize)
        || !sqlTextEndsBefore(*row._io(), row.row_base() + nameAt, rowsEnd)) {
        return std::nullopt;
    }
    domain::MyTagCatalog::Row read;
    read.id = tag->id();
    read.isCategory = tag->raw_is_category() != 0;
    read.categoryId = tag->category();
    read.position = tag->category_pos();
    // A category is in none, a tag is in one.
    if (read.id == 0 || read.isCategory != (read.categoryId == 0)) {
        return std::nullopt;
    }
    read.name = sqlText(tag->name());
    return read;
}

domain::MyTagCatalog::Link linkOf(Pdb::row_ref_t &row, std::int64_t rowsEnd, const std::function<bool(std::uint32_t)> &isTrack)
{
    Pdb::tag_track_row_t *link = nullptr;
    if (row.row_base() + TagTrackRowSize <= rowsEnd) {
        try {
            link = dynamic_cast<Pdb::tag_track_row_t *>(row.body_ext());
        } catch (const std::exception &) {
            link = nullptr;
        }
    }
    // Every row seen starts with 0 and ends with 3. One that does not, and
    // names no track either, is damage: a left-over row of a track that is
    // gone looks like the others.
    if (!link || ((link->_unnamed0() != 0 || link->_unnamed3() != 3) && !isTrack(link->track_id()))) {
        throw std::runtime_error(LinkLost);
    }
    return {link->track_id(), link->tag_id()};
}

}  // namespace

domain::MyTagCatalog readExportExtTags(const std::string &pioneerRoot, const std::function<bool(std::uint32_t)> &isTrack)
{
    const std::filesystem::path path = pathFromUtf8(pioneerRoot) / "rekordbox" / "exportExt.pdb";
    if (lookAt(path).notThere()) {
        return {};
    }
    try {
        std::string why;
        const std::optional<std::string> bytes = readWholeFile(path, &why);
        if (!bytes) {
            throw std::runtime_error(why);
        }
        std::istringstream stream(*bytes, std::ios::binary);
        kaitai::kstream ks(&stream);
        Pdb pdb(/*is_ext=*/true, &ks);
        // Before a page of that size is asked for.
        if (pdb.len_page() < SmallestPageSize || pdb.len_page() > bytes->size()) {
            throw std::runtime_error("it is not a file of My Tags");
        }

        std::vector<domain::MyTagCatalog::Row> rows;
        std::size_t rowsLost = 0;
        forEachPresentRow(
            pdb, Pdb::PAGE_TYPE_EXT_TAGS, "tags",
            [&](Pdb::row_ref_t &row, std::int64_t rowsEnd) {
                if (auto tag = tagOf(row, rowsEnd)) {
                    rows.push_back(std::move(*tag));
                } else {
                    ++rowsLost;
                }
            },
            [&] { ++rowsLost; });
        std::vector<domain::MyTagCatalog::Link> links;
        forEachPresentRow(
            pdb, Pdb::PAGE_TYPE_EXT_TAG_TRACKS, "tagged tracks",
            [&](Pdb::row_ref_t &row, std::int64_t rowsEnd) { links.push_back(linkOf(row, rowsEnd, isTrack)); },
            [] { throw std::runtime_error(LinkLost); });
        return domain::MyTagCatalog(rows, rowsLost, links, isTrack);
    } catch (const std::exception &e) {
        return domain::MyTagCatalog::unreadable(e.what());
    }
}

}  // namespace seabass::infrastructure::rekordbox
