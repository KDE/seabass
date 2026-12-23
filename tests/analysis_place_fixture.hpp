// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

// The place the analysis files of the anonymized fixture name (PPTH), for
// the tests that export its tracks to another stick.

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <set>
#include <string>
#include <vector>

#include "engine_change_fixture.hpp"
#include "infrastructure/paths/utf8_path.hpp"

namespace seabass::testing
{

inline std::uint32_t bigEndian32(const std::string &bytes, size_t at)
{
    std::uint32_t value = 0;
    for (size_t i = 0; i < 4; ++i) {
        value = (value << 8) | static_cast<unsigned char>(bytes[at + i]);
    }
    return value;
}

// The place an analysis file's PPTH names, trailing spaces taken off;
// empty when it has none. The anonymized places are ASCII.
inline std::string analysisPlace(const std::string &bytes)
{
    const size_t at = bytes.find("PPTH");
    if (at == std::string::npos || bytes.size() < at + 16) {
        return {};
    }
    const std::uint32_t header = bigEndian32(bytes, at + 4);
    const std::uint32_t length = bigEndian32(bytes, at + 12);
    if (bytes.size() < at + header + length) {
        return {};
    }
    std::string place;
    for (size_t i = 0; i + 1 < length; i += 2) {
        const unsigned char high = static_cast<unsigned char>(bytes[at + header + i]);
        const unsigned char low = static_cast<unsigned char>(bytes[at + header + i + 1]);
        if (high == 0 && low != 0) {
            place += static_cast<char>(low);
        }
    }
    while (!place.empty() && place.back() == ' ') {
        place.pop_back();
    }
    return place;
}

// Every analysis file beside `analysisFile` (its .DAT, .EXT, .2EX, named
// from the stick's root) names
// `place` ("/Contents/x.mp3"): the anonymized fixture has a few whose
// files name other tracks, which the import rightly refuses to copy.
inline bool analysisFilesName(const std::filesystem::path &root, const std::string &analysisFile, const std::string &place)
{
    const std::filesystem::path dir = (root / pathFromUtf8(analysisFile).relative_path()).parent_path();
    if (!std::filesystem::is_directory(dir)) {
        return false;
    }
    for (const auto &entry : std::filesystem::directory_iterator(dir)) {
        if (entry.is_regular_file() && analysisPlace(fileBytes(entry.path())) != place) {
            return false;
        }
    }
    return true;
}

// The anonymized fixture pads each analysis file's path (PPTH) with
// spaces to the original's length, which no stick has: rekordbox ends the
// place with a zero, and a file may carry more zeros after it. The import
// copies only analysis files that name the track's place, and takes zeros
// after the name for padding. This turns the spaces after the place in A's
// copy of the files of `places` into zeros, every length as the fixture
// has it, so the export runs on the fixture's own sections, padded as a
// stick's can be.
inline void zeroPadAnalysisPaths(const std::filesystem::path &pioneer, const std::set<std::string> &places)
{
    std::vector<std::filesystem::path> files;
    for (const auto &entry : std::filesystem::recursive_directory_iterator(pioneer / "USBANLZ")) {
        if (entry.is_regular_file()) {
            files.push_back(entry.path());
        }
    }
    for (const std::filesystem::path &file : files) {
        std::string bytes = fileBytes(file);
        const std::string place = analysisPlace(bytes);
        if (place.empty() || places.count(place.substr(1)) == 0) {
            continue;
        }
        const size_t at = bytes.find("PPTH");
        const size_t start = at + bigEndian32(bytes, at + 4);
        const size_t length = bigEndian32(bytes, at + 12);
        bool changed = false;
        for (size_t i = start + place.size() * 2; i + 1 < start + length; i += 2) {
            if (bytes[i] == '\0' && bytes[i + 1] == ' ') {
                bytes[i + 1] = '\0';
                changed = true;
            }
        }
        if (!changed) {
            continue;
        }
        // A new file put in its place: the stick's analysis files are hard
        // links to the committed fixture's (fixture_copy.hpp), which must
        // stay as they are.
        const std::filesystem::path rewritten = std::filesystem::path(file).concat(".zeropadded");
        std::ofstream(rewritten, std::ios::binary | std::ios::trunc) << bytes;
        std::filesystem::rename(rewritten, file);
    }
}

}  // namespace seabass::testing
