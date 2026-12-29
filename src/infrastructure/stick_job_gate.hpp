// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

// Standard headers only: djinterop_open_hook.hpp reads this ahead of every
// libdjinterop source file, which sees none of Seabass's include paths.
// The path rule comes with each hold instead (Matcher, and
// stick_job_gate_hold.hpp, which every holder goes through).
#include <atomic>
#include <filesystem>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace seabass::infrastructure
{

// The sticks a full backup or a restore has right now (#402). Such a job
// reads or writes the whole stick, so this process leaves it alone
// meanwhile. Asked, by the path about to be written:
// - the caches under <stick>/Seabass/caches (their save() is skipped);
// - recoverPendingJournal() (a hot journal is not rolled back);
// - every SQLite open for writing of a main database through the default
//   VFS (scratch_database_vfs.cpp), libdjinterop's and Seabass's own
//   writers alike, and libdjinterop's open hook first, to say why;
// - SqlCipherDb's open for writing (OneLibrary);
// - DirectWriteHold::acquire() for a write to that stick, Format, Eject.
// On a restore's target reads are refused too (Job::readsRefused): every
// read of a stick database (StickDatabaseRead, holdStickRead()). A copy of
// one stick's library onto another holds its target the same way (#623).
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
    // Whether `path` is `root` or inside it, both UTF-8. The project's
    // rule (application::pathIsAtOrUnder: separators, case and Unicode
    // composition folded) is handed in with each hold, since this header
    // may not name it.
    using Matcher = bool (*)(const std::string &path, const std::string &root);

    // What holds a stick: "backup", "restore", "restore-source" (the
    // stick a restore reads its backup from) or "clone" (the stick a
    // library is copied onto). For the wording, and firstJob().
    struct Job
    {
        std::string purpose;
        // Nothing on the stick is read meanwhile either: the target of a
        // restore or a copy, which replaces the stick's files under any
        // reader (#342, #623). DirectWriteHold sets it with the hold; asked by
        // StickDatabaseRead and holdStickRead() (database_read_copy.hpp).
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
        explicit Scope(std::string key) : m_key(std::move(key)) {}
        std::optional<std::string> m_key;
    };

    // Holds the stick at `root` for a job; nested holds of one root count.
    // An empty root or no matcher holds nothing. Through
    // holdStickForJob() (stick_job_gate_hold.hpp), which brings the rule.
    [[nodiscard]] Scope hold(const std::filesystem::path &root, const std::string &purpose, Matcher matcher)
    {
        if (root.empty() || matcher == nullptr) {
            return {};
        }
        std::string key = utf8(root);
        const std::lock_guard<std::mutex> lock(m_mutex);
        Entry &entry = m_held[key];
        if (entry.count++ == 0) {
            entry.job.purpose = purpose;
            entry.matcher = matcher;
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
        const std::string path = utf8(anyPath);
        const std::lock_guard<std::mutex> lock(m_mutex);
        for (const auto &[root, entry] : m_held) {
            if (entry.matcher(path, root)) {
                return entry.job;
            }
        }
        return std::nullopt;
    }

    bool holds(const std::filesystem::path &anyPath) const { return jobAt(anyPath).has_value(); }

    // A stick a job has, the one it writes or reads whole ("backup" or
    // "restore", not a restore's "-source" stick), and its root as held;
    // nothing while no job runs. One backup or restore runs at a time
    // (#342), so there is at most one. A copy ("clone") is none of them:
    // a backup or a restore of other sticks may run beside it.
    std::optional<std::pair<std::string, Job>> firstJob() const
    {
        if (!m_any.load(std::memory_order_acquire)) {
            return std::nullopt;
        }
        const std::lock_guard<std::mutex> lock(m_mutex);
        for (const auto &[root, entry] : m_held) {
            if (entry.job.purpose.find("-source") == std::string::npos && entry.job.purpose != "clone") {
                return std::make_pair(root, entry.job);
            }
        }
        return std::nullopt;
    }

    // See Job::readsRefused. The stick at `root` must be held.
    void setReadsRefused(const std::filesystem::path &root, bool refused)
    {
        const std::lock_guard<std::mutex> lock(m_mutex);
        if (const auto it = m_held.find(utf8(root)); it != m_held.end()) {
            it->second.job.readsRefused = refused;
        }
    }
    bool readsRefused(const std::filesystem::path &anyPath) const { return readRefusedRoot(anyPath).has_value(); }
    // The root, as held, of the stick `anyPath` is on when reads of it are
    // refused, else nothing. Cheap while no stick is held.
    std::optional<std::string> readRefusedRoot(const std::filesystem::path &anyPath) const
    {
        if (!m_any.load(std::memory_order_acquire) || anyPath.empty()) {
            return std::nullopt;
        }
        const std::string path = utf8(anyPath);
        const std::lock_guard<std::mutex> lock(m_mutex);
        for (const auto &[root, entry] : m_held) {
            if (entry.job.readsRefused && entry.matcher(path, root)) {
                return root;
            }
        }
        return std::nullopt;
    }
    // Every root, as held, whose reads are refused.
    std::vector<std::string> readRefusedRoots() const
    {
        std::vector<std::string> roots;
        if (!m_any.load(std::memory_order_acquire)) {
            return roots;
        }
        const std::lock_guard<std::mutex> lock(m_mutex);
        for (const auto &[root, entry] : m_held) {
            if (entry.job.readsRefused) {
                roots.push_back(root);
            }
        }
        return roots;
    }

    // The job's own reads, on this thread, for as long as this lives: a
    // restore checking the library it has just written and flushed
    // (RestoreOptions::libraryCheck) reads its target, which refuses
    // every other reader meanwhile (#342).
    class OwnReads
    {
    public:
        OwnReads() { ++depth(); }
        ~OwnReads() { --depth(); }
        OwnReads(const OwnReads &) = delete;
        OwnReads &operator=(const OwnReads &) = delete;
        static bool active() { return depth() > 0; }

    private:
        static int &depth()
        {
            thread_local int count = 0;
            return count;
        }
    };

    // The job's own writes through SQLite to the stick at `root`, on this
    // thread, for as long as this lives: the last step of a restore or a
    // copy prepares the Engine covers in the database it has just written.
    // Every other open for writing there is refused (writeRefused()).
    class OwnWrites
    {
    public:
        explicit OwnWrites(const std::filesystem::path &root) : m_before(std::exchange(own(), utf8(root))) {}
        ~OwnWrites() { own() = std::move(m_before); }
        OwnWrites(const OwnWrites &) = delete;
        OwnWrites &operator=(const OwnWrites &) = delete;

    private:
        friend class StickJobGate;
        static std::string &own()
        {
            thread_local std::string root;
            return root;
        }
        std::string m_before;
    };

    // Whether a database at `anyPath` may not be opened for writing: a job
    // has its stick, and this thread is not at that job's OwnWrites there.
    bool writeRefused(const std::filesystem::path &anyPath) const
    {
        if (!m_any.load(std::memory_order_acquire) || anyPath.empty()) {
            return false;
        }
        const std::string path = utf8(anyPath);
        const std::string &own = OwnWrites::own();
        const std::lock_guard<std::mutex> lock(m_mutex);
        for (const auto &[root, entry] : m_held) {
            if (entry.matcher(path, root) && (own.empty() || !entry.matcher(own, root))) {
                return true;
            }
        }
        return false;
    }

    // Why a read of a stick a restore or a copy is replacing is refused
    // (#342): what, why, what next.
    static std::string readRefusalSentence(const std::string &purpose = "restore")
    {
        if (purpose == "clone") {
            return "Seabass is copying a library onto this stick right now, so nothing on it is read until the "
                   "copy is done. Open it again then.";
        }
        return "Seabass is restoring a backup to this stick right now, so nothing on it is read until the "
               "restore is done. Open it again then.";
    }

    // Why a write to a held stick is refused: what, why, what next.
    static std::string refusalSentence(const std::string &purpose)
    {
        if (purpose == "restore") {
            return "Seabass is restoring a backup to this stick right now, so nothing else is written to it. "
                   "Try again when the restore is done.";
        }
        if (purpose == "restore-source") {
            return "Seabass is restoring a backup from this stick right now, so nothing is written to it meanwhile. "
                   "Try again when the restore is done.";
        }
        if (purpose == "clone") {
            return "Seabass is copying a library onto this stick right now, so nothing else is written to it. "
                   "Try again when the copy is done.";
        }
        return "Seabass is backing up this stick right now, so nothing is written to it meanwhile. "
               "Try again when the backup is done.";
    }

private:
    struct Entry
    {
        Job job;
        Matcher matcher = nullptr;
        int count = 0;
    };

    StickJobGate() = default;

    static std::string utf8(const std::filesystem::path &path)
    {
        const std::u8string text = path.u8string();
        return std::string(text.begin(), text.end());
    }

    void release(const std::string &key)
    {
        const std::lock_guard<std::mutex> lock(m_mutex);
        const auto it = m_held.find(key);
        if (it != m_held.end() && --it->second.count <= 0) {
            m_held.erase(it);
        }
        m_any.store(!m_held.empty(), std::memory_order_release);
    }

    mutable std::mutex m_mutex;
    std::map<std::string, Entry> m_held;
    std::atomic<bool> m_any{false};
};

}  // namespace seabass::infrastructure
