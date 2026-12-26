// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/rekordbox/empty_export_pdb.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <stdexcept>
#include <vector>

#include "infrastructure/rekordbox/pdb_row_encoding.hpp"

namespace seabass::infrastructure::rekordbox
{

namespace
{

constexpr std::size_t PageSize = 4096;
constexpr std::size_t PageHeader = 40;
constexpr std::uint32_t TableCount = 20;
// Page 0 is the file's header; each table then has an index page and the
// page after it, for its first rows.
constexpr std::uint32_t PageCount = 1 + 2 * TableCount;

constexpr std::uint32_t ColorTable = 6;
constexpr std::uint32_t MenuNameTable = 16;
constexpr std::uint32_t CategoryTable = 17;
constexpr std::uint32_t SortTable = 18;
constexpr std::uint32_t ExportTable = 19;

void put16(std::string &b, std::size_t at, std::uint32_t v)
{
    b[at] = static_cast<char>(v & 0xFF);
    b[at + 1] = static_cast<char>((v >> 8) & 0xFF);
}

void put32(std::string &b, std::size_t at, std::uint32_t v)
{
    put16(b, at, v & 0xFFFF);
    put16(b, at + 2, v >> 16);
}

std::string words(std::initializer_list<std::uint32_t> values)
{
    std::string row(values.size() * 2, '\0');
    std::size_t at = 0;
    for (const std::uint32_t v : values) {
        put16(row, at, v);
        at += 2;
    }
    return row;
}

std::vector<std::string> colorRows()
{
    std::vector<std::string> rows;
    std::uint32_t id = 0;
    for (const char *name : {"Pink", "Red", "Orange", "Yellow", "Green", "Aqua", "Blue", "Purple"}) {
        ++id;
        rows.push_back(words({0, 0, id | (id << 8), 0}) + encodeDeviceSqlString(name));
    }
    return rows;
}

struct MenuName
{
    std::uint32_t kind;
    const char *name;
};

// In the order of their ids, 1 and up.
constexpr std::array<MenuName, 27> MenuNames{{
    {0x80, "GENRE"},     {0x81, "ARTIST"},        {0x82, "ALBUM"},      {0x83, "TRACK"},
    {0x85, "BPM"},       {0x86, "RATING"},        {0x87, "YEAR"},       {0x88, "REMIXER"},
    {0x89, "LABEL"},     {0x8A, "ORIGINAL ARTIST"}, {0x8B, "KEY"},      {0x8D, "CUE"},
    {0x8E, "COLOR"},     {0x92, "TIME"},          {0x93, "BITRATE"},    {0x94, "FILE NAME"},
    {0x84, "PLAYLIST"},  {0x98, "HOT CUE BANK"},  {0x95, "HISTORY"},    {0x91, "SEARCH"},
    {0x96, "COMMENTS"},  {0x8C, "DATE ADDED"},    {0x97, "DJ PLAY COUNT"}, {0x90, "FOLDER"},
    {0xA1, "DEFAULT"},   {0xA2, "ALPHABET"},      {0xAA, "MATCHING"},
}};

std::vector<std::string> menuNameRows()
{
    std::vector<std::string> rows;
    std::uint32_t id = 0;
    for (const MenuName &menu : MenuNames) {
        ++id;
        // Between U+FFFA and U+FFFB: a word the player shows in its own
        // language.
        rows.push_back(words({id, menu.kind})
                       + encodeDeviceSqlString("\xEF\xBF\xBA" + std::string(menu.name) + "\xEF\xBF\xBB"));
    }
    return rows;
}

// The menu a player opens with, as rekordbox sets it when nobody changed
// it: the category, its name's id, flags, and its place (0: not shown).
std::vector<std::string> categoryRows()
{
    return {words({1, 1, 0x163, 0}),   words({5, 6, 0x105, 0}),    words({6, 7, 0x163, 0}),
            words({7, 8, 0x163, 0}),   words({8, 9, 0x163, 0}),    words({9, 10, 0x163, 0}),
            words({10, 11, 0x163, 0}), words({13, 15, 0x163, 0}),  words({14, 19, 0x104, 0}),
            words({15, 20, 0x106, 0}), words({16, 21, 0x163, 0}),  words({18, 23, 0x163, 0}),
            words({2, 2, 0x02, 1}),    words({3, 3, 0x03, 2}),     words({4, 4, 0x01, 3}),
            words({11, 12, 0x63, 4}),  words({17, 5, 0x63, 5}),    words({19, 22, 0x63, 6}),
            words({20, 18, 0x63, 7}),  words({27, 26, 0x263, 8}),  words({24, 17, 0x63, 9}),
            words({22, 27, 0x563, 10})};
}

// The same for the ways to sort a list: the name's id, the way, whether it
// is hidden, and its place in the high byte.
std::vector<std::string> sortRows()
{
    return {words({1, 6, 1, 0}),       words({21, 7, 1, 0}),      words({14, 8, 1, 0}),     words({8, 9, 1, 0}),
            words({9, 10, 1, 0}),      words({10, 11, 1, 0}),     words({15, 13, 1, 0}),    words({13, 15, 1, 0}),
            words({23, 16, 1, 0}),     words({22, 17, 1, 0}),     words({25, 0, 0x100, 0}), words({26, 1, 0x200, 0}),
            words({2, 2, 0x300, 0}),   words({3, 3, 0x400, 0}),   words({5, 4, 0x500, 0}),  words({6, 5, 0x600, 0}),
            words({11, 12, 0x700, 0})};
}

// One row per export: how many tracks it held (here none), its date, the
// database's version and the stick's name, which rekordbox leaves empty.
std::vector<std::string> exportRows(const std::string &day)
{
    std::string row = words({0x280, 0, 0, 0, 0, 0}) + encodeDeviceSqlString(day) + "\x19\x1E"
                      + encodeDeviceSqlString("1000") + encodeDeviceSqlString("");
    row.resize(PageHeader, '\0');
    return {row};
}

std::string indexPage(std::uint32_t page, std::uint32_t table, bool hasRows)
{
    std::string b(PageSize, '\0');
    put32(b, 4, page);
    put32(b, 8, table);
    put32(b, 12, page + 1);
    put32(b, 16, 1);
    b[27] = '\x64';
    put32(b, 32, 0x1FFF1FFF);
    put32(b, 36, 0x3EC);
    put32(b, 40, page);
    put32(b, 44, hasRows ? page + 1 : 0x03FFFFFF);
    put32(b, 48, 0x03FFFFFF);
    put32(b, 56, 0x1FFF0000);
    // The index's places, none taken; the last 20 bytes are not among them.
    for (std::size_t at = 60; at + 20 < PageSize; at += 4) {
        put32(b, at, 0x1FFFFFF8);
    }
    return b;
}

std::string dataPage(std::uint32_t page, std::uint32_t table, std::uint32_t nextPage, std::uint32_t sequence,
                     const std::vector<std::string> &rows)
{
    std::string b(PageSize, '\0');
    put32(b, 4, page);
    put32(b, 8, table);
    put32(b, 12, nextPage);
    put32(b, 16, sequence);
    std::size_t used = 0;
    for (std::size_t r = 0; r < rows.size(); ++r) {
        b.replace(PageHeader + used, rows[r].size(), rows[r]);
        const std::size_t group = PageSize - (r / 16) * 0x24;
        const auto bit = 1U << (r % 16);
        const auto offset = static_cast<std::uint32_t>(used);
        put16(b, group - 6 - 2 * (r % 16), offset);
        const std::uint32_t present = static_cast<unsigned char>(b[group - 4])
                                      | (static_cast<std::uint32_t>(static_cast<unsigned char>(b[group - 3])) << 8);
        put16(b, group - 4, present | bit);
        put16(b, group - 2, present | bit);
        // A row starts on a multiple of four.
        used += (rows[r].size() + 3) / 4 * 4;
    }
    const auto count = static_cast<std::uint32_t>(rows.size());
    const std::size_t directory = 2 * rows.size() + 4 * ((rows.size() + 15) / 16);
    const std::uint32_t counts = count | (count << 13);
    b[24] = static_cast<char>(counts & 0xFF);
    b[25] = static_cast<char>((counts >> 8) & 0xFF);
    b[26] = static_cast<char>((counts >> 16) & 0xFF);
    b[27] = '\x24';
    put16(b, 28, static_cast<std::uint32_t>(PageSize - PageHeader - used - directory));
    put16(b, 30, static_cast<std::uint32_t>(used));
    put16(b, 32, count);
    return b;
}

bool isDay(const std::string &day)
{
    if (day.size() != 10 || day[4] != '-' || day[7] != '-') {
        return false;
    }
    for (const std::size_t at : {0, 1, 2, 3, 5, 6, 8, 9}) {
        if (day[at] < '0' || day[at] > '9') {
            return false;
        }
    }
    return true;
}

}  // namespace

std::string emptyExportPdb(const std::string &day)
{
    if (!isDay(day)) {
        throw std::invalid_argument("an export's date is a day as YYYY-MM-DD, not \"" + day + "\"");
    }

    struct Filled
    {
        std::uint32_t table;
        std::vector<std::string> rows;
    };
    // In the order rekordbox fills them.
    const std::vector<Filled> filled = {{ColorTable, colorRows()},
                                        {MenuNameTable, menuNameRows()},
                                        {CategoryTable, categoryRows()},
                                        {SortTable, sortRows()},
                                        {ExportTable, exportRows(day)}};

    std::string file(PageSize * PageCount, '\0');
    put32(file, 4, PageSize);
    put32(file, 8, TableCount);
    put32(file, 16, 5);

    // A table whose first page is taken has its next one after the pages
    // every table starts with; it is written once there is something in it.
    std::uint32_t nextUnused = PageCount;
    std::uint32_t sequence = 2;
    std::array<std::uint32_t, TableCount> candidate{};
    // The history table, the last one, has the first of those pages.
    candidate[ExportTable] = nextUnused++;
    for (const Filled &f : filled) {
        if (f.table != ExportTable) {
            candidate[f.table] = nextUnused++;
        }
        const std::uint32_t page = 2 * f.table + 2;
        file.replace(page * PageSize, PageSize, dataPage(page, f.table, candidate[f.table], sequence++, f.rows));
    }
    for (std::uint32_t t = 0; t < TableCount; ++t) {
        const std::uint32_t index = 2 * t + 1;
        const bool hasRows = candidate[t] != 0;
        file.replace(index * PageSize, PageSize, indexPage(index, t, hasRows));
        const std::size_t entry = 28 + 16 * t;
        put32(file, entry, t);
        put32(file, entry + 4, hasRows ? candidate[t] : index + 1);
        put32(file, entry + 8, index);
        put32(file, entry + 12, hasRows ? index + 1 : index);
    }
    put32(file, 12, nextUnused);
    put32(file, 20, sequence);
    return file;
}

}  // namespace seabass::infrastructure::rekordbox
