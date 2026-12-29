// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "application/ports/cancellation_token.hpp"
#include "infrastructure/database_read_copy.hpp"
#include "infrastructure/file_holders.hpp"
#include "infrastructure/hashing/sha256.hpp"
#include "infrastructure/paths/file_times.hpp"
#include "infrastructure/paths/shared_read_stream.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/unreadable_for_testing.hpp"

namespace seabass::infrastructure
{

// The catalog databases of a stick as they are now, to tell whether
// anything wrote them between two moments: a task that waited for its
// pulled stick takes them before the wait and compares after the same
// stick came back (#229). StickDatabaseStamp for each, the one the read
// copies are checked with: size, time and header of the database, its
// -wal and its -journal (the change counter, the WAL's salts and size).
//
// rekordbox's export.pdb and exportExt.pdb, OneLibrary's exportLibrary.db
// and every database in Engine's Database2; and `files`, the analysis
// files the task itself is about to write (a player writes memory cues
// into them without touching export.pdb), by their whole content's hash,
// as a player may rewrite one in place to the same size and any time.
// Up to WholeFileStampBudget bytes of them: past that (Analyse again of
// a whole playlist names thousands) by size and time alone, as hashing
// them would add seconds to every such save. Not every analysis file on
// the stick: that is thousands of reads.
//
// One gap the database stamp leaves: a writer that commits in WAL mode
// without touching page 1, checkpoints, and deletes its -wal leaves the
// header and the -wal as they were, and only a size or a time (two
// seconds on FAT) may tell. The players write m.db in rollback mode,
// where every commit bumps the change counter in the header.
//
// Keyed by path, a file that is not there stamped as absent: one that
// appears or goes counts as a change.
using StickCatalogStamps = std::map<std::string, StickDatabaseStamp>;

inline std::vector<std::filesystem::path> stickCatalogFiles(const std::string &rekordboxPath,
                                                            const std::string &enginePath)
{
    namespace fs = std::filesystem;
    std::vector<fs::path> files;
    if (!rekordboxPath.empty()) {
        const fs::path dir = pathFromUtf8(rekordboxPath) / "rekordbox";
        for (const char *name : {"export.pdb", "exportExt.pdb", "exportLibrary.db"}) {
            files.push_back(dir / name);
        }
    }
    if (!enginePath.empty()) {
        const fs::path dir = pathFromUtf8(enginePath) / "Database2";
        std::error_code ec;
        for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
            std::error_code typeEc;
            if (it->path().extension() == ".db" && it->is_regular_file(typeEc)) {
                files.push_back(it->path());
            }
        }
    }
    std::sort(files.begin(), files.end());
    return files;
}

// The cost: a save that names analysis files reads and hashes up to this
// much of them before it waits, every save, pulled stick or not (on a
// USB 2 stick about a second for the whole budget; a cue edit names one
// track's two or three files, a few hundred KB).
inline constexpr std::uintmax_t WholeFileStampBudget = 32u << 20;

// A file stamped by its size, its time and, `hash`, the hash of all it
// holds, for the analysis files. One that cannot be opened or read whole
// has a stamp no other one equals (File::headRead); what is to count as
// changed then is the caller's to say (Unread). Nor has one that `stop`
// ended half way, which the caller looks at.
inline StickDatabaseStamp stampWholeFile(const std::filesystem::path &file, bool hash,
                                         const application::CancellationToken &stop = application::CancellationToken::none())
{
    StickDatabaseStamp stamp;
    const bool held = hash && unreadableForTesting(pathToUtf8(file));
    stamp.db = StickDatabaseStamp::fileStamp(file, 0);
    if (stamp.db.present && hash) {
        // A piece at a time: a whole m.db is hundreds of MB. Shared for
        // deleting too: the program that has it open may be writing it
        // (#520), and SQLite on Windows fails a write whose journal it
        // can't delete (SharedReadStream).
        SharedReadStream in(file);
        const bool opened = static_cast<bool>(in);
        hashing::Sha256 sha;
        std::vector<char> buffer(1 << 16);
        std::uintmax_t read = 0;
        while (!stop.cancelled() && (in.read(buffer.data(), static_cast<std::streamsize>(buffer.size())) || in.gcount() > 0)) {
            sha.update(std::string_view(buffer.data(), static_cast<std::size_t>(in.gcount())));
            read += static_cast<std::uintmax_t>(in.gcount());
        }
        stamp.db.headRead = opened && !stop.cancelled() && !in.bad() && read == stamp.db.size && !held;
        if (stamp.db.headRead) {
            stamp.db.head = hashing::toHex(sha.finish());
        }
    }
    return stamp;
}

