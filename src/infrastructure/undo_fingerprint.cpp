// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/undo_fingerprint.hpp"

#include <sqlite3.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <fstream>
#include <string_view>
#include <utility>
#include <vector>

#include "infrastructure/hashing/sha256.hpp"
#include "infrastructure/long_paths.hpp"
#include "infrastructure/paths/absence_check.hpp"
#include "infrastructure/paths/file_times.hpp"
#include "infrastructure/paths/shared_read_stream.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/unreadable_for_testing.hpp"
#include "infrastructure/whole_file.hpp"

namespace seabass::infrastructure
{

namespace
{

namespace fs = std::filesystem;

std::atomic<std::uint64_t> bytesRead{0};

// A database's journal mode and page size, as SQLite says them, asked
// without writing anything beside it. The mode is empty when it is not a
// plain SQLite database (an encrypted one), a WAL one, or SQLite would
// not answer.
struct DatabaseMode
{
    std::string journalMode;
    std::uintmax_t pageSize = 0;
};

// `file` as Seabass names it, `safe` with longPathSafe()'s prefix.
DatabaseMode askDatabaseMode(const std::filesystem::path &file, const std::filesystem::path &safe)
{
    DatabaseMode mode;
    {
        std::ifstream in(safe, std::ios::binary);
        char magic[16] = {};
        if (!in.read(magic, sizeof magic) || std::string_view(magic, 16) != std::string_view("SQLite format 3\0", 16)) {
            return mode;  // not a database, or an encrypted one
        }
    }
    // Read-only without locks: SQLite writes nothing beside the file then
    // (measured: no -journal, -wal or -shm). It answers "delete" (or the
    // rollback mode it is in) for a rollback database, and will not open a
    // WAL database at all, as WAL needs the -shm: that, and any other
    // failure, leaves the mode unknown and the file read whole. Not
    // "immutable": opened so, SQLite answers "delete" for a WAL database
    // too. Not a plain read-only open: that makes a -wal and a -shm beside
    // a WAL database and leaves them.
    //
    // The plain path, not the prefixed one: a URI cannot carry "\\?\". On
    // Windows past MAX_PATH SQLite may then not open it; the mode is
    // unknown, and the file is read whole, which costs time and decides
    // nothing wrongly.
    std::string generic = pathToGenericUtf8(file);
    if (generic.starts_with("//?/")) {
        generic.erase(0, 4);
    }
    // "file:/C:/..." on Windows, "file:/..." elsewhere.
    std::string uri = generic.starts_with('/') ? "file:" : "file:/";
    for (const char c : generic) {
        // The characters a URI path must not hold as they are.
        if (c == '?' || c == '#' || c == '%') {
            static const char *hex = "0123456789ABCDEF";
            uri += '%';
            uri += hex[(static_cast<unsigned char>(c) >> 4) & 0xF];
            uri += hex[static_cast<unsigned char>(c) & 0xF];
        } else {
            uri += c;
        }
    }
    uri += "?mode=ro&nolock=1";
    sqlite3 *db = nullptr;
    if (sqlite3_open_v2(uri.c_str(), &db, SQLITE_OPEN_READONLY | SQLITE_OPEN_URI, nullptr) == SQLITE_OK) {
        const auto ask = [db](const char *sql) {
            std::string out;
            sqlite3_stmt *statement = nullptr;
            if (sqlite3_prepare_v2(db, sql, -1, &statement, nullptr) == SQLITE_OK && sqlite3_step(statement) == SQLITE_ROW) {
                const unsigned char *text = sqlite3_column_text(statement, 0);
                out = text ? reinterpret_cast<const char *>(text) : "";
            }
            sqlite3_finalize(statement);
            return out;
        };
        mode.journalMode = ask("PRAGMA journal_mode;");
        const std::string pageSize = ask("PRAGMA page_size;");
        try {
            mode.pageSize = pageSize.empty() ? 0 : std::stoull(pageSize);
        } catch (const std::exception &) {
            mode.pageSize = 0;
        }
    }
    sqlite3_close(db);
    return mode;
}

// Hashes [from, from + count) of `in` into `sha`; false if it cannot be
// read so far.
bool hashRange(std::istream &in, std::uintmax_t from, std::uintmax_t count, hashing::Sha256 &sha, bool stickRead)
{
    in.clear();
    in.seekg(static_cast<std::streamoff>(from));
    if (!in) {
        return false;
    }
    std::vector<char> buffer(1 << 16);
    std::uintmax_t read = 0;
    while (read < count) {
        const auto chunk = static_cast<std::streamsize>(std::min<std::uintmax_t>(buffer.size(), count - read));
        in.read(buffer.data(), chunk);
        const auto got = static_cast<std::uintmax_t>(in.gcount());
        if (got == 0) {
            break;
        }
        sha.update(std::string_view(buffer.data(), static_cast<std::size_t>(got)));
        read += got;
        if (stickRead) {
            bytesRead += got;
        }
    }
    return read == count;
}

// SHA-256 of the first `limit` bytes (all with limit 0) of `file`.
std::optional<std::string> hashOf(const fs::path &file, std::uintmax_t limit, std::uintmax_t size)
{
    // Shared for deleting as well: this reads a library another program
    // may be writing, again and again while Seabass waits for it (#520),
    // and an ifstream on Windows would refuse SQLite the delete of its
    // journal, so that program's write would fail (SharedReadStream).
    SharedReadStream in(file);
    if (!in) {
        return std::nullopt;
    }
    hashing::Sha256 sha;
    if (!hashRange(in, 0, limit == 0 ? size : std::min(limit, size), sha, true)) {
        return std::nullopt;
    }
    return hashing::toHex(sha.finish());
}

// `file` with longPathSafe()'s prefix.
std::string companionHash(const fs::path &file, bool &readable)
{
    std::error_code ec;
    // Only a clean "not there" is none; anything else cannot be read.
    if (!existsAsWindowsSaysIt(file, ec) && !ec) {
        return {};
    }
    const auto status = ec ? fs::file_status{} : fs::status(file, ec);
    // A folder or anything else in the log's place is not an empty log (#415).
    if (!ec && status.type() != fs::file_type::regular) {
        readable = false;
        return {};
    }
    const std::uintmax_t size = !ec ? fs::file_size(file, ec) : 0;
    if (ec) {
        readable = false;
        return {};
    }
    if (size == 0) {
        return {};
    }
    auto hash = hashOf(file, 0, size);
    if (const auto &hook = readStopsAtForTesting()) {
        if (const auto stop = hook(pathToUtf8(file)); stop && *stop < size) {
            hash.reset();
        }
    }
    readable = readable && hash.has_value();
    return hash.value_or(std::string());
}

// `file` as Seabass names it: the suffix goes on first, the prefix after.
void companions(const fs::path &file, UndoFingerprint &print)
{
    print.wal = companionHash(longPathSafe(fs::path(file).concat("-wal")), print.readable);
    print.journal = companionHash(longPathSafe(fs::path(file).concat("-journal")), print.readable);
}

std::string lower(std::string text)
{
    for (char &c : text) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return text;
}

bool isLog(const std::string &name)
{
    return name.ends_with("-wal") || name.ends_with("-journal");
}

}  // namespace

bool undoComparesByEnds(const fs::path &file, std::uintmax_t size)
{
    static constexpr std::array<std::string_view, 12> Audio = {".mp3", ".m4a", ".mp4", ".aac",  ".wav", ".wave",
                                                               ".aif", ".aiff", ".aifc", ".flac", ".ogg", ".alac"};
    if (size < 2 * UndoEndsBytes) {
        return false;
    }
    const std::string ext = lower(pathToUtf8(file.extension()));
    return std::find(Audio.begin(), Audio.end(), ext) != Audio.end();
}

bool undoReadsBack(const fs::path &file)
{
    const std::string name = lower(pathToUtf8(file.filename()));
    if (name.ends_with(".db") || isLog(name)) {
        return true;
    }
    std::ifstream in(longPathSafe(file), std::ios::binary);
    char magic[16] = {};
    return in.read(magic, sizeof magic) && std::string_view(magic, 16) == std::string_view("SQLite format 3\0", 16);
}

std::string undoEndsHashOf(std::string_view data)
{
    hashing::Sha256 sha;
    if (data.size() < 2 * UndoEndsBytes) {
        sha.update(data);
    } else {
        sha.update(data.substr(0, UndoEndsBytes));
        sha.update(data.substr(data.size() - UndoEndsBytes));
    }
    return hashing::toHex(sha.finish());
}

std::optional<std::string> undoEndsHashOfFile(const fs::path &file, std::uintmax_t size, bool stickRead)
{
    std::ifstream in(longPathSafe(file), std::ios::binary);
    if (!in) {
        return std::nullopt;
    }
    hashing::Sha256 sha;
    const bool ok = size < 2 * UndoEndsBytes
        ? hashRange(in, 0, size, sha, stickRead)
        : hashRange(in, 0, UndoEndsBytes, sha, stickRead) && hashRange(in, size - UndoEndsBytes, UndoEndsBytes, sha, stickRead);
    if (!ok) {
        return std::nullopt;
    }
    return hashing::toHex(sha.finish());
}

UndoFingerprint undoFingerprintOf(const fs::path &file)
{
    UndoFingerprint print;
    const fs::path safe = longPathSafe(file);
    std::error_code ec;
    // Only a clean "not there" is absent: an error (a failing stick, a
    // refused folder, a file Windows will not show) is one that cannot be
    // read, which refuses and keeps the offer.
    const bool there = existsAsWindowsSaysIt(safe, ec);
    const fs::file_status status = there && !ec ? fs::status(safe, ec) : fs::file_status{};
    if (ec) {
        print.readable = false;
        return print;
    }
    print.present = there && status.type() == fs::file_type::regular;
    if (print.present) {
        print.size = fs::file_size(safe, ec);
        print.modified = lastWriteTime(safe, ec);
        if (ec) {
            print.readable = false;
            return print;
        }
        // An empty log is none: a program that only reads a WAL database
        // may leave an empty -wal (Seabass's own reading does), and the
        // companion hashes below read it so too.
        if (print.size == 0 && isLog(pathToUtf8(file.filename()))) {
            print.present = false;
            print.size = 0;
            print.modified = {};
            companions(file, print);
            return print;
        }
        std::optional<std::string> hash;
        if (undoComparesByEnds(file, print.size)) {
            print.kind = UndoFingerprintKind::Ends;
            hash = undoEndsHashOfFile(file, print.size, true);
        } else {
            const DatabaseMode mode = askDatabaseMode(file, safe);
            const std::string journalMode = lower(mode.journalMode);
            const bool firstPage = !journalMode.empty() && journalMode != "wal" && mode.pageSize > 0;
            print.kind = firstPage ? UndoFingerprintKind::FirstPage : UndoFingerprintKind::Whole;
            hash = hashOf(safe, firstPage ? mode.pageSize : 0, print.size);
            // For tests: only of a first page, which nothing reads but this.
            if (const auto &hook = readStopsAtForTesting(); hook && firstPage) {
                if (const auto stop = hook(pathToUtf8(file)); stop && *stop < mode.pageSize) {
                    hash.reset();
                }
            }
        }
        print.readable = hash.has_value() && !unreadableForTesting(pathToUtf8(file));
        print.content = hash.value_or(std::string());
    }
    // An -wal or -journal beside it, a database's or one that appeared.
    companions(file, print);
    return print;
}

UndoFingerprint undoFingerprintOfWritten(const fs::path &file, std::uintmax_t size, fs::file_time_type modified,
                                         const std::string &whole, const std::string &ends)
{
    UndoFingerprint print;
    print.present = true;
    print.size = size;
    print.modified = modified;
    if (undoComparesByEnds(file, size)) {
        print.kind = UndoFingerprintKind::Ends;
        print.whole = whole;
        if (!ends.empty()) {
            print.content = ends;
        } else {
            // Written without its ends noted: those two MB read back.
            const auto read = undoEndsHashOfFile(file, size, true);
            print.readable = read.has_value();
            print.content = read.value_or(std::string());
        }
    } else {
        print.content = whole;
        print.readable = !whole.empty();
    }
    companions(file, print);
    return print;
}

UndoFingerprint undoFingerprintUnknown()
{
    UndoFingerprint print;
    print.readable = false;
    return print;
}

bool onlyAZoneShift(fs::file_time_type a, fs::file_time_type b)
{
    using namespace std::chrono;
    using Ticks = fs::file_time_type::duration;
    const Ticks quarter = duration_cast<Ticks>(minutes(15));
    const Ticks before = std::min(a, b).time_since_epoch();
    const Ticks after = std::max(a, b).time_since_epoch();
    Ticks off = (after - before) % quarter;
    if (off == Ticks::zero()) {
        return true;
    }
    // Not whole quarters apart: one is then the other as a stick keeps it,
    // rounded down (Linux) or up (Windows) to its step. Two times that both
    // keep to that step are not: they are two writes (#491).
    if (off > quarter / 2) {
        off = quarter - off;
    }
    const auto keepsTo = [&](Ticks step) {
        return std::pair{a.time_since_epoch() % step == Ticks::zero(), b.time_since_epoch() % step == Ticks::zero()};
    };
    // The step, and what the finer of the two must not keep to: a time of
    // an odd second comes from a stick with steps of one.
    const Ticks centi = duration_cast<Ticks>(milliseconds(10));
    const Ticks second = duration_cast<Ticks>(seconds(1));
    for (const auto &[step, finer] : {std::pair{centi, centi}, std::pair{second, second}, std::pair{second * 2, second}}) {
        const auto [aKept, bKept] = keepsTo(step);
        const auto [aCoarse, bCoarse] = keepsTo(finer);
        if (off < step && ((aKept && !bCoarse) || (bKept && !aCoarse))) {
            return true;
        }
    }
    return false;
}

UndoFingerprintVerdict compareUndoFingerprintWithFile(const UndoFingerprint &after, const fs::path &file,
                                                      std::optional<std::string> *whole)
{
    using V = UndoFingerprintVerdict;
    const UndoFingerprint now = undoFingerprintOf(file);
    if (!now.readable) {
        return V::Unreadable;
    }
    if (after.changedSince) {
        return V::Changed;
    }
    if (!after.readable) {
        return V::CannotTell;
    }
    if (after.present != now.present || after.wal != now.wal || after.journal != now.journal) {
        return V::Changed;
    }
    if (!now.present) {
        return V::Same;
    }
    if (after.size != now.size || after.kind != now.kind || after.content != now.content) {
        return V::Changed;
    }
    const bool sameTime = after.modified == now.modified;
    switch (now.kind) {
    case UndoFingerprintKind::Whole:
        return V::Same;
    case UndoFingerprintKind::FirstPage:
        return sameTime || onlyAZoneShift(after.modified, now.modified) ? V::Same : V::CannotTell;
    case UndoFingerprintKind::Ends: {
        // A time in finer steps than any stick keeps is that very write's.
        // One a stick rounded may be another's too, however long ago: a song
        // put back in the step of the save before it (#491).
        const bool rounded = now.modified.time_since_epoch() % std::chrono::milliseconds(10) == fs::file_time_type::duration::zero();
        if (sameTime && (!rounded || after.whole.empty())) {
            return V::Same;
        }
        // Only the whole file tells, if its hash was kept.
        if (after.whole.empty()) {
            return V::CannotTell;
        }
        std::optional<std::string> here;
        std::optional<std::string> &read = whole ? *whole : here;
        if (!read) {
            read = hashOf(longPathSafe(file), 0, now.size);
        }
        if (!read) {
            return V::Unreadable;
        }
        return *read == after.whole ? V::Same : V::Changed;
    }
    }
    return V::CannotTell;
}

std::optional<std::string> undoWholeHashOfFile(const fs::path &file)
{
    const fs::path safe = longPathSafe(file);
    std::error_code ec;
    const std::uintmax_t size = fs::file_size(safe, ec);
    if (ec || unreadableForTesting(pathToUtf8(file))) {
        return std::nullopt;
    }
    if (const auto &hook = readStopsAtForTesting()) {
        if (const auto stop = hook(pathToUtf8(file)); stop && *stop < size) {
            return std::nullopt;
        }
    }
    return hashOf(safe, 0, size);
}

std::uint64_t undoFingerprintBytesRead()
{
    return bytesRead.load();
}

}  // namespace seabass::infrastructure
