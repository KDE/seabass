// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <filesystem>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <utility>

#include "application/path_key.hpp"
#include "infrastructure/paths/utf8_path.hpp"

namespace seabass::infrastructure::track_import
{

// The sticks an import of this process writes to right now (#342): its
// copy ahead holds the stick's .write.lock, or its save copies the tracks.
// A full stick backup or a restore takes no .write.lock, so it asks this
// before it starts (DirectWriteHold::acquire) and is refused while an
// import has its stick. The reverse of StickJobGate, which the import asks.
//
// Any thread: the copy ahead's lock is let go of on a worker.
class StickImportMarks
{
public:
    static StickImportMarks &instance()
    {
        static StickImportMarks marks;
        return marks;
    }

    // The stick at `root` marked for as long as this lives.
    class Scope
    {
    public:
        Scope() = default;
        Scope(const Scope &) = delete;
        Scope &operator=(const Scope &) = delete;
        Scope(Scope &&other) noexcept : m_key(std::exchange(other.m_key, std::nullopt)) {}
        Scope &operator=(Scope &&other) noexcept
        {
            if (this != &other) {
                reset();
                m_key = std::exchange(other.m_key, std::nullopt);
            }
            return *this;
        }
        ~Scope() { reset(); }
        void reset()
        {
            if (m_key) {
                StickImportMarks::instance().release(*m_key);
                m_key.reset();
            }
        }
        bool active() const { return m_key.has_value(); }

    private:
        friend class StickImportMarks;
        explicit Scope(std::string key) : m_key(std::move(key)) {}
        std::optional<std::string> m_key;
    };

    // Nested marks of one root count. An empty root marks nothing.
    [[nodiscard]] Scope mark(const std::filesystem::path &root)
    {
        if (root.empty()) {
            return {};
        }
        std::string key = pathToUtf8(root);
        const std::lock_guard<std::mutex> lock(m_mutex);
        ++m_marks[key];
        ++m_generation;
        return Scope(std::move(key));
    }

    // Whether an import writes to the stick `anyPath` is on, the stick
    // root itself included (application::pathIsAtOrUnder).
    bool importingAt(const std::filesystem::path &anyPath) const
    {
        if (anyPath.empty()) {
            return false;
        }
        const std::string path = pathToUtf8(anyPath);
        const std::lock_guard<std::mutex> lock(m_mutex);
        for (const auto &[root, count] : m_marks) {
            if (application::pathIsAtOrUnder(path, root)) {
                return true;
            }
        }
        return false;
    }

    // Whether any stick is marked.
    bool any() const
    {
        const std::lock_guard<std::mutex> lock(m_mutex);
        return !m_marks.empty();
    }
    // Counts every mark and release, for a page to know when to ask again.
    unsigned long generation() const
    {
        const std::lock_guard<std::mutex> lock(m_mutex);
        return m_generation;
    }

private:
    StickImportMarks() = default;

    void release(const std::string &key)
    {
        const std::lock_guard<std::mutex> lock(m_mutex);
        const auto it = m_marks.find(key);
        if (it != m_marks.end() && --it->second <= 0) {
            m_marks.erase(it);
        }
        ++m_generation;
    }

    mutable std::mutex m_mutex;
    std::map<std::string, int> m_marks;
    unsigned long m_generation = 0;
};

}  // namespace seabass::infrastructure::track_import
