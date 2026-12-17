// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include "infrastructure/whole_file.hpp"

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <mutex>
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
        {
            const std::lock_guard<std::mutex> lock(m_mutex);
            m_held = held;
        }
        m_changed.notify_all();
    }

private:
    AnalysisReadHold()
    {
        infrastructure::readStopsAtForTesting() = [this](const std::string &path) -> std::optional<std::size_t> {
            if (path.find("USBANLZ") != std::string::npos) {
                std::unique_lock<std::mutex> lock(m_mutex);
                // The limit is for a test that fails, not for one that passes.
                m_changed.wait_for(lock, std::chrono::seconds(30), [this] { return !m_held; });
            }
            return std::nullopt;
        };
    }

    std::mutex m_mutex;
    std::condition_variable m_changed;
    bool m_held = false;
};

}  // namespace seabass::tests
