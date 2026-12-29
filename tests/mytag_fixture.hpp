// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

// My Tag cases no export of ours has, made on a scratch copy of one of
// tests/fixtures/mytags (never the committed fixture): rows added to
// exportExt.pdb, and bytes of it changed. Written from the layout measured on
// real exports, not with the reader's code, so the two check each other.
// exportLibrary.db is changed with execOnOneLibrary()
// (onelibrary_rows_fixture.hpp).

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <utility>

namespace seabass::testing
{

// A name as export.pdb's strings store it: one byte a character, or UTF-16.
inline std::string sqlShortString(const std::string &text)
{
    assert(text.size() < 126);
    return std::string(1, static_cast<char>((text.size() + 1) * 2 + 1)) + text;
}
inline std::string sqlUtf16String(const std::u16string &text)
{
    const std::size_t size = 4 + text.size() * 2;
    std::string out = {'\x90', static_cast<char>(size & 0xff), static_cast<char>(size >> 8), '\0'};
    for (const char16_t c : text) {
        out += static_cast<char>(c & 0xff);
        out += static_cast<char>(c >> 8);
    }
    return out;
}

class ExportExtFile
{
public:
    static constexpr std::uint32_t Tags = 3;
    static constexpr std::uint32_t TagTracks = 4;

    explicit ExportExtFile(std::filesystem::path path) : m_path(std::move(path))
    {
        std::ifstream in(m_path, std::ios::binary);
        bytes.assign(std::istreambuf_iterator<char>(in), {});
        assert(bytes.size() > 4096);
    }
    void save() const
    {
        std::ofstream out(m_path, std::ios::binary | std::ios::trunc);
        out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        out.close();
        assert(out);
    }

    std::uint32_t get(std::size_t at, int size = 4) const
    {
        std::uint32_t value = 0;
        for (int i = 0; i < size; ++i) {
            value |= static_cast<std::uint32_t>(static_cast<unsigned char>(bytes.at(at + i))) << (8 * i);
        }
        return value;
    }
    void put(std::size_t at, std::uint32_t value, int size = 4)
    {
        for (int i = 0; i < size; ++i) {
            bytes.at(at + i) = static_cast<char>(value >> (8 * i) & 0xff);
        }
    }

    std::uint32_t pageLength() const { return get(4); }
    // Where a table's four numbers are: type, empty candidate, first, last.
    std::size_t table(std::uint32_t type) const
    {
        for (std::uint32_t i = 0; i < get(8); ++i) {
            if (get(28 + 16 * i) == type) {
                return 28 + 16 * i;
            }
        }
        assert(false && "no such table");
        return 0;
    }
    std::size_t firstPage(std::uint32_t type) const { return std::size_t{get(table(type) + 8)} * pageLength(); }
    std::size_t lastPage(std::uint32_t type) const { return std::size_t{get(table(type) + 12)} * pageLength(); }
    static constexpr std::size_t NextPage = 12;  // of a page: the number of the next one

    // The place in the row index of a table's last page, and the row there,
    // whose number `idAt` bytes into it is `id`, among the present rows.
    struct Slot
    {
        std::size_t offsetAt;  // where the row's own offset is written
        std::size_t presentAt;
        int bit;
        std::size_t row;
    };
    Slot present(std::uint32_t type, std::size_t idAt, std::uint32_t id) const
    {
        const std::size_t page = lastPage(type);
        const std::uint32_t places = get(page + 24, 3) & 0x1fff;
        for (std::uint32_t i = 0; i < places; ++i) {
            const Slot slot = slotOf(page, i);
            if ((get(slot.presentAt, 2) >> slot.bit & 1) && get(slot.row + idAt) == id) {
                return slot;
            }
        }
        assert(false && "no such row");
        return {};
    }
    Slot tag(std::uint32_t id) const { return present(Tags, 20, id); }
    // The first tag of that track.
    Slot tagged(std::uint32_t trackId) const { return present(TagTracks, 4, trackId); }
    void clearPresent(const Slot &slot) { put(slot.presentAt, get(slot.presentAt, 2) & ~(1u << slot.bit), 2); }

    // `name`: one of the strings above. A category has categoryId 0.
    void addTag(std::uint32_t id, std::uint32_t categoryId, std::uint32_t position, const std::string &name)
    {
        std::string row(31, '\0');
        row[0] = '\x80';
        row[1] = '\x06';
        row[27] = categoryId == 0 ? '\1' : '\0';
        row[28] = '\3';
        row[29] = 31;
        row[30] = static_cast<char>(31 + name.size());
        row += name + '\3';
        const std::size_t at = add(Tags, row);
        put(at + 12, categoryId);
        put(at + 16, position);
        put(at + 20, id);
    }
    void tagTrack(std::uint32_t trackId, std::uint32_t tagId)
    {
        const std::size_t at = add(TagTracks, std::string(16, '\0'));
        put(at + 4, trackId);
        put(at + 8, tagId);
        put(at + 12, 3);
    }
    // A page of its own behind a table's last one, for the rows added next.
    void addPage(std::uint32_t type)
    {
        const std::size_t before = lastPage(type);
        const auto number = static_cast<std::uint32_t>(bytes.size() / pageLength());
        const std::size_t page = bytes.size();
        bytes.append(pageLength(), '\0');
        put(page + 4, number);
        put(page + 8, type);
        put(page + NextPage, number + 1);
        bytes[page + 27] = '\x24';
        put(page + 28, pageLength() - 40, 2);
        put(before + NextPage, number);
        put(table(type) + 12, number);
    }

    std::string bytes;

private:
    Slot slotOf(std::size_t page, std::uint32_t i) const
    {
        const std::size_t groupEnd = page + pageLength() - (i / 16) * 36;
        const std::size_t offsetAt = groupEnd - 6 - 2 * (i % 16);
        return {offsetAt, groupEnd - 4, static_cast<int>(i % 16), page + 40 + get(offsetAt, 2)};
    }
    std::size_t add(std::uint32_t type, const std::string &row)
    {
        const std::size_t page = lastPage(type);
        const std::uint32_t counts = get(page + 24, 3);
        const std::uint32_t places = counts & 0x1fff;
        const std::uint32_t offset = (get(page + 30, 2) + 3) & ~3u;
        assert(40 + offset + row.size() + (places / 16 + 1) * 36 <= pageLength() && "the page is full: addPage()");
        const std::size_t groupEnd = page + pageLength() - (places / 16) * 36;
        put(groupEnd - 6 - 2 * (places % 16), offset, 2);
        put(groupEnd - 4, get(groupEnd - 4, 2) | 1u << (places % 16), 2);
        put(page + 24, (places + 1) | ((counts >> 13) + 1) << 13, 3);
        put(page + 30, offset + static_cast<std::uint32_t>(row.size()), 2);
        bytes.replace(page + 40 + offset, row.size(), row);
        return page + 40 + offset;
    }

    std::filesystem::path m_path;
};

}  // namespace seabass::testing
