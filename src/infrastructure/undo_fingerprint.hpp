// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

// What a file the last save wrote looked like when that save ended, so
// Undo Last Save puts nothing back over work done on the stick since
// (#413): a player that played from it (it writes play history into the
// library), rekordbox, another program. Taken at the end of a finished
// save, under its lock, and compared under the undo's lock before it
// writes anything.
//
// A file is compared by its content, never by being "newer": an XDJ-RX2
// stamps the files it writes 2017-01-01, older than the save.
// - What the save wrote through Seabass's own writers is fingerprinted
//   from the bytes it wrote, as it wrote them (undoFingerprintOfWritten()):
//   nothing is read back at the end of the save. The undo reads it whole.
// - Except an audio file of 2 MB or more: by its size, its first and last
//   MB (where the tags are) and its time, with the hash of the whole file
//   kept from the copy. It is read whole at the undo and compared with
//   that hash when the time moved, or is one a stick rounded (to 10 ms or
//   more), which two writes may share; one the save only moved, which
//   never went through Seabass's hands, has no such hash and cannot be
//   told then.
// - A database is read back (undoFingerprintOf()): its writers write it
//   in place. In rollback mode (Engine's m.db), as SQLite says, only its
//   first page, raw, with its size: the header, whose change counter
//   every commit of every writer raises, and the root page. The time then
//   has to fit too. The one thing left open: a program that put back an
//   older copy and committed on top of it until the first page, the size
//   and a time within FAT's two seconds of a whole quarter hour shift all
//   match what the save left, while other pages differ.
// - A database in WAL mode, or an encrypted one (OneLibrary's
//   exportLibrary.db), whose mode cannot be asked without its key, is read
//   back whole: its commits sit in the -wal, and its first page says
//   nothing of them.
// - Beside a database, its -wal and -journal by their whole content (an
//   empty or absent one is the same). The -shm is a lock index, not
//   content.
namespace seabass::infrastructure
{

enum class UndoFingerprintKind {
    Whole,      // `content` is the hash of the whole file
    FirstPage,  // `content` is the hash of a rollback database's first page
    Ends,       // `content` is the hash of an audio file's first and last MB
};

struct UndoFingerprint
{
    bool present = false;
    // False when the file could not be read, or nothing vouches for it:
    // such a fingerprint is never the same as another.
    bool readable = true;
    UndoFingerprintKind kind = UndoFingerprintKind::Whole;
    std::uintmax_t size = 0;
    // Marked as changed since the save for good: a file a resumed save
    // (Carry On) found changed before it wrote it (#413). Always Changed.
    bool changedSince = false;
    // Unknown for good: a file a resumed save could not read or tell about
    // before it wrote it (#413). Never readable, so always CannotTell, and
    // no later write of Seabass's proves it.
    bool unknownSince = false;
    // Changed by another program while the save that wrote it waited
    // (#514), and marked changedSince as well: the person was told so, and
    // that Undo Last Save takes that program's work with it, so the undo
    // asks before it does rather than refuses.
    bool changedDuringSave = false;
    std::filesystem::file_time_type modified{};
    std::string content;
    // Ends: the hash of the whole file, kept from the copy; empty when the
    // save never had its bytes (it only moved it).
    std::string whole;
    std::string wal;      // hex SHA-256 of a non-empty -wal, else empty
    std::string journal;  // the same for the -journal
};

// What an audio file is compared by: its first and last this many bytes.
inline constexpr std::uintmax_t UndoEndsBytes = std::uintmax_t{1} << 20;

// An audio file of at least two UndoEndsBytes, compared by its ends.
bool undoComparesByEnds(const std::filesystem::path &file, std::uintmax_t size);

// Whether Seabass writes the file in place (a database): read back at the
// end of the save rather than taken from what was written.
bool undoReadsBack(const std::filesystem::path &file);

// The hash of the first and last UndoEndsBytes of `data` (of all of it
// when shorter than two of them).
std::string undoEndsHashOf(std::string_view data);
// The same read from a file of `size` bytes, or nothing if it cannot be
// read so far. `stickRead`: counted in undoFingerprintBytesRead().
std::optional<std::string> undoEndsHashOfFile(const std::filesystem::path &file, std::uintmax_t size, bool stickRead);

// Read from the stick: what the file holds now.
UndoFingerprint undoFingerprintOf(const std::filesystem::path &file);

// From what the save wrote, nothing read: `whole` the hash of every byte
// written, `ends` that of its first and last MB (needed for an audio file
// of two MB or more; empty otherwise), the size and time the file had
// once written.
UndoFingerprint undoFingerprintOfWritten(const std::filesystem::path &file, std::uintmax_t size,
                                         std::filesystem::file_time_type modified, const std::string &whole,
                                         const std::string &ends);

// Nothing vouches for the file (it could not be fingerprinted): never the
// same as what is there.
UndoFingerprint undoFingerprintUnknown();

enum class UndoFingerprintVerdict {
    Same,
    Changed,
    // As far as compared the same, but the time moved and the rest cannot
    // be compared (a database read by its first page with a time no time
    // zone explains, a moved song with another time), or nothing vouched
    // for the file.
    CannotTell,
    // The file is there and could not be read.
    Unreadable,
};

// Whether a time moved only as FAT moves it across time zones or summer
// time, whole quarter hours, or as a stick keeps it: exact at first and
// rounded to its step (10 ms, 1 s or 2 s) later. Two times rounded to 2 s
// and 2 s apart are two writes. Measured: Windows rounds at once, and up.
// A second write in the very step of the save's cannot be told from it here.
bool onlyAZoneShift(std::filesystem::file_time_type a, std::filesystem::file_time_type b);

// The SHA-256 of all of `file` (hex), read from the stick (counted in
// undoFingerprintBytesRead()); nullopt when it cannot be read.
std::optional<std::string> undoWholeHashOfFile(const std::filesystem::path &file);

// `after` against the file as it is now, reading only what its kind needs
// (an audio file whole only when its time moved, or is one a stick
// rounded). `whole`: the hash of the whole file, when the caller has just
// read it; else set here once it is, so that a file compared with several
// fingerprints in a row is read whole once.
UndoFingerprintVerdict compareUndoFingerprintWithFile(const UndoFingerprint &after, const std::filesystem::path &file,
                                                      std::optional<std::string> *whole = nullptr);

// Bytes read from files on the stick by undoFingerprintOf() and
// compareUndoFingerprintWithFile(), process-wide, for tests.
std::uint64_t undoFingerprintBytesRead();

}  // namespace seabass::infrastructure
