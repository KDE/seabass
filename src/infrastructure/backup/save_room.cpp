// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/backup/save_room.hpp"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <map>
#include <optional>
#include <set>
#include <system_error>

#include "application/path_key.hpp"
#include "domain/track_import_plan.hpp"
#include "infrastructure/backup/cluster_growth.hpp"
#include "infrastructure/long_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/stick_backup/sqlite_db_set.hpp"

namespace seabass::infrastructure::backup
{

namespace fs = std::filesystem;

namespace
{

// How long OneLibrary's write-ahead log gets. SQLite looks after each commit,
// and folds it from 1000 pages of 4096 bytes on, each with a header of 24
// (SQLCipher's defaults, which nothing here changes); then it is written from
// its start again. The commit that gets it there can bring 64 pages more.
// A new order for a large playlist is one commit too and can bring more: some
// 100 pages at 2000 tracks and 175 at 10000, in a model of the table. That is
// 460 KB over, which the 1 MiB on top of the figure takes. Moving a folder's
// tracks and deleting a playlist are not measured.
constexpr std::uint64_t OneLibraryLogBytes = (1000 + 64) * (4096 + 24);

// How large a save may leave `file`, `now` bytes, none when it is not there
// yet, which `changes` of its changes write. Generous for each, as a save that
// runs out of room is the thing to prevent, but by what a kind of file can
// take on:
// - a database and export.pdb: some pages of 4 KB. A save that adds more has
//   the second share of the largest database (roomToPutBack());
// - an .EXT: the cues of a full track, eight hot and ten memory ones, are
//   56 bytes each in its old lists and 88 in the new ones, which leaves 5 KB
//   for their names;
// - a .DAT: the old lists alone. A .2EX holds no cues, only what follows from
//   the length of the track, as the waveforms of the other two do;
// - any other file, a record of Seabass's: a track's cue origins are 100
//   bytes a cue, a ledger's line is 200. Many tracks share one, so for each
//   change that writes it.
// A new .EXT or .2EX has waveforms of 450 bytes a second, so it is as large as
// the other one of the track, or 256 KB, ten minutes, when neither is there; a
// new .DAT is a third of that.
std::uint64_t sizeAfterSave(const std::string &file, std::optional<std::uint64_t> now, std::uint64_t changes)
{
    constexpr std::uint64_t Kib = 1024;
    const std::size_t dot = file.rfind('.');
    std::string extension = dot == std::string::npos ? std::string() : file.substr(dot);
    std::transform(extension.begin(), extension.end(), extension.begin(),
                   [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
    const std::uint64_t size = now.value_or(0);
    if (extension == ".DB" || extension == ".PDB") {
        return size + 64 * Kib;
    }
    const bool waveforms = extension == ".EXT" || extension == ".2EX";
    if (!now && waveforms) {
        std::error_code ec;
        const std::string other = file.substr(0, dot) + (extension == ".EXT" ? ".2EX" : ".EXT");
        const std::uintmax_t otherSize = fs::file_size(infrastructure::longPathSafe(pathFromUtf8(other)), ec);
        return ec ? 256 * Kib : static_cast<std::uint64_t>(otherSize) + 8 * Kib;
    }
    if (!now && extension == ".DAT") {
        return 85 * Kib;
    }
    if (!now && (extension == ".JPG" || extension == ".JPEG" || extension == ".PNG")) {
        return 64 * Kib;  // a cover
    }
    if (extension == ".EXT") {
        return size + 8 * Kib;
    }
    if (extension == ".DAT" || extension == ".2EX") {
        return size + Kib;
    }
    return size + 2 * Kib * std::max<std::uint64_t>(changes, 2);
}

std::string asciiLower(std::string text)
{
    std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return text;
}

}  // namespace

std::vector<std::string> walSidecarsOf(const std::string &file)
{
    // The same definition of "the database's set" Full Stick Backup
    // uses: the main file plus whichever of -wal / -journal exist.
    //
    // An empty one too. A save that writes the database closes it, and
    // SQLite removes the -wal on that close (the OneLibrary cue writer
    // folds and removes it on purpose); the restore removes every sidecar
    // its archive does not hold. Leaving an empty -wal out of the record
    // made Undo put exportLibrary.db back byte for byte with the -wal
    // rekordbox left beside it gone (rig W10, Round 12). Empty is a state
    // of the stick like any other, and the undo owes it back.
    std::vector<std::string> sidecars;
    const fs::path filePath = pathFromUtf8(file);
    if (filePath.extension() != ".db") {
        return sidecars;
    }
    // Asked with the prefix, since Windows calls a file past MAX_PATH not
    // there; named as the caller names the database.
    const fs::path asked = infrastructure::longPathSafe(filePath);
    for (const fs::path &member : infrastructure::stick_backup::dbSetMembers(asked)) {
        std::error_code ec;
        if (member != asked && fs::is_regular_file(member, ec) && !ec) {
            fs::path sidecar = filePath;
            sidecar += member.native().substr(asked.native().size());
            sidecars.push_back(pathToUtf8(sidecar));
        }
    }
    return sidecars;
}

std::uint64_t bytesOf(const std::vector<std::string> &files)
{
    std::uint64_t bytes = 0;
    for (const std::string &file : files) {
        std::error_code ec;
        const std::uintmax_t size = fs::file_size(infrastructure::longPathSafe(pathFromUtf8(file)), ec);
        bytes += ec ? 0 : static_cast<std::uint64_t>(size);
    }
    return bytes;
}

std::uint64_t roomToPutBack(const std::vector<FileToWrite> &toWrite)
{
    constexpr std::uint64_t Base = 1024 * 1024;
    struct Written
    {
        std::string file;
        std::uint64_t changes = 0;
        bool created = false;
        std::uint64_t adds = 0;
    };
    std::map<std::string, Written> files;
    for (const FileToWrite &target : toWrite) {
        if (!target.file.empty()) {
            Written &written = files[application::normalizedPathKey(target.file)];
            written.file = target.file;
            ++written.changes;
            written.created = written.created || target.created;
            written.adds += target.adds;
        }
    }
    std::uint64_t largest = 0;
    std::uint64_t largestDatabase = 0;
    std::uint64_t log = 0;
    ClusterGrowth growth;
    const std::set<std::string> audio = domain::importableExtensions({"engine"});  // the library that takes the most
    for (const auto &[key, written] : files) {
        std::error_code ec;
        const std::uintmax_t found = fs::file_size(infrastructure::longPathSafe(pathFromUtf8(written.file)), ec);
        if (ec && !written.created) {
            continue;  // not there, and not made either
        }
        if (ec && written.file.rfind('.') != std::string::npos
            && audio.contains(asciiLower(written.file.substr(written.file.rfind('.'))))) {
            continue;  // an import counts what it copies, which may be on the stick already
        }
        const std::uint64_t size = ec ? 0 : static_cast<std::uint64_t>(found);
        largest = std::max(largest, size);
        if (written.file.ends_with(".db") || written.file.ends_with(".pdb")) {
            largestDatabase = std::max(largestDatabase, size);
        }
        if (!ec && asciiLower(written.file).ends_with("exportlibrary.db")) {
            log = OneLibraryLogBytes;
        }
        // A -wal or -journal that is there: the first write folds it in and
        // removes it, and it goes back whole.
        for (const std::string &sidecar : walSidecarsOf(written.file)) {
            std::error_code sidecarEc;
            const std::uintmax_t bytes = fs::file_size(infrastructure::longPathSafe(pathFromUtf8(sidecar)), sidecarEc);
            if (!sidecarEc) {
                largest = std::max(largest, static_cast<std::uint64_t>(bytes));
                growth.add(0, bytes);
            }
        }
        growth.add(size, sizeAfterSave(written.file, ec ? std::nullopt : std::optional<std::uint64_t>(size), written.changes)
                             + written.adds);
    }
    return largestDatabase == 0 ? 0 : std::max(largestDatabase, log) + largest + growth.bytes() + Base;
}

std::uint64_t roomToSave(const std::vector<FileToWrite> &toWrite)
{
    std::map<std::string, std::string> copied;
    for (const FileToWrite &target : toWrite) {
        copied[application::normalizedPathKey(target.file)] = target.file;
        for (const std::string &sidecar : walSidecarsOf(target.file)) {
            copied[application::normalizedPathKey(sidecar)] = sidecar;
        }
    }
    std::vector<std::string> files;
    for (const auto &[key, file] : copied) {
        files.push_back(file);
    }
    const std::uint64_t back = roomToPutBack(toWrite);
    return back == 0 ? 0 : back + bytesOf(files);
}

std::string roomNeededSentence(std::uint64_t needed, std::uint64_t free)
{
    const auto megabytes = [](std::uint64_t bytes, bool up) {
        constexpr std::uint64_t Tenth = 1024 * 1024 / 10;
        const std::uint64_t tenths = bytes / Tenth + (up ? 1 : 0);
        return std::to_string(tenths / 10) + "." + std::to_string(tenths % 10) + " MB";
    };
    return "This save needs " + megabytes(needed, true)
        + " free, for its backup and to put everything back should a write fail, and " + megabytes(free, false)
        + " is free.";
}

std::string shortOfRoomMessage(std::uint64_t needed, std::uint64_t free, const std::string &again,
                               const std::string &unchanged)
{
    return "Not saved: there is not enough room on the stick. " + roomNeededSentence(needed, free)
        + " " + unchanged + ". Make room on the stick, then " + again + ".";
}

}  // namespace seabass::infrastructure::backup
