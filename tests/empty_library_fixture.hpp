// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

// A stick with all three catalogs and no track in any of them, made from
// tests/fixtures/anonymized_library: its rekordbox tree with export.pdb's
// tracks table cut to its header page and OneLibrary's content emptied,
// and a new Engine database. Every pass of a read over it is announced
// with nothing to count, which is the case a plan has to give a unit
// each (PhasedProgress).

#include <cassert>
#include <cstdint>
#include <filesystem>
#include <fstream>

#include <djinterop/djinterop.hpp>

#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "infrastructure/onelibrary/onelibrary_key.hpp"
#include "infrastructure/onelibrary/sqlcipher_dyn.hpp"
#include "infrastructure/paths/utf8_path.hpp"

namespace seabass::testing
{

inline void makeEmptyLibrary(const std::filesystem::path &fixture, const std::filesystem::path &stick)
{
    namespace fs = std::filesystem;
    fs::create_directories(stick);
    fs::copy(fixture / "rekordbox", stick / "PIONEER", fs::copy_options::recursive);
    djinterop::engine::create_database(seabass::pathToUtf8(stick / "Engine Library"));
    {
        // The table directory follows the 28-byte file header, 16 bytes
        // a table: type, empty candidate, first page, last page. The
        // tracks table (type 0) ending at its first page, which is the
        // table's header page and holds no rows, is a table with none.
        std::fstream pdb(stick / "PIONEER" / "rekordbox" / "export.pdb",
                         std::ios::in | std::ios::out | std::ios::binary);
        const auto u32At = [&](std::streamoff offset) {
            unsigned char b[4] = {};
            pdb.seekg(offset);
            pdb.read(reinterpret_cast<char *>(b), 4);
            return std::uint32_t(b[0]) | std::uint32_t(b[1]) << 8 | std::uint32_t(b[2]) << 16
                   | std::uint32_t(b[3]) << 24;
        };
        const std::uint32_t tables = u32At(8);
        bool cut = false;
        for (std::uint32_t i = 0; i < tables; ++i) {
            const std::streamoff entry = 28 + 16 * static_cast<std::streamoff>(i);
            if (u32At(entry) != 0) {
                continue;
            }
            const std::uint32_t first = u32At(entry + 8);
            const unsigned char b[4] = {static_cast<unsigned char>(first), static_cast<unsigned char>(first >> 8),
                                        static_cast<unsigned char>(first >> 16),
                                        static_cast<unsigned char>(first >> 24)};
            pdb.seekp(entry + 12);
            pdb.write(reinterpret_cast<const char *>(b), 4);
            cut = true;
        }
        assert(cut && pdb.good());
        (void)cut;
    }
    {
        using namespace seabass::infrastructure::onelibrary;
        SqlCipherLibrary lib;
        SqlCipherDb db(lib, OneLibraryCueWriter::dbPathFor(seabass::pathToUtf8(stick / "PIONEER")), false);
        db.exec("PRAGMA key = '" + deriveOneLibraryKey() + "';");
        db.exec("DELETE FROM content;");
    }
}

}  // namespace seabass::testing