// A database stamped as StickDatabaseStamp::of() does, and by all of its
// content where its time may hide a write (timeMayHideAWrite(), #493) or
// another program has it open (mayTrustTimeOf(), #520). For a
// comparison, `as` was: a hash against first bytes would always differ.
inline StickDatabaseStamp stampCatalog(const std::filesystem::path &file, const StickDatabaseStamp *as = nullptr,
                                       const application::CancellationToken &stop = application::CancellationToken::none())
{
    static const std::string Whole = "whole:";
    StickDatabaseStamp stamp = StickDatabaseStamp::of(file);
    for (const auto &[member, suffix] : {std::pair{&StickDatabaseStamp::db, ""}, std::pair{&StickDatabaseStamp::wal, "-wal"},
                                         std::pair{&StickDatabaseStamp::journal, "-journal"}}) {
        StickDatabaseStamp::File &is = stamp.*member;
        std::filesystem::path path = file;
        path += suffix;
        // Nor while another program has it open (#520): its writes may not
        // move the time until it lets go.
        if (!is.looked || !is.present
            || !(as ? (as->*member).head.starts_with(Whole) : timeMayHideAWrite(is.modified) || !mayTrustTimeOf(pathToUtf8(path)))) {
            continue;
        }
        is = stampWholeFile(path, true, stop).db;
        if (is.headRead) {
            is.head = Whole + is.head;
        }
    }
    return stamp;
}

inline StickCatalogStamps stampStickCatalogs(const std::string &rekordboxPath, const std::string &enginePath,
                                             const std::vector<std::string> &files = {},
                                             const application::CancellationToken &stop = application::CancellationToken::none())
{
    StickCatalogStamps stamps;
    for (const auto &file : stickCatalogFiles(rekordboxPath, enginePath)) {
        stamps.emplace(pathToUtf8(file), stampCatalog(file, nullptr, stop));
    }
    std::uintmax_t bytes = 0;
    for (const std::string &file : files) {
        std::error_code ec;
        const auto size = std::filesystem::file_size(pathFromUtf8(file), ec);
        bytes += ec ? 0 : size;
    }
    const bool hash = bytes <= WholeFileStampBudget;
    for (const std::string &file : files) {
        stamps.emplace(file, stampWholeFile(pathFromUtf8(file), hash));
    }
    return stamps;
}

// What a file counts as that could not be read for one of its two stamps.
enum class Unread {
    Changed,
    // By its size and time: only for a stick that stayed in while the save
    // waited for a program that held the file. Such a file cannot be read
    // before the wait, and every save that waited would be refused (#271).
    BySizeAndTime,
};

// What differs from `before`, for a message: the catalogs by file name,
// in order, then the analysis files among `files` counted ("2 analysis
// files"), as their names (ANLZ0000.EXT) are the same in every folder.
inline std::vector<std::string> stickCatalogsChangedSince(const StickCatalogStamps &before,
                                                          const std::string &rekordboxPath,
                                                          const std::string &enginePath,
                                                          const std::vector<std::string> &files = {},
                                                          Unread unread = Unread::Changed)
{
    StickCatalogStamps now;
    for (const auto &file : stickCatalogFiles(rekordboxPath, enginePath)) {
        const auto then = before.find(pathToUtf8(file));
        now.emplace(pathToUtf8(file), stampCatalog(file, then == before.end() ? nullptr : &then->second));
    }
    // Each file stamped the way it was before: hashed when it was.
    for (const std::string &file : files) {
        const auto then = before.find(file);
        const bool hashed = then != before.end() && !then->second.db.head.empty();
        now.emplace(file, stampWholeFile(pathFromUtf8(file), hashed));
    }
    // A database there before and gone now is stamped absent.
    for (const auto &[path, stamp] : before) {
        if (!now.count(path)) {
            now.emplace(path, StickDatabaseStamp::of(pathFromUtf8(path)));
        }
    }
    std::vector<std::string> changed;
    std::size_t analysisFiles = 0;
    for (const auto &[path, stamp] : now) {
        const auto then = before.find(path);
        const StickDatabaseStamp was = then == before.end() ? StickDatabaseStamp{} : then->second;
        if (!(unread == Unread::BySizeAndTime ? stamp.sameAsFarAsRead(was) : stamp == was)) {
            if (std::find(files.begin(), files.end(), path) != files.end()) {
                ++analysisFiles;
            } else {
                changed.push_back(pathToUtf8(pathFromUtf8(path).filename()));
            }
        }
    }
    if (analysisFiles > 0) {
        changed.push_back(std::to_string(analysisFiles) + (analysisFiles == 1 ? " analysis file" : " analysis files"));
    }
    return changed;
}

}  // namespace seabass::infrastructure
