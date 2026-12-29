// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "application/path_key.hpp"
#include "infrastructure/paths/shared_read_stream.hpp"
#include "infrastructure/paths/utf8_path.hpp"

namespace seabass::gui
{

// What a library file on a stick looked like when it was read, enough to
// tell that something wrote it since: a player the stick was in, or
// rekordbox while Seabass was open (#627).
struct ReadMark
{
    bool there = false;
    std::uintmax_t size = 0;
    std::filesystem::file_time_type written;
    // The first bytes of a database, where SQLite counts its commits and
    // export.pdb its versions. Empty for an analysis file.
    std::string head;
    // Whose read made it ("rekordbox", "onelibrary", "engine"), empty when
    // no page's rows came from the file.
    std::string by;
    // When the look was made, counted: later looks have higher numbers.
    std::uint64_t at = 0;
};
// By path under the stick's root, so the stick may come back elsewhere.
using ReadMarks = std::map<std::string, ReadMark>;

inline ReadMark readMarkOf(const std::filesystem::path &file, bool database)
{
    static std::atomic<std::uint64_t> looks{0};
    std::error_code ec;
    ReadMark mark;
    mark.at = ++looks;
    ReadMark none;
    none.at = mark.at;
    mark.size = std::filesystem::file_size(file, ec);
    if (ec) {
        return none;
    }
    mark.written = std::filesystem::last_write_time(file, ec);
    const std::string name = pathToUtf8(file.filename());
    // An empty log beside a database holds nothing: opening one to read it
    // may leave it there or take it away.
    if (mark.size == 0 && (name.ends_with("-wal") || name.ends_with("-journal"))) {
        return none;
    }
    mark.there = true;
    if (database) {
        infrastructure::SharedReadStream in(file);
        mark.head.resize(100);
        in.read(mark.head.data(), static_cast<std::streamsize>(mark.head.size()));
        mark.head.resize(static_cast<std::size_t>(in.gcount() > 0 ? in.gcount() : 0));
    }
    return mark;
}

// Never "newer": a player without a clock (XDJ-RX2) dates every file the
// same day in the past. Two seconds, because FAT keeps times to two and a
// stick that was out reads them back rounded.
inline bool sameMark(const ReadMark &a, const ReadMark &b)
{
    return a.there == b.there
        && (!a.there
            || (a.size == b.size && a.head == b.head
                && std::chrono::abs(a.written - b.written) <= std::chrono::seconds(2)));
}

inline bool isDatabaseMark(const std::string &file)
{
    return file.find("/rekordbox/export") != std::string::npos || file.find("/Database2/") != std::string::npos;
}

// The library whose database (or its log) the file is; empty for an
// analysis file, which both rekordbox libraries read.
inline std::string libraryOf(const std::string &file)
{
    return file.find("/export.pdb") != std::string::npos ? "rekordbox"
        : file.find("/exportLibrary.db") != std::string::npos ? "onelibrary"
        : file.find("/Database2/") != std::string::npos ? "engine" : "";
}

// The databases a page's rows of `format` come from or are saved to. The
// two rekordbox ones go together: a cue saved to one is mirrored into the
// other.
inline ReadMarks databaseMarks(const std::string &format, const std::filesystem::path &stickRoot)
{
    const std::vector<std::string> databases = format == "engine"
        ? std::vector<std::string>{"Engine Library/Database2/m.db"}
        : std::vector<std::string>{"PIONEER/rekordbox/export.pdb", "PIONEER/rekordbox/exportLibrary.db"};
    ReadMarks marks;
    for (const std::string &database : databases) {
        for (const char *suffix : {"", "-wal", "-journal"}) {
            if (*suffix != '\0' && !database.ends_with(".db")) {
                continue;
            }
            marks[database + suffix] = readMarkOf(stickRoot / pathFromUtf8(database + suffix), true);
        }
    }
    return marks;
}

// What a read of `format` saw, from its databases' marks before and after
// it. Before is what counts: a write during the read may have come after its
// rows. Only a log that was there and is gone was folded in by opening the
// database, or rolled back. A database that changed in any other way gets no
// mark: nobody can say which of the two the rows are from.
inline ReadMarks marksOfRead(const std::string &format, const ReadMarks &before, const ReadMarks &after)
{
    bool same = true;
    bool folded = false;
    for (const auto &[file, mark] : before) {
        const auto now = after.find(file);
        if (libraryOf(file) != format || format == "rekordbox" || now == after.end()) {
            continue;
        }
        same = same && sameMark(mark, now->second);
        folded = folded || (mark.there && !now->second.there && !file.ends_with(".db"));
    }
    ReadMarks marks;
    for (const auto &[file, mark] : before) {
        const bool own = libraryOf(file) == format;
        if (own && !same && !folded) {
            continue;
        }
        ReadMark kept = own && !same ? after.at(file) : mark;
        kept.by = own ? format : std::string();
        marks.emplace(file, std::move(kept));
    }
    return marks;
}

// Whether the marks say how the library `format` is saved to looked: the
// databases a save of it writes were all marked, there or not. A change made
// for rows a page shows needs a read that gave a page its rows; a look for a
// playlist is none (playlistWhereabouts()).
inline bool knowsLibrary(const ReadMarks &marks, const std::string &format, bool forRows = true)
{
    const std::vector<std::string> databases = format == "engine"
        ? std::vector<std::string>{"Engine Library/Database2/m.db"}
        : std::vector<std::string>{"PIONEER/rekordbox/export.pdb", "PIONEER/rekordbox/exportLibrary.db"};
    bool rowsRead = false;
    for (const std::string &database : databases) {
        const auto mark = marks.find(database);
        if (mark == marks.end()) {
            return false;
        }
        rowsRead = rowsRead || !mark->second.by.empty();
    }
    return rowsRead || !forRows;
}

inline bool anyDatabaseThere(const ReadMarks &marks)
{
    for (const auto &[file, mark] : marks) {
        if (mark.there && isDatabaseMark(file)) {
            return true;
        }
    }
    return false;
}

inline ReadMarks marksNow(const ReadMarks &of, const std::filesystem::path &stickRoot)
{
    ReadMarks now;
    for (const auto &[file, mark] : of) {
        now.emplace(file, readMarkOf(stickRoot / pathFromUtf8(file), isDatabaseMark(file))).first->second.by = mark.by;
    }
    return now;
}

// A log a player left beside m.db is folded into it by whichever read of
// ours closes the database last, the stick list's for one. A page that read
// the library with that log beside it has read what is in m.db afterwards:
// its marks count as the read left the files. A page that read before the
// log was there, or before there was this much in it, has not: the library
// changed since, and m.db alone may not show it. Folding a log in leaves
// the size and the first bytes as they were, and the time may be within
// the two seconds sameMark() allows.
//
// Kept for as long as Seabass runs, when the marks of a stick are forgotten
// too: a page whose stick is out still has its own. A fold says nothing
// against marks made after it (ReadMark::at).
class LogsFoldedIn
{
public:
    static LogsFoldedIn &instance()
    {
        static LogsFoldedIn *logs = new LogsFoldedIn();
        return *logs;
    }

