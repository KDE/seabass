// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

// Music files for the folder player's tests (#458), made on the spot.

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

#include "audio_file_fixture.hpp"

namespace seabass::test_fixture::folder_music
{

// A text frame of an ID3v2.3 tag in Latin-1: "TIT2", "TPE1", "TALB".
inline std::string textFrame(const std::string &id, const std::string &text)
{
    const std::string body = std::string(1, '\0') + text;
    return id + audio::be32(static_cast<std::uint32_t>(body.size())) + std::string(2, '\0') + body;
}

// About ten seconds of silence with a title, an artist and an album, and
// a front cover when `picture` is one.
inline void writeTaggedMp3(const std::filesystem::path &path, const std::string &title, const std::string &artist,
                           const std::string &album, const std::string &picture = {})
{
    std::vector<std::string> frames{textFrame("TIT2", title), textFrame("TPE1", artist), textFrame("TALB", album)};
    if (!picture.empty()) {
        frames.push_back(audio::apicFrame(3, picture));
    }
    audio::writeFile(path, audio::id3Tag(frames) + audio::mp3Frames(400));
}

// A minute of 8 kHz mono without a tag: it plays anywhere, and no stall of
// the machine reaches its end within a case.
inline void writePlayableWav(const std::filesystem::path &path)
{
    constexpr std::uint32_t rate = 8000;
    constexpr std::uint32_t dataBytes = rate * 2 * 60;
    std::string bytes = "RIFF" + audio::le32(36 + dataBytes) + "WAVEfmt " + audio::le32(16) + audio::le16(1)
        + audio::le16(1) + audio::le32(rate) + audio::le32(rate * 2) + audio::le16(2) + audio::le16(16) + "data"
        + audio::le32(dataBytes);
    for (std::uint32_t i = 0; i < dataBytes / 2; ++i) {
        bytes += audio::le16((i * 7) & 0xfff);
    }
    audio::writeFile(path, bytes);
}

}  // namespace seabass::test_fixture::folder_music
