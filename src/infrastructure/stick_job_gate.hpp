// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

// Standard headers only: djinterop_open_hook.hpp reads this ahead of every
// libdjinterop source file, which sees none of Seabass's include paths.
#include <atomic>
#include <cwctype>
#include <filesystem>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <system_error>
#include <utility>

namespace seabass::infrastructure
{

// The sticks a full backup or a restore has right now (#402). Such a job
// reads or writes the whole stick, the caches and the catalogs included,
// so nothing else of this process may write to it meanwhile: a cache that
// saves, a journal rolled back on open, a catalog opened for writing. Each
// of those asks here first, by the path it is about to write.
//
// The holder is the job's DirectWriteHold (gui/edit/direct_write_hold.hpp),
// which takes a Scope with the edit lock and lets go of it with the lock,
// so a job that throws or is cancelled cannot leave a stick gated.
//
// Any thread. The same pattern as stickReadHold() (database_read_copy.hpp):
// one process-wide object, set up by whoever holds, asked by the
// infrastructure code that writes.
class StickJobGate
{
public:
    // What holds a stick: "backup" or "restore". Only for the wording.
    struct Job
    {
        std::string purpose;
        // Declared for #342 step 6 (a restore refuses reads too); nothing
        // sets or asks it yet.
        bool readsRefused = false;
    };

    static StickJobGate &instance()
    {
        static StickJobGate gate;
        return gate;
    }

    // The stick at `root` held for as long as this lives.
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
                StickJobGate::instance().release(*m_key);
                m_key.reset();
            }
        }
        bool active() const { return m_key.has_value(); }

    private:
        friend class StickJobGate;
        explicit Scope(std::filesystem::path key) : m_key(std::move(key)) {}
        std::optional<std::filesystem::path> m_key;
    };

    // Holds the stick at `root` for a job; nested holds of one root count.
    // An empty root holds nothing.
    [[nodiscard]] Scope hold(const std::filesystem::path &root, const std::string &purpose)
    {
        if (root.empty()) {
            return {};
        }
        std::filesystem::path key = keyOf(root);
        const std::lock_guard<std::mutex> lock(m_mutex);
        Entry &entry = m_held[key];
        if (entry.count++ == 0) {
            entry.job.purpose = purpose;
        }
        m_any.store(true, std::memory_order_release);
        return Scope(std::move(key));
    }

    // The job that has the stick `anyPath` is on, the stick root itself
    // included, or nothing. Cheap while no stick is held.
    std::optional<Job> jobAt(const std::filesystem::path &anyPath) const
    {
        if (!m_any.load(std::memory_order_acquire) || anyPath.empty()) {
            return std::nullopt;
        }
        const std::filesystem::path path = keyOf(anyPath);
        const std::lock_guard<std::mutex> lock(m_mutex);
        for (const auto &[root, entry] : m_held) {
            if (isUnder(path, root)) {
                return entry.job;
            }
        }
        return std::nullopt;
    }

    bool holds(const std::filesystem::path &anyPath) const { return jobAt(anyPath).has_value(); }

    // See Job::readsRefused. Declared only (#342 step 6).
    void setReadsRefused(const std::filesystem::path &root, bool refused)
    {
        const std::lock_guard<std::mutex> lock(m_mutex);
        if (const auto it = m_held.find(keyOf(root)); it != m_held.end()) {
            it->second.job.readsRefused = refused;
        }
    }
    bool readsRefused(const std::filesystem::path &anyPath) const
    {
        const auto job = jobAt(anyPath);
        return job && job->readsRefused;
    }

    // Why a write to a held stick is refused: what, why, what next.
    static std::string refusalSentence(const std::string &purpose)
    {
        if (purpose == "restore") {
            return "Seabass is restoring a backup to this stick right now, so nothing else is written to it. "
                   "Try again when the restore is done.";
        }
        return "Seabass is backing up this stick right now, so nothing is written to it meanwhile. "
               "Try again when the backup is done.";
    }

private:
    struct Entry
    {
        Job job;
        int count = 0;
    };

    StickJobGate() = default;

    void release(const std::filesystem::path &key)
    {
        const std::lock_guard<std::mutex> lock(m_mutex);
        const auto it = m_held.find(key);
        if (it != m_held.end() && --it->second.count <= 0) {
            m_held.erase(it);
        }
        m_any.store(!m_held.empty(), std::memory_order_release);
    }

    // One spelling per place: links and ".." resolved where the path is
    // there, a trailing separator dropped.
    static std::filesystem::path keyOf(const std::filesystem::path &path)
    {
        std::error_code ec;
        std::filesystem::path key = std::filesystem::weakly_canonical(path, ec);
        if (ec || key.empty()) {
            key = path.lexically_normal();
        }
        if (!key.has_filename() && key.has_relative_path()) {
            key = key.parent_path();
        }
        return key;
    }

    static bool sameName(const std::filesystem::path &a, const std::filesystem::path &b)
    {
#ifdef _WIN32
        const std::wstring &x = a.native();
        const std::wstring &y = b.native();
        if (x.size() != y.size()) {
            return false;
        }
        for (std::size_t i = 0; i < x.size(); ++i) {
            if (std::towlower(x[i]) != std::towlower(y[i])) {
                return false;
            }
        }
        return true;
#else
        return a == b;
#endif
    }

    // By whole names, so /media/RV2 does not hold /media/RV22.
    static bool isUnder(const std::filesystem::path &path, const std::filesystem::path &root)
    {
        auto p = path.begin();
        for (auto r = root.begin(); r != root.end(); ++r, ++p) {
            if (p == path.end() || !sameName(*r, *p)) {
                return false;
            }
        }
        return true;
    }

    mutable std::mutex m_mutex;
    std::map<std::filesystem::path, Entry> m_held;
    std::atomic<bool> m_any{false};
};

}  // namespace seabass::infrastructure
