// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <filesystem>
#include <string>
#include <vector>

#include "domain/stick_write_speed.hpp"

namespace seabass::infrastructure::local
{

// What saves measured of each stick's writing, kept on this computer next
// to the USB Stick Performance history: a plain text file, one sample per
// line, tab-separated, written whole on every change, under a lock. At most kKeep
// samples per stick, port, link speed and kind, and one baseline.
class StickWriteSpeedHistory
{
public:
    static constexpr int kKeep = 20;

    explicit StickWriteSpeedHistory(std::filesystem::path path = defaultPath());

    // Oldest first.
    std::vector<domain::WriteSpeedSample> forStick(const std::string &stickIdentifier) const;

    // How long append waits for another Seabass to finish writing the
    // file: kLockAttempts retries kLockRetryMs apart, two seconds in all.
    static constexpr int kLockAttempts = 100;
    static constexpr int kLockRetryMs = 20;

    // Appends, then drops the oldest beyond the cap. A baseline replaces
    // the port's earlier one. Read and write happen under a lock file
    // beside the history (<file>.lock), so two instances lose no samples;
    // throws std::runtime_error when the lock stays held past the wait.
    void append(const std::string &stickIdentifier, const std::vector<domain::WriteSpeedSample> &samples);

    static std::filesystem::path defaultPath();

private:
    struct Line
    {
        std::string stickIdentifier;
        domain::WriteSpeedSample sample;
    };
    std::vector<Line> readAll() const;
    void writeAll(const std::vector<Line> &lines) const;

    std::filesystem::path m_path;
};

}  // namespace seabass::infrastructure::local