    // A read of `format` found the files as `before` and left them as `after`.
    void note(const std::string &stickRoot, const std::string &format, const ReadMarks &before, const ReadMarks &after)
    {
        Fold fold;
        bool folded = false;
        for (const auto &[file, mark] : before) {
            const auto now = after.find(file);
            if (libraryOf(file) == format && now != after.end()) {
                fold.before.emplace(file, mark);
                fold.after.emplace(file, now->second);
                folded = folded || (mark.there && !now->second.there && file.ends_with("-wal"));
            }
        }
        if (folded) {
            std::lock_guard<std::mutex> lock(m_mutex);
            m_folds[application::normalizedPathKey(stickRoot)].push_back(std::move(fold));
        }
    }

    // `marks` with every log they were read with folded in. Into `changed`
    // goes each library that got a log after they were made.
    ReadMarks applyTo(ReadMarks marks, const std::string &stickRoot, std::set<std::string> &changed)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        const auto folds = m_folds.find(application::normalizedPathKey(stickRoot));
        if (folds == m_folds.end()) {
            return marks;
        }
        for (const Fold &fold : folds->second) {
            bool sameDatabase = true;
            bool sameLog = true;
            bool madeBefore = true;
            for (const auto &[file, was] : fold.before) {
                const auto mark = marks.find(file);
                if (mark == marks.end()) {
                    sameDatabase = false;
                    break;
                }
                (file.ends_with(".db") ? sameDatabase : sameLog) &= sameMark(mark->second, was);
                madeBefore = madeBefore && mark->second.at < was.at;
            }
            if (!sameDatabase) {
                continue;  // another library's, or m.db itself says that it changed
            }
            if (sameLog) {
                for (const auto &[file, now] : fold.after) {
                    ReadMark &mark = marks.at(file);
                    const std::string by = mark.by;
                    mark = now;
                    mark.by = by;
                }
            } else if (madeBefore) {
                // Marks made later are of a read that came after the fold.
                changed.insert(libraryOf(fold.before.begin()->first));
            }
        }
        return marks;
    }

private:
    struct Fold
    {
        ReadMarks before;
        ReadMarks after;
    };
    std::mutex m_mutex;
    std::map<std::string, std::vector<Fold>> m_folds;  // normalizedPathKey(root) ->
};

// Which of a stick's libraries something else wrote.
struct StickChange
{
    bool rekordbox = false;
    bool oneLibrary = false;
    bool engine = false;
    int analysedTracks = 0;  // whose .DAT or .EXT differs
    bool any() const { return rekordbox || oneLibrary || engine || analysedTracks > 0; }
};

