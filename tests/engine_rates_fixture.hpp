// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

// A sample rate for the rows of a COPIED Engine library that no player has
// analysed. The fixtures hold no audio, so nothing can tell where cues go on
// such a row and Seabass writes none (#433): a test about something else
// gives the rows what an analysis would have. 44.1 kHz is what the reader
// takes for them without it, so every cue reads as it did.

#include <cassert>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>

#include <sqlite3.h>

#include "../src/infrastructure/paths/utf8_path.hpp"

namespace seabass::testing
{

// Schema 2.21 or later, where the blobs are PerformanceData's. A row with a
// trackData of its own keeps it. Ends the test when no row needed one, unless
// it says that may be: the library is then not the one it thinks it has.
inline void giveRowsASampleRate(const std::filesystem::path &engineLibrary, bool mayNeedNone = false)
{
    // Four bytes of length (44), then zlib: 44100.0 as a big-endian double,
    // the sample count, the key and three loudness values, all zero.
    static constexpr unsigned char AnalysedAt44100[] = {0x00, 0x00, 0x00, 0x2c, 0x78, 0x9c, 0x73, 0x78, 0xda, 0xd1, 0xc0,
                                                        0x40, 0x24, 0x00, 0x00, 0x5c, 0x73, 0x02, 0x2e};
    sqlite3 *db = nullptr;
    int step = sqlite3_open_v2(pathToUtf8(engineLibrary / "Database2" / "m.db").c_str(), &db, SQLITE_OPEN_READWRITE, nullptr);
    sqlite3_stmt *stmt = nullptr;
    if (step == SQLITE_OK) {
        step = sqlite3_prepare_v2(db, "UPDATE PerformanceData SET trackData = ?1 WHERE trackData IS NULL;", -1, &stmt, nullptr);
    }
    if (step == SQLITE_OK) {
        sqlite3_bind_blob(stmt, 1, AnalysedAt44100, sizeof AnalysedAt44100, SQLITE_STATIC);
        step = sqlite3_step(stmt);
    }
    const int changed = sqlite3_changes(db);
    sqlite3_finalize(stmt);
    sqlite3_close(db);
    if (step != SQLITE_DONE || (changed == 0 && !mayNeedNone)) {
        std::cerr << "no row of " << pathToUtf8(engineLibrary) << " got a sample rate\n";
        std::exit(1);
    }
}

// The smallest file that tells its sample rate: a WAV header and no sound.
// Under any name: Seabass looks at the bytes, and finds no MP3 lead-in in
// them, so cues are not shifted for a file named .mp3 either.
inline void writeFileAtRate(const std::filesystem::path &file, std::uint32_t rate)
{
    std::string bytes = "RIFF";
    const auto number = [&bytes](std::uint32_t value, int size) {
        for (int i = 0; i < size; ++i) {
            bytes.push_back(static_cast<char>((value >> (8 * i)) & 0xff));
        }
    };
    number(36, 4);
    bytes += "WAVEfmt ";
    number(16, 4);
    number(1, 2);  // PCM
    number(2, 2);  // stereo
    number(rate, 4);
    number(rate * 4, 4);
    number(4, 2);
    number(16, 2);
    bytes += "data";
    number(0, 4);
    std::filesystem::create_directories(file.parent_path());
    std::ofstream out(file, std::ios::binary);
    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    out.close();
    assert(out.good());
}

}  // namespace seabass::testing
