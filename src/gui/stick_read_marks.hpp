// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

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
};
// By path under the stick's root, so the stick may come back elsewhere.
using ReadMarks = std::map<std::string, ReadMark>;

inline ReadMark readMarkOf(const std::filesystem::path &file, bool database)
{
    std::error_code ec;
    ReadMark mark;
    mark.size = std::filesystem::file_size(file, ec);
    if (ec) {
        return {};
    }
    mark.written = std::filesystem::last_write_time(file, ec);
    const std::string name = pathToUtf8(file.filename());
    // An empty log beside a database holds nothing: opening one to read it
    // may leave it there or take it away.
    if (mark.size == 0 && (name.ends_with("-wal") || name.ends_with("-journal"))) {
        return {};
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
        now.emplace(file, readMarkOf(stickRoot / pathFromUtf8(file), isDatabaseMark(file)));
    }
    return now;
}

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
inline StickChange changeSince(const ReadMarks &before, const std::filesystem::path &stickRoot)
{
    const ReadMarks now = marksNow(before, stickRoot);
    if (!anyDatabaseThere(now)) {
        return {};
    }
    StickChange change;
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

    // A read was handed out: its files count as they were for it. With
    // more than one page open the older marks stand, as the page
    // underneath still shows what it read.
    void publish(const std::string &stickRoot, const ReadMarks &read)
    {
        if (!NotForAPage::active()) {
            merge(stickRoot, read, pagesOn(stickRoot) <= 1);
        }
    }
    // Seabass saved: the files count as it left them.
    void saved(const std::string &stickRoot, const ReadMarks &left)
    {
        merge(stickRoot, left, true);
    }
    // How many pages have the stick's edit session open.
    void setPages(const std::string &stickRoot, int pages)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_pages[application::normalizedPathKey(stickRoot)] = pages;
    }
    // Marks of an earlier read, only for files no read since has marked.
    void putBack(const std::string &stickRoot, const ReadMarks &earlier)
    {
        merge(stickRoot, earlier, false);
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

    void merge(const std::string &stickRoot, const ReadMarks &added, bool over)
    {
        if (added.empty()) {
            return;
        }
        std::lock_guard<std::mutex> lock(m_mutex);
        std::shared_ptr<const ReadMarks> &have = m_sticks[application::normalizedPathKey(stickRoot)];
        ReadMarks merged = have ? *have : ReadMarks();
        for (const auto &[file, mark] : added) {
            if (over) {
                merged.insert_or_assign(file, mark);
            } else {
                merged.emplace(file, mark);
            }
        }
        have = std::make_shared<const ReadMarks>(std::move(merged));
    }

    std::mutex m_mutex;
    std::map<std::string, std::shared_ptr<const ReadMarks>> m_sticks;  // normalizedPathKey(root) ->
    std::map<std::string, int> m_pages;                                // the same
};

}  // namespace seabass::gui