// Nothing when no library is there at all: the stick is out, and whoever
// wants to write to it says so.
inline StickChange changeSince(const ReadMarks &read, const std::filesystem::path &stickRoot)
{
    std::set<std::string> gotLog;
    const ReadMarks before = LogsFoldedIn::instance().applyTo(read, pathToUtf8(stickRoot), gotLog);
    const ReadMarks now = marksNow(before, stickRoot);
    if (!anyDatabaseThere(now)) {
        return {};
    }
    StickChange change;
    change.engine = gotLog.contains("engine");
    change.oneLibrary = gotLog.contains("onelibrary");
    std::set<std::string> tracks;
    for (const auto &[file, mark] : before) {
        if (sameMark(mark, now.at(file))) {
            continue;
        }
        if (file.find("/export.pdb") != std::string::npos) {
            change.rekordbox = true;
        } else if (file.find("/exportLibrary.db") != std::string::npos) {
            change.oneLibrary = true;
        } else if (file.find("/Database2/") != std::string::npos) {
            change.engine = true;
        } else {
            tracks.insert(file.substr(0, file.rfind('.')));  // .DAT and .EXT are one track's
        }
    }
    change.analysedTracks = static_cast<int>(tracks.size());
    return change;
}

// The marks of what the open pages show, a set per stick, in memory only.
// The catalog cache publishes them with every read it hands out, on
// whichever thread that is; the edit sessions compare with them before a
// save writes, and the registry when a stick comes back. Header only, as
// the cache is compiled into tools and tests by itself.
class StickReadMarks
{
public:
    static StickReadMarks &instance()
    {
        static StickReadMarks *marks = new StickReadMarks();  // a read may outlive every static
        return *marks;
    }

    std::shared_ptr<const ReadMarks> of(const std::string &stickRoot)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        const auto found = m_sticks.find(application::normalizedPathKey(stickRoot));
        return found == m_sticks.end() ? std::make_shared<const ReadMarks>() : found->second;
    }

    // For the reads of its thread that no page shows: the stick list reads
    // a library again by itself when rekordbox wrote to a stick that stayed
    // in, and the open page still shows the old one.
    class NotForAPage
    {
    public:
        NotForAPage() { ++depth(); }
        ~NotForAPage() { --depth(); }
        NotForAPage(const NotForAPage &) = delete;
        NotForAPage &operator=(const NotForAPage &) = delete;
        static bool active() { return depth() > 0; }

    private:
        static int &depth()
        {
            thread_local int value = 0;
            return value;
        }
    };

    // A read of `format` was handed out: its files count as they were for
    // it, but for those another library's rows came from. With more than one
    // page open all older marks stand, as the page underneath still shows
    // what it read, and so they do for a read something wrote under.
    void publish(const std::string &stickRoot, const std::string &format, const ReadMarks &read, bool wroteUnder = false)
    {
        if (!NotForAPage::active()) {
            merge(stickRoot, read, wroteUnder || pagesOn(stickRoot) > 1 ? Over::None : Over::Own, format);
        }
    }
    // Seabass saved: the files count as it left them.
    void saved(const std::string &stickRoot, const ReadMarks &left)
    {
        merge(stickRoot, left, Over::All);
    }
    // How many open pages show the stick.
    void setPages(const std::string &stickRoot, int pages)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_pages[application::normalizedPathKey(stickRoot)] = pages;
    }
    // Marks of an earlier read, only for files no read since has marked.
    void putBack(const std::string &stickRoot, const ReadMarks &earlier)
    {
        merge(stickRoot, earlier, Over::None);
    }
    void forget(const std::string &stickRoot)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_sticks.erase(application::normalizedPathKey(stickRoot));
    }
    // Seabass made a new Engine library on the stick.
    void forgetEngine(const std::string &stickRoot)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        const auto found = m_sticks.find(application::normalizedPathKey(stickRoot));
        if (found == m_sticks.end()) {
            return;
        }
        ReadMarks kept = *found->second;
        std::erase_if(kept, [](const auto &mark) { return mark.first.starts_with("Engine Library/"); });
        found->second = std::make_shared<const ReadMarks>(std::move(kept));
    }

private:
    int pagesOn(const std::string &stickRoot)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        const auto found = m_pages.find(application::normalizedPathKey(stickRoot));
        return found == m_pages.end() ? 0 : found->second;
    }

    enum class Over
    {
        None,
        Own,  // not those of another library's read
        All,
    };
    void merge(const std::string &stickRoot, const ReadMarks &added, Over over, const std::string &format = {})
    {
        if (added.empty()) {
            return;
        }
        std::lock_guard<std::mutex> lock(m_mutex);
        std::shared_ptr<const ReadMarks> &have = m_sticks[application::normalizedPathKey(stickRoot)];
        ReadMarks merged = have ? *have : ReadMarks();
        for (const auto &[file, mark] : added) {
            const auto [at, isNew] = merged.emplace(file, mark);
            if (!isNew && (over == Over::All || (over == Over::Own && (at->second.by.empty() || at->second.by == format)))) {
                const std::string by = mark.by.empty() ? at->second.by : mark.by;
                at->second = mark;
                at->second.by = by;
            } else if (!isNew && at->second.by.empty() && sameMark(at->second, mark)) {
                at->second.by = mark.by;  // the same file, and now a page shows it
            }
        }
        have = std::make_shared<const ReadMarks>(std::move(merged));
    }

    std::mutex m_mutex;
    std::map<std::string, std::shared_ptr<const ReadMarks>> m_sticks;  // normalizedPathKey(root) ->
    std::map<std::string, int> m_pages;                                // the same
};

}  // namespace seabass::gui
