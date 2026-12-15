// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <filesystem>
#include <map>
#include <optional>
#include <string>

#include "musicanalyze/experimental/mix.hpp"

namespace seabass::infrastructure::local
{

// A stick-local record of each file's mix measures (musicanalyze/experimental/mix.hpp:
// the kick's lag and the groove picture), so a track is decoded for them
// once per stick rather than every time Matching asks. JSON Lines at
// "<stickRoot>/Seabass/caches/mix.jsonl", same shape and same place as
// the duration and silence caches, one flat object a file:
//
//   {"bar":"0","beat":"468.75","error":"","groove":"0.00118 0.002 ...",
//    "lag":"41.27","lowend":"52.6","mtime":"1710000000",
//    "nobody":"0.04","offset":"-0.5","onbeat":"2.13","onset":"24.1",
//    "path":"Contents/a/b.mp3","revision":"5","size":"22545278",
//    "spread":"3.4","steady":"1"}
//
// The groove is the five bands' 96 steps one after the other, each
// rounded to 5 decimals; onbeat (the grid's on-beat ratio) to every digit
// a double holds. A file that could not be measured keeps its error and
// nothing else ("too short", "too long"), or its error and the on-beat
// ratio ("grid does not fit"), so it is not decoded again and again; a
// file that could not be decoded at all is not written (that is about
// the moment, not the file).
//
// Paths are relative to the stick root, so a cache written on Linux
// under /media/me/STICK still reads on Windows under H:\, and are
// compared as path keys (application::normalizedPathKey). An entry is
// trusted only while the file's size and mtime (as Unix time) both still
// match and it was measured under the linked library's mix revision
// (musicanalyze::experimental::mixRevision()). A save drops the entries of files that have gone. Values of a groove read
// back are brought into 0 to 1; an entry with another value outside what
// a measure gives (a lag past 100 ms, say) is not trusted; a file over
// 64 MB is not read.
//
// Copyable: a snapshot taken under its owner's lock can be saved outside
// it.
class MixCache
{
public:
    // A missing, unreadable or malformed file is an empty cache.
    explicit MixCache(std::string stickRoot);

    // The measures of an absolute path under the stick root, or nullopt
    // when absent, stale (size or mtime changed) or measured under
    // another revision.
    std::optional<musicanalyze::experimental::MixMeasures> lookup(const std::string &absoluteFilePath) const;

    // A file's size and mtime (as Unix time), or none where it cannot be
    // read.
    struct Stamp
    {
        long long sizeBytes = 0;
        long long mtimeSeconds = 0;
        bool operator==(const Stamp &) const = default;
    };
    static std::optional<Stamp> stampOf(const std::string &absoluteFilePath);

    // Records the measures, with the file's size and mtime as they are
    // now. Nothing is written to disk until save().
    void store(const std::string &absoluteFilePath, const musicanalyze::experimental::MixMeasures &measures);
    // The same with the stamp the file had when it was measured: taken
    // before it was decoded, so a file changed meanwhile is not stored as
    // the new one.
    void store(const std::string &absoluteFilePath, const musicanalyze::experimental::MixMeasures &measures, const Stamp &stamp);

    bool dirty() const { return m_dirty; }

    // Writes the cache back atomically, first dropping the entries of
    // files that have cleanly gone. False when the stick is read-only or
    // the write fails.
    bool save();

    // How many entries are held, loaded or stored.
    std::size_t size() const { return m_entries.size(); }

    // The line an entry is written as, and read back from (for the test).
    static std::string lineFor(const std::string &relativePath, long long sizeBytes, long long mtimeSeconds,
                               const musicanalyze::experimental::MixMeasures &measures);

private:
    struct Entry
    {
        musicanalyze::experimental::MixMeasures measures;
        long long sizeBytes = 0;
        long long mtimeSeconds = 0;
        // The path below the stick root as written, to find the file by.
        std::string spelled;
    };
    struct Place
    {
        std::string key;
        std::string spelled;
    };

    // Empty when the path is not under the stick root.
    Place placeOf(const std::string &absoluteFilePath) const;

    std::string m_stickRoot;
    std::filesystem::path m_cachePath;
    std::map<std::string, Entry> m_entries;
    bool m_dirty = false;
};

}  // namespace seabass::infrastructure::local
