// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include "infrastructure/hashing/sha256.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/unreadable_for_testing.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

// What a file the last save wrote looked like when that save ended, so
// Undo Last Save puts nothing back over work done on the stick since
// (#413): a player that played from it (it writes play history into the
// library), rekordbox, another program. Taken at the end of a finished
// save, under its lock, and compared under the undo's lock before it
// writes anything.
//
// A file is compared by its content, never by being "newer": an XDJ-RX2
// stamps the files it writes 2017-01-01, older than the save.
// - Every file whole, by a SHA-256 of all it holds.
// - Except a SQLite database in rollback mode (Engine's m.db): it can be
//   hundreds of MB, and a save that changed one cue wrote a few pages of
//   it in place, so reading it back whole would add seconds to the end of
//   every save on a USB 2 stick. Its first page is taken raw instead (the
//   header, whose change counter every commit of every writer raises in
//   rollback mode, and the root page) with its size; the time then has to
//   fit too (fits()). The one thing left open: a program that put back an
//   older copy and committed on top of it until the first page, the size
//   and a time within FAT's two seconds of a whole quarter hour shift
//   all match what the save left, while other pages differ.
// - A database in WAL mode (OneLibrary's exportLibrary.db) is read whole:
//   its commits sit in the -wal and its first page says nothing of them.
//   So is an encrypted one, whose mode cannot be asked without its key.
// - Beside a database, its -wal and -journal by their whole content (an
//   empty or absent one is the same). The -shm is a lock index, not
//   content.
namespace seabass::infrastructure
{

struct UndoFingerprint
{
    bool present = false;
    // False when the file could not be read whole: such a fingerprint is
    // never the same as another.
    bool readable = true;
    bool firstPageOnly = false;
    std::uintmax_t size = 0;
    std::filesystem::file_time_type modified{};
    std::string content;  // hex SHA-256 of the whole file, or of its first page
    std::string wal;      // hex SHA-256 of a non-empty -wal, else empty
    std::string journal;  // the same for the -journal
};

namespace undo_fingerprint_detail
{

// SHA-256 of the first `limit` bytes (all with limit 0) of `file`, or
// nothing when it cannot be read that far.
inline std::optional<std::string> hashOf(const std::filesystem::path &file, std::uintmax_t limit, std::uintmax_t size)
{
    std::ifstream in(file, std::ios::binary);
    if (!in) {
        return std::nullopt;
    }
    const std::uintmax_t want = limit == 0 ? size : std::min(limit, size);
    hashing::Sha256 sha;
    std::vector<char> buffer(1 << 16);
    std::uintmax_t read = 0;
    while (read < want) {
        const auto chunk = static_cast<std::streamsize>(std::min<std::uintmax_t>(buffer.size(), want - read));
        if (!in.read(buffer.data(), chunk) && in.gcount() == 0) {
            break;
        }
        sha.update(std::string_view(buffer.data(), static_cast<std::size_t>(in.gcount())));
        read += static_cast<std::uintmax_t>(in.gcount());
    }
    if (read != want) {
        return std::nullopt;
    }
    return hashing::toHex(sha.finish());
}

// A plain SQLite database's journal mode and page size, as SQLite says
// them, asked without writing anything beside it. Empty mode: not a
// plain database, a WAL one, or one SQLite would not answer for.
// Empty mode when it is not a plain SQLite database or cannot be asked.
struct DatabaseMode
{
    std::string journalMode;
    std::uintmax_t pageSize = 0;
};
DatabaseMode askDatabaseMode(const std::filesystem::path &file);

inline std::string companionHash(const std::filesystem::path &file, bool &readable)
{
    std::error_code ec;
    const auto status = std::filesystem::status(file, ec);
    if (status.type() == std::filesystem::file_type::not_found) {
        return {};
    }
    const std::uintmax_t size = !ec && status.type() == std::filesystem::file_type::regular
        ? std::filesystem::file_size(file, ec)
        : 0;
    if (ec) {
        readable = false;
        return {};
    }
    if (size == 0) {
        return {};
    }
    const auto hash = hashOf(file, 0, size);
    readable = readable && hash.has_value();
    return hash.value_or(std::string());
}

}  // namespace undo_fingerprint_detail

inline UndoFingerprint undoFingerprintOf(const std::filesystem::path &file)
{
    namespace fs = std::filesystem;
    using namespace undo_fingerprint_detail;
    UndoFingerprint print;
    std::error_code ec;
    const fs::file_status status = fs::status(file, ec);
    if (ec && status.type() != fs::file_type::not_found) {
        print.readable = false;
        return print;
    }
    print.present = status.type() == fs::file_type::regular;
    if (print.present) {
        print.size = fs::file_size(file, ec);
        print.modified = fs::last_write_time(file, ec);
        if (ec) {
            print.readable = false;
            return print;
        }
        // An empty log is none: a program that only reads a WAL database
        // may leave an empty -wal (Seabass's own reading does), and the
        // companion hashes below read it so too.
        const std::string name = pathToUtf8(file.filename());
        if (print.size == 0 && (name.ends_with("-wal") || name.ends_with("-journal"))) {
            print.present = false;
            print.size = 0;
            print.modified = {};
            print.wal = companionHash(fs::path(file).concat("-wal"), print.readable);
            print.journal = companionHash(fs::path(file).concat("-journal"), print.readable);
            return print;
        }
        const DatabaseMode mode = askDatabaseMode(file);
        std::string journalMode = mode.journalMode;
        for (char &c : journalMode) {
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        }
        print.firstPageOnly = !journalMode.empty() && journalMode != "wal" && mode.pageSize > 0;
        const auto hash = hashOf(file, print.firstPageOnly ? mode.pageSize : 0, print.size);
        print.readable = hash.has_value() && !unreadableForTesting(pathToUtf8(file));
        print.content = hash.value_or(std::string());
    }
    // An -wal or -journal beside it, a database's or one that appeared.
    print.wal = companionHash(fs::path(file).concat("-wal"), print.readable);
    print.journal = companionHash(fs::path(file).concat("-journal"), print.readable);
    return print;
}

enum class UndoFingerprintVerdict {
    Same,
    Changed,
    // Content as far as compared the same, the time moved by other than a
    // time zone or summer time shift: a database read only by its first
    // page cannot be told apart from one changed further in.
    CannotTell,
    // The file is there and could not be read whole.
    Unreadable,
};

// Whether a time moved only as FAT moves it across time zones or summer
// time: whole quarter hours, within FAT's two-second steps.
inline bool onlyAZoneShift(std::filesystem::file_time_type a, std::filesystem::file_time_type b)
{
    using namespace std::chrono;
    const auto apart = duration_cast<milliseconds>(a > b ? a - b : b - a).count();
    const long long quarter = 15LL * 60 * 1000;
    const long long off = apart % quarter;
    return std::min(off, quarter - off) <= 2000;
}

inline UndoFingerprintVerdict compareUndoFingerprints(const UndoFingerprint &after, const UndoFingerprint &now)
{
    if (!now.readable) {
        return now.present || !now.wal.empty() || !now.journal.empty() ? UndoFingerprintVerdict::Unreadable
                                                                       : UndoFingerprintVerdict::Changed;
    }
    if (!after.readable) {
        return UndoFingerprintVerdict::CannotTell;
    }
    if (after.present != now.present || after.wal != now.wal || after.journal != now.journal) {
        return UndoFingerprintVerdict::Changed;
    }
    if (!now.present) {
        return UndoFingerprintVerdict::Same;
    }
    if (after.size != now.size || after.firstPageOnly != now.firstPageOnly || after.content != now.content) {
        return UndoFingerprintVerdict::Changed;
    }
    if (!now.firstPageOnly || after.modified == now.modified || onlyAZoneShift(after.modified, now.modified)) {
        return UndoFingerprintVerdict::Same;
    }
    return UndoFingerprintVerdict::CannotTell;
}

}  // namespace seabass::infrastructure
