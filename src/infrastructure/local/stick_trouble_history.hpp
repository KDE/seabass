// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <utility>
#include <vector>

#include "domain/stick_trouble.hpp"

namespace seabass::infrastructure::local
{

// What went wrong with each stick (#364), kept on this computer beside the
// write speed history and in its way: a text file, one note per line,
// tab-separated, written whole under a lock.
class StickTroubleHistory
{
public:
    // Per stick, the newest: a failing one can give an error per file.
    static constexpr int kKeep = 20;
    // One bad spot read three times, or one stick giving up in the middle of
    // a save, is one event: the same again this soon is not noted, unless
    // a save went well in between. Of saves that go well one a day is, until
    // the next error (domain::CleanSaveEverySeconds).
    static constexpr std::int64_t SameEventSeconds = 3600;

    explicit StickTroubleHistory(std::filesystem::path path = defaultPath());

    std::vector<domain::StickTroubleNote> forStick(const std::string &stickIdentifier) const;

    // Throws std::runtime_error when the file cannot be written, or when
    // another Seabass holds its lock for longer than two seconds.
    void append(const std::string &stickIdentifier, const domain::StickTroubleNote &note);

    static std::filesystem::path defaultPath();

private:
    // A line this version cannot read is kept as it is.
    struct Line
    {
        std::string text;
        std::string stickIdentifier;
        domain::StickTroubleNote note;
        bool known = false;
    };
    std::vector<Line> readAll() const;

    std::filesystem::path m_path;
};

}  // namespace seabass::infrastructure::local
