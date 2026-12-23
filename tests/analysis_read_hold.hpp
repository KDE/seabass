// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include "hang_limit.hpp"
#include "infrastructure/whole_file.hpp"

#include <atomic>
#include <cstddef>
#include <optional>
#include <string>

namespace seabass::tests
{

// Holds a check of analysis files at the first one it reads, so that what
// the test does meanwhile always comes before the check's end. One for the
// whole process, made before any file is read and never taken away: the
// worker of a check that was ended may still be at the hook.
class AnalysisReadHold
{
public:
    static AnalysisReadHold &instance()
    {
        static auto *const hold = new AnalysisReadHold;
        return *hold;
    }
    void set(bool held)
    {
        m_held = held;
    }

private:
    AnalysisReadHold()
    {
        infrastructure::readStopsAtForTesting() = [this](const std::string &path) -> std::optional<std::size_t> {
            if (path.find("USBANLZ") != std::string::npos) {
                holdUntil("a check of analysis files, at the first one it reads", [this] { return !m_held; });
            }
            return std::nullopt;
        };
    }

    std::atomic<bool> m_held{false};
};

}  // namespace seabass::tests
