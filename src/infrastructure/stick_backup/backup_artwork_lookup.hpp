// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstddef>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "infrastructure/stale_leftovers.hpp"

namespace seabass::infrastructure::stick_backup
{

// Lifts a lost Engine artwork file out of this computer's stick backups.
//
// Engine names an artwork file after the hash of its own bytes, so a name
// is a checksum: a file found under that name in any backup is provably
// the image the database is asking for, whichever stick the backup was
// made from. That makes this an exact source rather than a guess -- worth
// reaching for when neither the stick's rekordbox art nor the track's own
// tags still have a copy.
//
// Opens an archive only when something is actually asked for, since a
// scan of a healthy library asks nothing.
class BackupArtworkLookup
{
public:
    // `archives` in the order to ask them, closest first.
    explicit BackupArtworkLookup(std::vector<std::filesystem::path> archives);
    ~BackupArtworkLookup();
    BackupArtworkLookup(const BackupArtworkLookup &) = delete;
    BackupArtworkLookup &operator=(const BackupArtworkLookup &) = delete;

    // `name` is the artwork file's base name, i.e. what artworkFileName()
    // spells from the row's hash, without an extension. Returns the image
    // bytes, or empty when no backup holds it.
    std::string find(const std::string &name);

    // Whether find() would return something. Same cost: the bytes are
    // kept (up to FoundBytesKept in all; past that, where they were), so
    // asking and then taking them searches the archives once.
    bool has(const std::string &name);

    // The other way round, for a row that has lost even its hash: find
    // the same audio file in a backed-up library and take whatever cover
    // that library holds for it. `trackPath` is the file's path inside
    // the archive, i.e. relative to the stick root ("Contents/x.mp3").
    //
    // This is the last resort it sounds like: it costs reading a backup's
    // whole Engine database out of the archive, and the art it finds is
    // another library's idea of this track's cover rather than a checksum
    // match. Only asked when nothing closer has an answer.
    //
    // Each database is extracted at most once, however many tracks are
    // asked for, and gone again before the next one: what it says about
    // covers is kept in a small index on disk. Both under the app data
    // directory, never the system temporary folder, which on Linux is
    // usually RAM (#228).
    std::string findForTrack(const std::string &trackPath);

    // The stick backups that could not be searched, with the reason for
    // each: "STICK.zip: not enough free space ...". A file that is not
    // recognisable as one of Seabass's backups is only logged. An empty answer from the
    // finds above is "no backup has it" only while this is empty.
    const std::map<std::string, std::string> &notSearched() const { return m_notSearched; }

    static constexpr std::size_t FoundBytesKept = 32u << 20;

private:
    class Index;

    // Where find() found a name; no archive: nowhere.
    struct Found
    {
        std::optional<std::size_t> archive;
        std::string bytes;  // empty when over FoundBytesKept: read again
    };

    void readLibraryOf(std::size_t archive);
    std::string readArtworkFile(std::size_t archive, const std::string &name);
    void noteNotSearched(std::size_t archive, const std::string &reason);

    std::vector<std::filesystem::path> m_archives;
    std::size_t m_librariesRead = 0;  // of the first so many archives, tried once each
    std::unique_ptr<Index> m_index;
    std::map<std::string, Found> m_found;
    std::size_t m_foundBytes = 0;
    std::map<std::string, std::string> m_notSearched;
    std::set<std::size_t> m_noted;  // archives noteNotSearched() has had
};

// Free space an extract asks for beyond twice the database's size.
inline constexpr std::uint64_t RescueSpaceMargin = 8u << 20;

// Where the lookups keep their extracts and indexes: a folder each, named
// "rescue-<pid>-<start id>-<serial>".
std::filesystem::path rescueFolder();

// Removes the folders in rescueFolder() whose process is gone. Anything
// not named as above is left alone. Called once at startup.
void sweepStaleRescueFolders(const LeftoverRemover &remove = removeWholeTree) noexcept;

// Called for each piece of a database about to be written to `file`, and
// once more with `complete` set while the whole extract is on disk.
struct RescueExtractStep
{
    const std::filesystem::path &archive;
    const std::filesystem::path &file;
    std::size_t pieceBytes = 0;
    bool complete = false;
};
std::function<void(const RescueExtractStep &)> &rescueExtractHookForTesting();

}  // namespace seabass::infrastructure::stick_backup
