// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/backup/filesystem_backup_store.hpp"
#include "infrastructure/paths/seabass_paths.hpp"

#include "infrastructure/backup/cluster_growth.hpp"
#include "infrastructure/backup/interrupted_save.hpp"
#include "infrastructure/backup/stick_space.hpp"
#include "application/path_key.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/fs_remove.hpp"
#include "infrastructure/database_read_copy.hpp"
#include "infrastructure/hashing/sha256.hpp"
#include "infrastructure/undo_fingerprint.hpp"
#include "infrastructure/file_clock.hpp"
#include "infrastructure/long_paths.hpp"
#include "infrastructure/settle_for_put_back.hpp"
#include "infrastructure/paths/absence_check.hpp"
#include "infrastructure/paths/presence.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/utc_timestamp.hpp"
#include "infrastructure/whole_file.hpp"
#include "infrastructure/work_counters.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <limits>
#include <map>
#include <numeric>
#include <memory>
#include <mutex>
#include <random>
#include <fstream>
#include <iostream>
#include <set>
#include <exception>
#include <optional>
#include <vector>
#include <span>
#include <system_error>
#include <sstream>
#include <tuple>

#include "infrastructure/stick_backup/posix_archive_file.hpp"
#include "infrastructure/stick_backup/zip64_reader.hpp"
#include "infrastructure/stick_backup/zip64_writer.hpp"
#include "infrastructure/stick_backup/zip_format.hpp"

namespace seabass::infrastructure::backup
{

namespace fs = std::filesystem;
using application::BackupOrigin;
using application::BackupRecord;

namespace
{

// Metadata filenames inside each backup directory. Prefixed with "." so a
// user browsing the directory by hand (the fallback path this store was
// designed for -- see the class comment) sees them as incidental, and so
// they never collide with a real backed-up file's basename.
constexpr const char *ManifestFileName = ".manifest";
constexpr const char *DescriptionFileName = ".description";
// A random token, written into a record before its manifest: what Undo
// Last Save checks a record by, since a name can be taken again by a
// record made later (identityOf()). Seabass 1.0.x reads only the manifest
// and the archive, so a record with this file restores there as before;
// a record without it was made before 1.1.
constexpr const char *IdentityFileName = ".identity";
// Which libraries named the place of a moved song before the move, one line
// each: "<to>\t<library>\t<size>\t<Unix time>", the last two empty when
// they could not be read (recordMoved()). Not in the manifest: a Seabass that
// doesn't know such a line there takes it for a file, or the record for
// damaged, and then can't undo the save.
constexpr const char *NamedBeforeFileName = ".named-before";
constexpr const char *OriginKey = "ORIGIN";
// One line per file the record holds as absent; see recordAbsent().
constexpr const char *AbsentKey = "ABSENT";
// One line per file the save moved, "<from>\t<to>\t<size>"; see
// recordMoved(). A tab cannot be in a path on the sticks (FAT, exFAT and
// NTFS forbid it). The size, in bytes, is what tells the file the save
// moved from another one put at <to> since; a line written before sizes
// were recorded ("<from>\t<to>") is still read, and moves back as it did.
constexpr const char *MovedKey = "MOVED";

std::string timestampNow()
{
    return utcTimestamp(std::chrono::system_clock::now(), "%Y%m%dT%H%M%S");
}

// A new record's identity: 128 random bits as hex.
std::string newIdentity()
{
    static std::mutex mutex;
    static std::mt19937_64 engine{[] {
        std::random_device device;
        return (static_cast<std::uint64_t>(device()) << 32) ^ device()
               ^ static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
    }()};
    std::lock_guard lock(mutex);
    char out[33];
    std::snprintf(out, sizeof(out), "%016llx%016llx", static_cast<unsigned long long>(engine()),
                  static_cast<unsigned long long>(engine()));
    return out;
}

// Every record folder this process removed once it was a record (released
// to free room, pruned, deleted by Free Up Space or on the command line): never
// made again under the same name, so an undo that still names it finds it
// missing rather than another record in its place. Another process may
// still take such a name: the identity check covers that
// (RestoreBackupsChange). A copy the store clears away before anyone has
// its name (removeUnnamed()) leaves its name free.
std::mutex releasedNamesMutex;
std::set<std::string> &releasedNames()
{
    static std::set<std::string> released;
    return released;
}
bool nameTakenBefore(const std::string &dir)
{
    std::lock_guard lock(releasedNamesMutex);
    return releasedNames().count(dir) != 0;
}
void noteNameReleased(const std::string &dir)
{
    std::lock_guard lock(releasedNamesMutex);
    releasedNames().insert(dir);
}

std::string sanitize(const std::string &label)
{
    std::string result = label;
    std::replace_if(
        result.begin(), result.end(), [](char c) { return !std::isalnum(static_cast<unsigned char>(c)); }, '-');
    return result;
}

std::uint64_t directorySize(const fs::path &dir)
{
    std::uint64_t total = 0;
    std::error_code ec;
    for (const auto &entry : fs::recursive_directory_iterator(dir, ec)) {
        if (entry.is_regular_file() && entry.path().filename() != ManifestFileName &&
            entry.path().filename() != DescriptionFileName && entry.path().filename() != IdentityFileName &&
            entry.path().filename() != NamedBeforeFileName) {
            // A failed file_size() returns uintmax_t(-1); adding it
            // makes the record about 16 exabytes, and the caller that
            // frees space then stops after one backup believing it has
            // reclaimed enough.
            std::error_code sizeEc;
            const std::uintmax_t bytes = entry.file_size(sizeEc);
            if (!sizeEc) {
                total += bytes;
            }
        }
    }
    return total;
}

// The manifest: a "MANIFEST-VERSION" line, an "ORIGIN" line, then one
// "<entry name inside backup.zip>\t<original path>" line per file.
//
// A path under the stick this store lives on is recorded RELATIVE to the
// stick root, because a stick does not come back at the same mount point
// after a reboot and gets whatever drive letter is free on Windows;
// anything genuinely off the stick is recorded absolute.
//
// One format, one layout. Seabass is pre-1.0 and the sticks get written
// anew, so nothing here reads a shape an earlier build wrote -- the
// loose-file layout and its two older manifest versions are gone rather
// than carried. The version line stays for one reason only: restore()
// refuses a manifest it does not recognise instead of misinterpreting
// one, and that guard is worth a line.
constexpr int ManifestFormatVersion = 4;
// A record that notes a moved file (#103, MOVED lines) says so in its
// version. Seabass 1.0.x reads an unknown key as an archive entry, so it
// would take a MOVED line for a file named "MOVED" and fail its restore
// with "the backup's archive lacks MOVED"; it does refuse a version it
// does not know, cleanly and before writing anything ("is not a record
// this build wrote"), and does not offer such a record for Undo. Only
// records with moves carry it: every other record stays at 4, fully
// usable by 1.0.x. writeManifest() derives it from the content, so a
// record that gains its first move gains the version in the same atomic
// write. Version 4 with MOVED lines (written during #103's development,
// sizes absent) is read as well.
constexpr int ManifestFormatVersionWithMoves = 5;

bool isKnownManifestVersion(int version)
{
    return version == ManifestFormatVersion || version == ManifestFormatVersionWithMoves;
}
constexpr const char *ManifestVersionKey = "MANIFEST-VERSION";
constexpr const char *ArchiveFileName = "backup.zip";

// A file the save moved, as recordMoved() notes it: recorded paths, and
// the file's size when the note was written (none in a note from before
// sizes were recorded).
struct MovedNote
{
    std::string from;
    std::string to;
    std::optional<std::uintmax_t> sizeBytes;
};

struct Manifest
{
    int version = 0;
    std::vector<std::pair<std::string, std::string>> entries;
    // Recorded paths of files that did not exist when the record was
    // made and that the save would create (recordAbsent()): restore()
    // removes them, so it gives back a stick without them.
    std::vector<std::string> absent;
    // Files the save moved (recordMoved()): restore() moves each back.
    std::vector<MovedNote> moved;
    std::optional<BackupOrigin> origin;
    // False when the manifest is there and could not be read to its end.
    // Everything above is then a guess, the origin worst of all: with no
    // ORIGIN line it reads as Automatic, which is what prune() and
    // releaseAutomaticBackups() delete.
    bool readable = true;
};

// A manifest with no version line is not one of ours: version stays 0 and
// restore() refuses it.
//
// What sits at the path has to be a regular file before a stream is
// asked: libc++ (macOS) opens a directory and then reports its failed
// read as an ordinary end of file, and a stream cannot say otherwise
// afterwards. A stream that stopped short of its end, or broke, is
// unreadable too.
Manifest readManifest(const fs::path &dir)
{
    Manifest manifest;
    std::error_code ec;
    if (!fs::is_regular_file(dir / ManifestFileName, ec)) {
        manifest.readable = false;
        return manifest;
    }
    std::ifstream in(dir / ManifestFileName);
    if (!in.is_open()) {
        manifest.readable = false;
        return manifest;
    }
    // Every line writeManifest() writes is "key<TAB>value<NEWLINE>". A
    // last line without its newline is a manifest cut short, and its
    // value a prefix of the real one: an entry whose recorded path is
    // "PIONEER/rekordbox/export" restored the file under that name and
    // reported success, with export.pdb left as it was. A line without a
    // tab is not something this build wrote either. Both make the
    // manifest unreadable rather than read around.
    bool damaged = in.peek() == std::ifstream::traits_type::eof();  // an empty one is cut short as well
    std::string line;
    while (std::getline(in, line)) {
        if (in.eof()) {
            damaged = true;  // no newline after this line
        }
        size_t tab = line.find('\t');
        if (tab == std::string::npos) {
            damaged = true;
            continue;
        }
        std::string key = line.substr(0, tab);
        std::string value = line.substr(tab + 1);
        if (key == ManifestVersionKey) {
            manifest.version = std::atoi(value.c_str());
        } else if (key == OriginKey) {
            manifest.origin = value == "user" ? BackupOrigin::UserRequested : BackupOrigin::Automatic;
        } else if (key == AbsentKey) {
            manifest.absent.push_back(std::move(value));
        } else if (key == MovedKey) {
            const size_t split = value.find('\t');
            if (split == std::string::npos) {
                damaged = true;
                continue;
            }
            MovedNote note{value.substr(0, split), value.substr(split + 1), std::nullopt};
            if (const size_t sizeAt = note.to.find('\t'); sizeAt != std::string::npos) {
                const std::string size = note.to.substr(sizeAt + 1);
                note.to.resize(sizeAt);
                if (size.empty() || size.find_first_not_of("0123456789") != std::string::npos) {
                    damaged = true;
                    continue;
                }
                try {
                    note.sizeBytes = std::stoull(size);
                } catch (const std::exception &) {
                    damaged = true;
                    continue;
                }
            }
            manifest.moved.push_back(std::move(note));
        } else {
            manifest.entries.emplace_back(std::move(key), std::move(value));
        }
    }
    manifest.readable = !damaged && !in.bad() && (!in.fail() || in.eof());
    return manifest;
}

// NamedBeforeFileName of a record: empty when it is not there, nullopt and
// `why` when it is and doesn't read, which must not pass for the first.
std::optional<std::string> namedBeforeText(const fs::path &dir, std::string *why = nullptr)
{
    const fs::path file = dir / NamedBeforeFileName;
    if (infrastructure::lookAt(infrastructure::longPathSafe(file)).notThere()) {
        return std::string();
    }
    return infrastructure::readWholeFile(file, why);
}

// Its lines, by the recorded place they are about. One that doesn't read is
// left out: its library then counts as one that did not name the place, and
// Undo asks or refuses for it.
std::map<std::string, std::vector<application::LibraryNamingPlace>> readNamedBefore(const std::string &text)
{
    std::map<std::string, std::vector<application::LibraryNamingPlace>> named;
    std::istringstream in(text);
    std::string line;
    while (std::getline(in, line)) {
        std::vector<std::string> parts;
        for (std::size_t at = 0;;) {
            const std::size_t tab = line.find('\t', at);
            parts.push_back(line.substr(at, tab == std::string::npos ? tab : tab - at));
            if (tab == std::string::npos) {
                break;
            }
            at = tab + 1;
        }
        if (parts.size() != 4 || parts[0].empty() || parts[1].empty()) {
            continue;
        }
        application::LibraryNamingPlace library;
        library.library = parts[1];
        if (!parts[2].empty() && !parts[3].empty()) {
            try {
                library.database = application::LibraryNamingPlace::Database{std::stoull(parts[2]), std::stoll(parts[3])};
            } catch (const std::exception &) {
                library.database.reset();
            }
        }
        named[parts[0]].push_back(std::move(library));
    }
    return named;
}

std::string megabytes(std::uint64_t bytes)
{
    // snprintf, not std::format("{:.1f}"): a floating-point std::format
    // needs macOS 13.3's libc++ (see utc_timestamp.hpp).
    char buffer[32];
    std::snprintf(buffer, sizeof(buffer), "%.1f", static_cast<double>(bytes) / (1024.0 * 1024.0));
    return buffer;
}

std::string originValue(BackupOrigin origin)
{
    return origin == BackupOrigin::UserRequested ? "user" : "automatic";
}

// The manifest, written whole and fsynced: it is the record's commit
// marker (list() wants it), so a stick pulled right after a save finds
// all of it or none -- a partial one would have restore() put back
// fewer files than were backed up. One writer for backup() and
// addToArchive(), so the format has one source beside readManifest().
// A write of a record's own file that failed (writeFileDurablyAtomic()
// said false): a full stick says so in the type, as the archive's writes
// do (#416), so that a save can tell the person the stick is full.
[[noreturn]] void throwRecordWriteFailed(const std::string &what)
{
    const std::error_code why = lastDurableWriteFailure();
    if (meansNoRoom(why)) {
        throw stick_backup::ArchiveDiskFullError(what + ": " + why.message());
    }
    throw std::runtime_error(what);
}

bool writeManifest(const fs::path &dir, const Manifest &manifest)
{
    std::ostringstream out;
    out << ManifestVersionKey << '\t'
        << (manifest.moved.empty() ? ManifestFormatVersion : ManifestFormatVersionWithMoves) << '\n';
    if (manifest.origin) {
        out << OriginKey << '\t' << originValue(*manifest.origin) << '\n';
    }
    for (const auto &[entryName, recorded] : manifest.entries) {
        out << entryName << '\t' << recorded << '\n';
    }
    for (const std::string &recorded : manifest.absent) {
        out << AbsentKey << '\t' << recorded << '\n';
    }
    for (const MovedNote &note : manifest.moved) {
        out << MovedKey << '\t' << note.from << '\t' << note.to;
        if (note.sizeBytes) {
            out << '\t' << *note.sizeBytes;
        }
        out << '\n';
    }
    WorkCounters::instance().noteBackupManifestWrite();
    return writeFileDurablyAtomic(pathToUtf8(dir / ManifestFileName), out.str());
}

// Puts an archive back to the length it had before an append that
// failed part-way. Through the archive file itself, truncate then
// barrier, as ArchiveUpdater::abort() does: a bare resize_file() stays in
// the page cache, and a stick pulled after the refused save would come
// back with the trailing bytes on the medium and the record refused
// whole. If even that fails the record is removed: an archive with bytes
// after its end-of-central-directory lists as restorable and then is
// not, which is worse than no record.
void cutArchiveBackTo(const fs::path &base, const fs::path &dir, std::uint64_t length)
{
    const fs::path archivePath = dir / ArchiveFileName;
    // Only an archive that grew needs cutting. One that could not even be
    // opened for writing (read-only, held by another program) never took
    // a byte and is intact; one whose size cannot be read is unknown, and
    // a record removed on a guess is worse than one left alone.
    std::error_code sizeEc;
    const std::uintmax_t size = fs::file_size(archivePath, sizeEc);
    if (sizeEc || size == length) {
        return;
    }
    try {
        if (length == 0) {
            fs::remove(archivePath);
        } else {
            stick_backup::PosixArchiveFile file(archivePath, stick_backup::PosixArchiveFile::OpenMode::ReadWrite);
            file.truncate(length);
            file.barrier();
        }
    } catch (...) {
        // A failure cleanup: no link is followed, and what stays is not
        // told, the error being thrown or lost here matters more.
        (void) removeTreeBestEffort(dir, base);
    }
}

// The first `length` bytes of an archive, read-only: what a reader sees
// of a record whose last append was torn, without writing to it.
class ArchivePrefix final : public stick_backup::ArchiveFile
{
public:
    ArchivePrefix(const stick_backup::ArchiveFile &whole, std::uint64_t length) : m_whole(whole), m_length(length) {}

    std::uint64_t size() const override { return m_length; }
    void append(std::span<const std::byte>) override { refuse(); }
    void readAt(std::uint64_t offset, std::span<std::byte> out) const override
    {
        // A format error, not an I/O one: a candidate trailer that points
        // past itself is not a trailer, and Zip64Reader::tryOpen() says
        // so with nullopt. A real read error on the file still throws.
        if (offset > m_length || out.size() > m_length - offset) {
            throw stick_backup::ArchiveFormatError("points past the end record it was read from");
        }
        m_whole.readAt(offset, out);
    }
    void truncate(std::uint64_t) override { refuse(); }
    void barrier() override { refuse(); }

private:
    [[noreturn]] static void refuse() { throw stick_backup::ArchiveIoError("the recorded part of an archive is read-only"); }

    const stick_backup::ArchiveFile &m_whole;
    std::uint64_t m_length;
};

bool namesEvery(const stick_backup::Zip64Reader &reader, const std::vector<std::pair<std::string, std::string>> &entries)
{
    return std::all_of(entries.begin(), entries.end(),
                       [&](const auto &entry) { return reader.findEntry(entry.first).has_value(); });
}

// How long the recorded part of a record's archive is, when the archive
// does not read whole: the length up to the newest end-of-central-
// directory record before the tail that reads strictly AND names every
// entry the manifest does.
//
// addToArchive() appends in place -- new entries, a new central
// directory and a new end record after the old ones, a barrier, and only
// then the manifest -- and the cut-back on failure never runs when the
// process is killed or the stick pulled. So a torn append leaves the old,
// complete archive with bytes after it, under the manifest from before
// the append. Every byte up to the old end record is exactly what it was.
//
// The manifest is the commit marker, and it is what keeps real damage
// refused: it never names an entry before the end record that lists it
// is on the medium, so the newest whole trailer must list them all. When
// the recorded part's own trailer is damaged, the older trailers before
// it lack the entries the last append recorded, none qualifies, and the
// archive stays refused. Entry data is checked later, by CRC, as for any
// archive.
//
// Scans backward for the end record's signature and stops at the first
// trailer that reads, whichever way it answers. For a torn append that is
// a read of the torn bytes and one central directory; for a record whose
// newest trailer is damaged, a read back through the last append to the
// trailer before it, and that one directory. Only an archive with no
// trailer that reads at all is read to its start. Only ever run on an
// archive that already failed to read whole. A read error on the file is
// thrown, not taken for a missing trailer.
std::optional<std::uint64_t> recordedLength(const stick_backup::ArchiveFile &file,
                                            const std::vector<std::pair<std::string, std::string>> &entries)
{
    using namespace stick_backup::zip;
    const std::uint64_t size = file.size();
    if (size <= EndOfCentralDirectorySize) {
        return std::nullopt;
    }
    // Candidate positions p: an end record that ends before the file does
    // (one that ends exactly at the end is the whole file, which did not
    // read). Read in windows from the end, each 3 bytes into the next so a
    // signature across the seam is seen.
    constexpr std::uint64_t Window = 1u << 16;
    std::uint64_t high = size - EndOfCentralDirectorySize;  // exclusive bound for p
    std::vector<std::byte> buffer;
    while (high > 0) {
        const std::uint64_t low = high > Window ? high - Window : 0;
        buffer.resize(static_cast<std::size_t>(high - low + 3));
        file.readAt(low, buffer);
        for (std::uint64_t p = high; p-- > low;) {
            const std::size_t at = static_cast<std::size_t>(p - low);
            if (readU32(buffer, at) != EndOfCentralDirectorySignature) {
                continue;
            }
            std::array<std::byte, 2> commentLength{};
            file.readAt(p + 20, commentLength);
            // Only the mark of names as stored is ever written as a comment.
            const std::uint64_t end = p + EndOfCentralDirectorySize + readU16(commentLength, 0);
            if (end >= size) {
                continue;
            }
            ArchivePrefix prefix(file, end);
            std::optional<stick_backup::Zip64Reader> reader = stick_backup::Zip64Reader::tryOpen(prefix);
            if (!reader) {
                continue;
            }
            // The newest trailer that reads decides. Every older one lists
            // a subset of its entries (each append carries the ones before
            // it), so if it lacks a manifest entry they all do, and
            // parsing them would only cost time before the same refusal.
            if (namesEvery(*reader, entries)) {
                return end;
            }
            return std::nullopt;
        }
        high = low;
    }
    return std::nullopt;
}

std::string tornAppendNote(const std::string &id, const std::string &openError, std::uint64_t size, std::uint64_t recorded,
                           std::size_t entryCount)
{
    return "the last addition to backup " + id + " was incomplete (" + openError + "): its " + std::to_string(entryCount)
           + " recorded file(s) are read from the first " + std::to_string(recorded) + " of its " + std::to_string(size)
           + " bytes";
}

// A directory holding the store's archive but no manifest is a backup
// that died before its manifest: a pull or a crash between the two, or,
// before archives were cut back on failure, a stick that filled up.
// Earlier builds left those on sticks, and hidden from list() they would
// be space nobody could reclaim -- prune and Manage Backups only see
// what is listed. Swept from the space-reclaiming paths only, which run
// under the stick's write lock, so no backup can be writing one; and
// judged by the record's own timestamp id, which a wrong clock or a
// suspend cannot shift the way a file time can: a day old is dead. A
// user's own folder carries no archive and is left alone.
void sweepDeadRecords(const fs::path &base)
{
    const std::string cutoff = utcTimestamp(std::chrono::system_clock::now() - std::chrono::hours(24), "%Y%m%dT%H%M%S");
    std::error_code ec;
    for (const auto &entry : fs::directory_iterator(base, ec)) {
        if (!entry.is_directory(ec)) {
            continue;
        }
        const std::string name = pathToUtf8(entry.path().filename());
        // "YYYYMMDDTHHMMSS-label", as timestampNow() + sanitize() make it.
        bool timestamped = name.size() > 15 && name[8] == 'T' && name[15] == '-';
        for (size_t i = 0; timestamped && i < 15; ++i) {
            timestamped = i == 8 || std::isdigit(static_cast<unsigned char>(name[i]));
        }
        if (!timestamped || name.compare(0, 15, cutoff) >= 0) {
            continue;
        }
        // A stat that FAILED is not an answer. is_regular_file reports
        // "not there" and "I could not look" the same way -- plain
        // false -- so a transient failure on the manifest of a
        // complete, valid record reads as "an archive with no manifest"
        // and this deletes somebody's backup. The project's own rule
        // for exactly this is in fs_remove.cpp's stillThere(): a stat
        // that fails for any reason other than "not found" counts as
        // still there.
        //
        // Reached from releaseAutomaticBackups() on every save to a
        // tight stick, so it runs often and on the sticks that are
        // least healthy.
        // "Not there" is an answer; any other error is not.
        //
        // is_regular_file() sets ec to ENOENT for a file that simply
        // does not exist, so refusing on any ec at all would stop this
        // sweeping the dead records it exists for -- which is what the
        // first version of this fix did, and what the case below caught.
        // The distinction is the one fs_remove.cpp's stillThere() draws.
        auto looked = [](const fs::path &path, bool &answered) {
            std::error_code ec;
            const bool yes = fs::is_regular_file(path, ec);
            answered = !ec || ec == std::errc::no_such_file_or_directory;
            return yes;
        };
        bool manifestAnswered = false;
        bool archiveAnswered = false;
        const bool hasManifest = looked(entry.path() / ManifestFileName, manifestAnswered);
        const bool hasArchive = looked(entry.path() / ArchiveFileName, archiveAnswered);
        if (!manifestAnswered || !archiveAnswered) {
            continue;  // could not look, so this is not a record to judge
        }
        if (hasManifest || !hasArchive) {
            continue;
        }
        // An orphan record: no link is followed. What stays is told, and
        // the next scan tries again.
        (void) removeTreeBestEffort(entry.path(), base);
        std::error_code stayEc;
        if (fs::exists(longPathSafe(entry.path()), stayEc)) {
            std::fprintf(stderr, "backup store: could not remove the orphan record %s\n", pathToUtf8(entry.path()).c_str());
        }
    }
}

}  // namespace

struct FilesystemBackupStore::OpenedArchive
{
    std::unique_ptr<stick_backup::PosixArchiveFile> file;
    // The recorded part of *file, when its last append was torn.
    std::unique_ptr<stick_backup::ArchiveFile> recordedPart;
    std::optional<stick_backup::Zip64Reader> reader;  // points into *recordedPart if set, else *file
    std::string repair;                               // the torn-append note, if there was one
    std::vector<std::size_t> indexes;                 // one per manifest entry, in order
};

struct FilesystemBackupStore::PreparedRestore
{
    struct PendingMove
    {
        fs::path from;  // where the save found the file, where it goes back
        fs::path to;    // where the save put it, where it is now
        std::uintmax_t sizeBytes = 0;
    };
    fs::path dir;
    Manifest manifest;
    OpenedArchive opened;
    std::vector<PendingMove> moves;
    std::set<std::string> keep;  // path keys `absent` lists and that stay
    std::vector<std::string> currentPaths;
};

// A record that stayed on removal, told on stderr: prune, release and
// remove answer with counts and a yes or no, and a refusal must still say
// what stayed, why, and what to do.
namespace
{
void tellRecordStayed(const std::string &id, const TreeRemoval &removal)
{
    if (removal.ok()) {
        return;
    }
    // The next step differs: through a link it is the link that is out of
    // place (what it leads to is the user's and stays), and a name outside
    // the store is no backup of it at all.
    std::string next = "Remove it yourself in the backups folder if it should go.";
    if (removal.error == TreeRemovalRefusal::ThroughLink) {
        next = "If the backup should go, remove the link " + pathToUtf8(removal.failedAt)
               + " itself, not what it leads to, and remove the backup again.";
    } else if (removal.error.category() == treeRemovalCategory()) {
        next = "It is not a backup in this store; nothing needs doing.";
    }
    std::fprintf(stderr, "backup store: backup %s was not removed: %s. %s\n", id.c_str(), removal.why().c_str(),
                 next.c_str());
}

// The folder of record `id`, or an empty path when `id` is not the name
// of one: a record id is one name inside the store, never "", "." or
// "..", and never holds a separator (Windows also takes '\\' and a
// drive's ':'). Every function taking an id goes through this, so
// setDescription("../x") cannot write beside the store and
// remove("door/victim") cannot reach through a link. An empty path is
// not a directory, so each caller's "no such backup" answer applies.
fs::path recordDirFor(const fs::path &base, const std::string &id)
{
    if (id.empty() || id == "." || id == ".." || id.find('/') != std::string::npos
        || id.find('\\') != std::string::npos || id.find(':') != std::string::npos
        || id.find('\0') != std::string::npos) {
        return {};
    }
    return base / pathFromUtf8(id);
}
}  // namespace

// The stick this store lives on: baseDirectory is <stick>/Seabass/backups.
fs::path FilesystemBackupStore::stickRoot() const
{
    // baseDirectory is <stick>/Seabass/backups, so the stick root is two
    // levels up, not one. It was one level while backups lived in
    // <stick>/.seabass-backups, and getting this wrong is quiet and
    // nasty: every recorded path would be stored relative to
    // <stick>/Seabass, and restore would resolve it to a path inside the
    // Seabass directory instead of back to the real file.
    return m_baseDirectory.parent_path().parent_path();
}

// What goes in the manifest for `source`: relative to the stick when it is
// on the stick, absolute otherwise.
std::string FilesystemBackupStore::recordedPathFor(const fs::path &source) const
{
    const fs::path absolute = fs::absolute(source).lexically_normal();
    const fs::path root = stickRoot().lexically_normal();
    const fs::path relative = absolute.lexically_relative(root);
    if (relative.empty() || *relative.begin() == "..") {
        return pathToUtf8(absolute);  // genuinely off the stick
    }
    return pathToGenericUtf8(relative);
}

// The reverse: a relative manifest entry names a file on whichever stick
// this store is on *now*, which is the whole point of recording it that way.
fs::path FilesystemBackupStore::resolveRecordedPath(const std::string &recorded) const
{
    const fs::path path = pathFromUtf8(recorded);
    if (path.is_absolute()) {
        return path;
    }
    // lexically_normal() also converts to the platform's preferred
    // separator -- needed because `recorded` came from a manifest as a
    // forward-slash generic_string(), and operator/() only inserts a
    // native separator at the join point, it doesn't rewrite separators
    // already inside `path`'s own components. Without this, the result
    // is a mix of '\' and '/' on Windows: still a valid path to the OS,
    // but not string-equal to any path built the ordinary component-by-
    // component way, which is what callers compare it against.
    return (stickRoot() / path).lexically_normal();
}

FilesystemBackupStore::FilesystemBackupStore(std::string baseDirectory, std::string stickRoot)
    : m_baseDirectory(pathFromUtf8(baseDirectory)), m_stickRoot(pathFromUtf8(stickRoot))
{
}

namespace
{

std::function<void(const std::string &, std::size_t)> &beforeRestoreMoveHook()
{
    static std::function<void(const std::string &, std::size_t)> hook;
    return hook;
}

std::function<void(const std::string &)> &afterReleaseHook()
{
    static std::function<void(const std::string &)> hook;
    return hook;
}

std::optional<std::uint64_t> &roomForTesting()
{
    static std::optional<std::uint64_t> room;
    return room;
}

std::function<void(const std::string &)> &beforeRemovalHook()
{
    static std::function<void(const std::string &)> hook;
    return hook;
}

std::function<void(const std::string &)> &beforeRemoveEntryHook()
{
    static std::function<void(const std::string &)> hook;
    return hook;
}

std::function<void(const std::string &)> &beforeSettleHook()
{
    static std::function<void(const std::string &)> hook;
    return hook;
}

// A file counts as removed only when the record being restored is still
// there afterwards: with the stick pulled, removeEntry() finds no file and
// answers "gone" for a file that is still on the stick (#297). The record
// is on the same stick and was read a moment ago, so only a pull takes it
// away. The file's own folder would not do, nor the library folder: either
// can be gone for good while the stick is there (an earlier restore, or a
// person, removed what the save had created), and every later Undo would
// then blame a pulled stick. The manifest rather than the folder, and an
// error answers as a missing one does -- unsure is not removed.
bool recordStillThere(const fs::path &recordDir)
{
    std::error_code ec;
    return fs::exists(longPathSafe(recordDir / ManifestFileName), ec);
}

// The reason a removal does not count: the stick went, and the file is
// still on it. Built in one place for the look before the removal and the
// look after it. A file recorded at an absolute path is off the stick, so
// the pull did not keep it there: it may well be gone, and only the Undo
// is unfinished.
std::string removalLostStick(const std::string &recorded, const fs::path &target)
{
    if (pathFromUtf8(recorded).is_absolute()) {
        return "the stick was taken out while " + pathToUtf8(target) + ", which the backed-up save created, was being removed";
    }
    return "could not remove " + pathToUtf8(target) + ", which the backed-up save created"
           + ": the stick was taken out, and the file is still on it";
}

}  // namespace

void FilesystemBackupStore::setBeforeRestoreMoveForTesting(
    std::function<void(const std::string &recordDir, std::size_t index)> hook)
{
    beforeRestoreMoveHook() = std::move(hook);
}

namespace
{

// Adds `filePaths` to the manifest's absent files, as recordAbsent()
// promises them: a file that is there is backed up, not noted absent
// (noted, its restore would delete what the stick held before the save),
// and a stat that fails says nothing either way and is refused too.
// `recordedPathFor` is the store's own spelling of a file in a manifest.
template<typename RecordedPathFor>
void noteAbsentIn(Manifest &manifest, const std::vector<std::string> &filePaths, const RecordedPathFor &recordedPathFor)
{
    for (const std::string &file : filePaths) {
        const fs::path source = pathFromUtf8(file);
        std::error_code existsEc;
        const bool there = existsAsWindowsSaysIt(longPathSafe(source), existsEc);
        if (existsEc) {
            // Not "is there": all that is known is that it could not be looked at.
            throw std::runtime_error("could not tell whether " + pathToUtf8(source) + " is there (" + existsEc.message()
                                     + "), so it is not noted as new. Nothing was written. Check that Seabass may "
                                       "read this folder on the stick, then save again");
        }
        if (there) {
            throw std::runtime_error(pathToUtf8(source) + " is there, so it cannot be recorded as absent");
        }
        const std::string recorded = recordedPathFor(source);
        if (std::find(manifest.absent.begin(), manifest.absent.end(), recorded) == manifest.absent.end()) {
            manifest.absent.push_back(recorded);
        }
    }
}

}  // namespace

void FilesystemBackupStore::setAfterReleaseForTesting(std::function<void(const std::string &id)> hook)
{
    afterReleaseHook() = std::move(hook);
}

void FilesystemBackupStore::setRoomForTesting(std::optional<std::uint64_t> available)
{
    roomForTesting() = available;
}

void FilesystemBackupStore::setBeforeRemovalForTesting(std::function<void(const std::string &target)> hook)
{
    beforeRemovalHook() = std::move(hook);
}

void FilesystemBackupStore::setBeforeSettleForTesting(std::function<void(const std::string &db)> hook)
{
    beforeSettleHook() = std::move(hook);
}

void FilesystemBackupStore::setBeforeRemoveEntryForTesting(std::function<void(const std::string &target)> hook)
{
    beforeRemoveEntryHook() = std::move(hook);
}

BackupRecord FilesystemBackupStore::backup(const std::vector<std::string> &filePaths, const std::string &label,
                                          BackupOrigin origin)
{
    return backup(filePaths, label, {}, origin);
}

BackupRecord FilesystemBackupStore::backup(const std::vector<std::string> &filePaths, const std::string &label,
                                          const std::vector<std::string> &absentPaths, BackupOrigin origin)
{
    return makeRecord(filePaths, label, absentPaths, origin, {});
}

BackupRecord FilesystemBackupStore::makeRecord(const std::vector<std::string> &filePaths,
                                               const std::string &label,
                                               const std::vector<std::string> &absentPaths,
                                               BackupOrigin origin,
                                               const MayLeaveOut &mayLeaveOut)
{
    // Refused before the record's folder is made: a file that is there
    // after all needs a copy.
    Manifest absentOnly;
    noteAbsentIn(absentOnly, absentPaths, [this](const fs::path &file) { return recordedPathFor(file); });
    // timestampNow() has second resolution and a save can make several
    // records inside one second, so a directory that already exists is
    // never reused: two records landing in one directory would overwrite
    // each other's contents, defeating the point of backing up first.
    // Nor is the name of a record this process made and that is gone
    // since: an undo may still name it (nameTakenBefore()).
    std::string baseId = timestampNow() + "-" + sanitize(label);
    std::string id = baseId;
    fs::path dir = m_baseDirectory / pathFromUtf8(id);
    for (int suffix = 1; fs::exists(dir) || nameTakenBefore(pathToUtf8(dir)); ++suffix) {
        id = baseId + "-" + std::to_string(suffix);
        dir = m_baseDirectory / pathFromUtf8(id);
    }
    {
        std::error_code madeEc;
        if (!paths::makeFolderOnStick(dir, m_stickRoot, madeEc, &m_rootAsGiven)) {
            if (madeEc == std::errc::no_such_device) {
                throw std::runtime_error("the stick or folder is no longer there, or no longer the one it was, so the backup could not be "
                                         "made: put it back (plug the stick in again) and save again");
            }
            throw fs::filesystem_error("could not make the folder of the backup", dir, madeEc);
        }
    }

    // A backup that fails part-way -- the stick ran out of space while
    // the archive was being written, as the release rig's full-stick
    // check does on purpose -- must not leave its directory behind: a
    // truncated backup.zip with no manifest is listed by list() as a
    // record (it keeps any directory holding an archive), shows up in
    // Manage Backups as an empty entry, and would be offered to restore
    // from. The directory is this call's own, so removing it whole on
    // any failure loses nothing that was ever complete.
    std::vector<std::pair<std::string, std::string>> written;
    std::uint64_t archiveBytes = 0;
    const std::string identity = newIdentity();
    try {
        // Before the manifest, which makes the record one: a record
        // listed has its identity.
        if (!writeFileDurablyAtomic(pathToUtf8(dir / IdentityFileName), identity + "\n")) {
            throwRecordWriteFailed("could not write the identity of backup " + id + " under " + pathToUtf8(m_baseDirectory));
        }
        std::tie(written, archiveBytes) = writeArchiveEntries(dir, filePaths, mayLeaveOut);
        Manifest manifest;
        manifest.version = ManifestFormatVersion;
        manifest.origin = origin;
        manifest.entries = written;
        manifest.absent = absentOnly.absent;
        if (!writeManifest(dir, manifest)) {
            throwRecordWriteFailed("could not write the manifest of backup " + id + " under " + pathToUtf8(m_baseDirectory));
        }
    } catch (...) {
        // A failure cleanup: no link is followed, and what stays is not
        // told, the error being thrown or lost here matters more.
        (void) removeTreeBestEffort(dir, m_baseDirectory);
        throw;
    }

    DirectoryState &state = stateFor(dir);
    state.sizeBytes = archiveBytes;

    BackupRecord record;
    record.id = id;
    record.identity = identity;
    record.path = pathToUtf8(dir);
    record.label = label;
    record.origin = origin;
    record.sizeBytes = archiveBytes;
    for (const auto &[entryName, recorded] : written) {
        record.filePaths.push_back(recorded);
    }
    return record;
}

std::pair<std::vector<std::pair<std::string, std::string>>, std::uint64_t>
FilesystemBackupStore::writeArchiveEntries(const fs::path &dir, const std::vector<std::string> &filePaths, const MayLeaveOut &mayLeaveOut)
{
    // Carry whatever the archive already holds, so an append lists the
    // earlier entries in the new central directory too.
    std::vector<stick_backup::CentralEntry> carried;
    const fs::path archivePath = dir / ArchiveFileName;
    std::error_code ec;
    if (fs::exists(archivePath, ec)) {
        stick_backup::PosixArchiveFile existing(archivePath, stick_backup::PosixArchiveFile::OpenMode::ReadOnly);
        std::string error;
        auto reader = stick_backup::Zip64Reader::tryOpen(existing, &error);
        if (!reader) {
            // Appending past an archive the reader refuses would write a
            // central directory naming only the new entries, under a
            // manifest that still names the old ones: a record that lists
            // as restorable and then is not. Refusing makes the save say
            // "could not back up", which is the truth.
            throw std::runtime_error("backup archive " + pathToUtf8(archivePath) + " is unreadable, so nothing is added to it: "
                                     + error);
        }
        carried = reader->entries();
    }

    std::vector<std::pair<std::string, std::string>> written;
    std::uint64_t archiveBytes = 0;
    {
        stick_backup::PosixArchiveFile file(archivePath, stick_backup::PosixArchiveFile::OpenMode::ReadWrite);
        stick_backup::Zip64Writer writer(file, carried);
        std::size_t begun = 0;
        // Progress units done so far: a file counts one per CopyChunkBytes
        // it holds, rounded up, and at least one (#345). And the buffer each
        // file streams through, so a large database is never held whole in
        // memory.
        std::uint64_t units = 0;
        std::string buffer(static_cast<std::size_t>(CopyChunkBytes), '\0');
        // Where the archive was last sent on to the medium: every
        // SettleBytes of it goes, and is waited for, as the copy goes, so
        // the bar ticked after it moves at the stick's pace, and the
        // barrier at the end has a few MB left to wait for instead of all
        // of it.
        std::uint64_t settledAt = file.size();
        const auto settleIfDue = [&] {
            if (file.size() - settledAt >= SettleBytes) {
                file.settle();
                settledAt = file.size();
            }
        };
        for (const auto &filePath : filePaths) {
            if (m_onFile) {
                m_onFile(begun);
            }
            ++begun;
            const fs::path source = pathFromUtf8(filePath);
            if (m_onCopying) {
                std::error_code sizeAskedEc;
                const std::uintmax_t sizeAsked = fs::file_size(longPathSafe(source), sizeAskedEc);
                m_onCopying(filePath, 0, sizeAskedEc ? 0 : static_cast<std::uint64_t>(sizeAsked));
            }
            // Absent only when the filesystem says so: a file that is there
            // and cannot be looked at would be missing from the record
            // without a word, and the save would go on (#296). Prefixed,
            // since Windows calls a file past MAX_PATH absent.
            if (!existsAsWindowsSaysIt(longPathSafe(source), ec)) {
                if (ec) {
                    throw std::runtime_error("could not tell whether " + pathToUtf8(source) + " is there, to back it up: "
                                             + ec.message() + ". Nothing was written. Check that Seabass may read "
                                             "this file and its folder on the stick, then save again");
                }
                // An absent file still counts its one unit, so a total
                // counted from the files agrees with the ticks.
                if (m_onUnit) {
                    m_onUnit(units + 1);
                }
                ++units;
                continue;
            }
            // The recorded path doubles as the entry name, so files that
            // share a basename need no _1/_2 disambiguation at all -- the
            // clash the loose layout has to guard against cannot arise.
            const std::string recorded = recordedPathFor(source);
            std::string entryName = recorded;
            std::replace(entryName.begin(), entryName.end(), '\\', '/');
            while (!entryName.empty() && entryName.front() == '/') {
                entryName.erase(entryName.begin());
            }
            if (entryName.empty()) {
                if (m_onUnit) {
                    m_onUnit(units + 1);
                }
                ++units;
                continue;
            }
            std::int64_t mtime = 0;
            if (auto stamp = fs::last_write_time(longPathSafe(source), ec); !ec) {
                // fs::file_time_type's epoch is unspecified pre-C++20 and,
                // even now, implementation-defined in practice: libstdc++
                // happens to share system_clock's Unix epoch, but MSVC's
                // STL uses the Windows FILETIME epoch (1601) internally,
                // so a raw time_since_epoch() here is only ever correct
                // by accident on the platforms this project first shipped
                // on. Confirmed directly on MSVC: it produced 2147483647
                // (an int32 clamp of a wildly wrong ~13-trillion-second
                // value), silently poisoning every mtime this store wrote
                // and tripping Zip64Reader's DOS-vs-extended-timestamp
                // consistency check on every restore. toSystemClock()
                // (file_clock.hpp) is the same conversion this project
                // already does everywhere else it needs a real Unix
                // timestamp from fs::last_write_time() (see cli/main.cpp,
                // stick_tree_walker.cpp's toUnixSeconds(), etc.) --
                // inlined rather than reusing that helper, so this file
                // does not gain a dependency on stick_tree_walker.cpp in
                // every target that lists it directly.
                const auto sysTime = infrastructure::toSystemClock(stamp);
                mtime = std::chrono::duration_cast<std::chrono::seconds>(sysTime.time_since_epoch()).count();
            }
            // Streamed past in chunks of CopyChunkBytes rather than read
            // whole: a few hundred MB of database would otherwise sit in
            // memory at once, and a bar counting the copy could only step
            // once per file, standing still for the whole of each large
            // one (#345). The read still has to be whole, by the rules of
            // readWholeFile() (#296): the bytes that came are counted
            // against the file's size and nothing may follow them. Stored
            // empty or cut short, it would be written over the good file
            // by the undo.
            const fs::path prefixed = longPathSafe(source);
            std::error_code sizeEc;
            const std::uintmax_t fileSize = fs::file_size(prefixed, sizeEc);
            const std::uint64_t allotted = sizeEc
                ? 1
                : std::max<std::uint64_t>(1,
                                           (static_cast<std::uint64_t>(fileSize) + CopyChunkBytes - 1)
                                               / CopyChunkBytes);
            const std::uint64_t baseUnits = units;
            // The highest unit told so far: a retry starts the file again,
            // and the bar must not step back with it.
            std::uint64_t told = baseUnits;
            const auto tell = [&](std::uint64_t reached) {
                if (m_onUnit && reached > told) {
                    told = reached;
                    m_onUnit(reached);
                }
            };
            // Held outside the attempt: readWhileOpen() may run it again
            // when the file turns out to be held, so an attempt only
            // streams the bytes and the entry is finished once, after the
            // read as a whole succeeded. A sink dropped unfinished leaves
            // its bytes as dead space the central directory never lists;
            // finishing it inside the attempt listed the file once per
            // attempt.
            std::optional<stick_backup::Zip64Writer::EntrySink> sink;
            // The bytes told to m_onCopying: a retry starts the file
            // again, and a label must not step back with it.
            std::uint64_t copyingTold = 0;
            std::string why;
            // Why the first attempt failed. Off Windows the read is tried
            // once more, and what stops that one (the stick full of what
            // the first one left, say) is not why the file could not be
            // backed up: both are told.
            std::string firstWhy;
            int attempts = 0;
            const auto attempt = [&] {
                sink.reset();
                why.clear();
                const bool retry = attempts++ > 0;
                errno = 0;
                std::ifstream in(prefixed, std::ios::binary);
                const int openError = errno;
                if (!in.is_open()) {
                    why = "it does not open"
                        + (openError ? " (" + std::generic_category().message(openError) + ")" : std::string());
                    return false;
                }
                std::error_code readEc;
                const std::uintmax_t size = fs::file_size(prefixed, readEc);
                if (readEc) {
                    why = "its size is not known (" + readEc.message() + ")";
                    return false;
                }
                std::optional<std::size_t> stopAt;
                if (const auto &hook = infrastructure::readStopsAtForTesting()) {
                    stopAt = hook(pathToUtf8(source));
                }
                const std::uint64_t total = static_cast<std::uint64_t>(size);
                // One pass through the file, into the entry when `store`.
                const auto pass = [&](bool store) {
                    std::uint64_t came = 0;
                    std::uint64_t chunks = 0;
                    while (came < total) {
                        const std::uint64_t want = std::min<std::uint64_t>(CopyChunkBytes, total - came);
                        in.read(buffer.data(), static_cast<std::streamsize>(want));
                        std::uint64_t got = static_cast<std::uint64_t>(std::max<std::streamsize>(0, in.gcount()));
                        if (stopAt && came + got > *stopAt) {
                            got = *stopAt > came ? *stopAt - came : 0;
                        }
                        if (got == 0) {
                            break;
                        }
                        came += got;
                        if (store) {
                            sink->write(std::as_bytes(std::span<const char>(buffer.data(), static_cast<std::size_t>(got))));
                            ++chunks;
                            settleIfDue();
                            if (m_onCopying && came > copyingTold) {
                                copyingTold = came;
                                m_onCopying(filePath, came, total);
                            }
                            tell(baseUnits + std::min<std::uint64_t>(allotted, chunks));
                        }
                        if (got < want) {
                            break;
                        }
                    }
                    std::error_code nowEc;
                    if (came != total) {
                        if (const auto now = fs::file_size(prefixed, nowEc); !nowEc && now != size) {
                            why = "it changed while it was read";
                        } else {
                            why = std::to_string(came) + " of its " + std::to_string(total) + " bytes came";
                        }
                        return false;
                    }
                    if (in.peek() != std::ifstream::traits_type::eof()) {
                        why = "it grew while it was read";
                        return false;
                    }
                    // Asked of the file system too: on macOS the stream goes
                    // on saying "end of file" once it has met it.
                    const std::uintmax_t now = fs::file_size(prefixed, nowEc);
                    if (nowEc) {
                        why = "its size is not known (" + nowEc.message() + ")";
                        return false;
                    }
                    if (now != size) {
                        why = now > size ? "it grew while it was read" : "it changed while it was read";
                        return false;
                    }
                    return true;
                };
                // Every attempt that streams into the archive leaves what
                // it wrote there as dead space when it fails. A retry reads
                // the file through first and only then stores it, so a file
                // that stops at a bad sector every time costs the stick its
                // bytes once, not once per attempt.
                if (retry) {
                    if (!pass(false)) {
                        return false;
                    }
                    in.clear();
                    in.seekg(0);
                    if (!in) {
                        why = "it could not be read again from its start";
                        return false;
                    }
                }
                sink.emplace(writer.beginFile(entryName, mtime, stick_backup::Compression::Deflate));
                return pass(true);
            };
            const auto failedTwice = [&](const char *later) {
                return "could not read " + pathToUtf8(source) + " to back it up: " + firstWhy
                    + ", and the next try failed as well (" + later
                    + "). Check the stick for errors, then save again.";
            };
            bool copied = false;
            try {
                copied = infrastructure::readWhileOpen(pathToUtf8(source), [&] {
                    const bool done = attempt();
                    if (!done && firstWhy.empty()) {
                        firstWhy = why;
                    }
                    return done;
                });
            } catch (const stick_backup::ArchiveDiskFullError &e) {
                sink.reset();
                if (firstWhy.empty()) {
                    throw;
                }
                throw stick_backup::ArchiveDiskFullError(failedTwice(e.what()));
            } catch (const stick_backup::ArchiveIoError &e) {
                sink.reset();
                if (firstWhy.empty()) {
                    throw;
                }
                throw stick_backup::ArchiveIoError(failedTwice(e.what()));
            }
            if (!copied || !sink) {
                sink.reset();
                const std::string note = infrastructure::lastReplaceNote();
                if (mayLeaveOut && mayLeaveOut(filePath)) {
                    units += allotted;
                    tell(units);
                    continue;
                }
                // The first try's reason first: a later one may only be
                // what the first left behind.
                std::string reason = firstWhy.empty() ? why : firstWhy;
                if (!firstWhy.empty() && !why.empty() && why != firstWhy) {
                    reason += ", and on the next try " + why;
                }
                throw std::runtime_error("could not read " + pathToUtf8(source) + " to back it up" + (reason.empty() ? "" : ": " + reason) + note);
            }
            sink->finish();
            sink.reset();
            settleIfDue();
            units += allotted;
            // The file's whole share, however few chunks it came in: the
            // caller's count of a label is what was told here.
            tell(units);
            written.emplace_back(entryName, recorded);
        }
        // A central directory after every call, so the record is complete
        // and readable at every point a crash could happen -- the loose
        // layout's guarantee, kept.
        writer.finish("{}", "backup-manifest.json", 0);
        file.barrier();
        // Counted like any other durable whole-file write: this is the
        // barrier that costs ~118 ms on a stick, and the whole point of
        // the archive is that a save pays it once instead of per file.
        // Leaving it uncounted would have made the backup half of a save
        // invisible to the very counter that measures it.
        WorkCounters::instance().noteDurableFileWrite();
        archiveBytes = file.size();
    }
    return {std::move(written), archiveBytes};
}

BackupRecord FilesystemBackupStore::addToArchive(const std::string &id, const std::vector<std::string> &filePaths,
                                                const std::vector<std::string> &absentPaths)
{
    m_lastArchiveRepair.clear();
    fs::path dir = recordDirFor(m_baseDirectory, id);
    std::error_code ec;
    if (!fs::is_directory(dir, ec)) {
        throw std::runtime_error("no backup with id " + id + " to add to");
    }
    Manifest manifest = readManifest(dir);
    if (!isKnownManifestVersion(manifest.version)) {
        throw std::runtime_error("backup " + id + " is not a record this build wrote");
    }
    if (!manifest.readable) {
        // Rewritten whole below from what was parsed, so appending would
        // make the damage permanent under a manifest that reads as whole.
        throw std::runtime_error("the manifest of backup " + id + " is damaged, so nothing is added to it");
    }
    // Before anything is appended: a file that is there after all leaves
    // the record as it was.
    noteAbsentIn(manifest, absentPaths, [this](const fs::path &file) { return recordedPathFor(file); });

    // An append that fails part-way (the stick fills up on the second
    // file of a label) leaves the new entry's bytes after the old
    // end-of-central-directory, and any trailing byte makes the reader
    // refuse the whole archive -- the files backed up before it,
    // correctly, included, so the undo would fail for them too. Cut the
    // archive back to where it was and leave the manifest alone: the
    // record stays what it was before the call.
    const fs::path archivePath = dir / ArchiveFileName;
    std::error_code sizeEc;
    // Something other than a file where the archive should be has no size
    // to cut back to, and is said so in the same words everywhere. Asked
    // first because MSVC's file_size answers a directory with 0 and no
    // error, where POSIX says EISDIR: on Windows the append went ahead as
    // though onto an empty archive, past the refusal below.
    std::error_code kindEc;
    const fs::file_status archiveStatus = fs::status(archivePath, kindEc);
    if (!kindEc && fs::exists(archiveStatus) && !fs::is_regular_file(archiveStatus)) {
        throw std::runtime_error("could not read the size of " + pathToUtf8(archivePath) + ": it is not a file");
    }
    std::uintmax_t archiveBefore = fs::file_size(archivePath, sizeEc);
    if (sizeEc == std::errc::no_such_file_or_directory) {
        // backup() always leaves an archive, even for a record of no
        // files, so a manifest naming entries without one is a record
        // that lost its archive. Starting a fresh one here would hold
        // only the new entries under a manifest naming the old ones too:
        // a record that reads as restorable and is not.
        if (!manifest.entries.empty()) {
            throw std::runtime_error("the archive of backup " + id + " is missing, so nothing is added to it");
        }
        archiveBefore = 0;
    } else if (sizeEc) {
        // Refused before anything is written: a length taken from a
        // failed stat would have the cut-back remove a good archive.
        throw std::runtime_error("could not read the size of " + pathToUtf8(archivePath) + ": " + sizeEc.message());
    }
    // An earlier append torn by a crash or a pull: its bytes after the
    // recorded part are cut off first (truncate, barrier), so this append
    // goes onto an archive that reads whole and its new central directory
    // carries the recorded entries. Nothing a manifest names is in those
    // bytes (see recordedLength()). An archive that does not read and
    // has no recorded part to fall back on is left as it is, and refused
    // by writeArchiveEntries() below.
    if (archiveBefore > 0) {
        std::string openError;
        std::optional<std::uint64_t> recorded;
        {
            stick_backup::PosixArchiveFile existing(archivePath, stick_backup::PosixArchiveFile::OpenMode::ReadOnly);
            if (!stick_backup::Zip64Reader::tryOpen(existing, &openError)) {
                recorded = recordedLength(existing, manifest.entries);
            }
        }
        if (recorded) {
            stick_backup::PosixArchiveFile file(archivePath, stick_backup::PosixArchiveFile::OpenMode::ReadWrite);
            file.truncate(*recorded);
            file.barrier();
            m_lastArchiveRepair = tornAppendNote(id, openError, archiveBefore, *recorded, manifest.entries.size())
                                  + "; the rest was cut off before adding to it";
            archiveBefore = *recorded;
            // Said now: the cut is made, whatever the append below does.
            if (m_archiveRepairLog) {
                m_archiveRepairLog(m_lastArchiveRepair);
            }
        }
    }
    std::vector<std::pair<std::string, std::string>> written;
    std::uint64_t archiveBytes = 0;
    try {
        std::tie(written, archiveBytes) = writeArchiveEntries(dir, filePaths);
        // The manifest this call parsed, with the new entries: rewritten
        // whole from what was read, never spliced onto raw bytes.
        manifest.entries.insert(manifest.entries.end(), written.begin(), written.end());
        if (!writeManifest(dir, manifest)) {
            throwRecordWriteFailed("could not write the manifest of backup " + id + " under " + pathToUtf8(m_baseDirectory));
        }
    } catch (...) {
        cutArchiveBackTo(m_baseDirectory, dir, archiveBefore);
        throw;
    }
    stateFor(dir).sizeBytes = archiveBytes;

    BackupRecord record;
    record.id = id;
    record.identity = identityOf(id);
    record.path = pathToUtf8(dir);
    record.sizeBytes = archiveBytes;
    for (const auto &[entryName, recorded] : manifest.entries) {
        record.filePaths.push_back(recorded);
    }
    return record;
}

void FilesystemBackupStore::recordAbsent(const std::string &id, const std::vector<std::string> &filePaths)
{
    if (filePaths.empty()) {
        return;
    }
    const fs::path dir = recordDirFor(m_baseDirectory, id);
    std::error_code ec;
    if (!fs::is_directory(dir, ec)) {
        throw std::runtime_error("no backup with id " + id + " to note an absent file in");
    }
    Manifest manifest = readManifest(dir);
    if (!isKnownManifestVersion(manifest.version)) {
        throw std::runtime_error("backup " + id + " is not a record this build wrote");
    }
    if (!manifest.readable) {
        throw std::runtime_error("the manifest of backup " + id + " is damaged, so nothing is added to it");
    }
    noteAbsentIn(manifest, filePaths, [this](const fs::path &file) { return recordedPathFor(file); });
    if (!writeManifest(dir, manifest)) {
        throwRecordWriteFailed("could not write the manifest of backup " + id + " under " + pathToUtf8(m_baseDirectory));
    }
}

void FilesystemBackupStore::recordMoved(const std::string &id, const std::string &from, const std::string &to,
                                        std::uintmax_t sizeBytes,
                                        const std::vector<application::LibraryNamingPlace> &namedBefore)
{
    const fs::path dir = recordDirFor(m_baseDirectory, id);
    std::error_code ec;
    if (!fs::is_directory(dir, ec)) {
        throw std::runtime_error("no backup with id " + id + " to note a moved file in");
    }
    Manifest manifest = readManifest(dir);
    if (!isKnownManifestVersion(manifest.version)) {
        throw std::runtime_error("backup " + id + " is not a record this build wrote");
    }
    if (!manifest.readable) {
        throw std::runtime_error("the manifest of backup " + id + " is damaged, so nothing is added to it");
    }
    if (from.empty() || to.empty() || from.find('\t') != std::string::npos || to.find('\t') != std::string::npos) {
        throw std::runtime_error("a moved file needs both of its paths, and neither may hold a tab");
    }
    manifest.moved.push_back({recordedPathFor(pathFromUtf8(from)), recordedPathFor(pathFromUtf8(to)), sizeBytes});
    if (!namedBefore.empty()) {
        // Before the manifest: a move that is noted has them. Never written
        // anew without the lines of the moves before this one.
        std::string why;
        std::optional<std::string> before = namedBeforeText(dir, &why);
        if (!before) {
            throw std::runtime_error("could not read the note of the songs this save has moved (" + why
                                     + "), so this one was not moved. Check that the stick is still plugged in and that no "
                                       "other program uses it, then save again");
        }
        std::string text = std::move(*before);
        for (const application::LibraryNamingPlace &library : namedBefore) {
            text += manifest.moved.back().to + '\t' + library.library + '\t'
                + (library.database ? std::to_string(library.database->size) : std::string()) + '\t'
                + (library.database ? std::to_string(library.database->modifiedUnix) : std::string()) + '\n';
        }
        if (!writeFileDurablyAtomic(pathToUtf8(dir / NamedBeforeFileName), text)) {
            throwRecordWriteFailed("could not write which libraries name a moved file, for backup " + id);
        }
    }
    if (!writeManifest(dir, manifest)) {
        throwRecordWriteFailed("could not write the manifest of backup " + id);
    }
}

void FilesystemBackupStore::setSettleHooksForTesting(std::function<void(const std::string &db)> during,
                                                     std::function<void(const std::string &db)> after, bool fails,
                                                     std::function<void(const std::string &db)> beforeOpen)
{
    infrastructure::setSettleForPutBackHooksForTesting(std::move(during), std::move(after), fails, std::move(beforeOpen));
}

bool FilesystemBackupStore::settleBeforePuttingBack(const fs::path &recordDir, const fs::path &target,
                                                    const std::string &contents, std::string &failure, bool &written,
                                                    std::function<MayReplace()> &stillSame)
{
    infrastructure::DatabasePutBack putBack;
    putBack.target = target;
    // By value: `stillSame` asks it after this returns.
    putBack.stickGone = [recordDir] { return !recordStillThere(recordDir); };
    putBack.writeTo = [&](const std::string &path) { return writeFileDurablyAtomic(path, contents); };
    putBack.damaged = m_damaged.contains(application::normalizedPathKey(pathToUtf8(target)));
    putBack.timeTells = m_timeTells;
    putBack.contentHash = [&] {
        infrastructure::hashing::Sha256 sha;
        sha.update(contents);
        return infrastructure::hashing::toHex(sha.finish());
    };
    if (m_libraryWatch && infrastructure::isLibraryFile(pathToUtf8(target))) {
        putBack.asLastSeen = [&](std::string &why) {
            if (!libraryAsLastSeen(target, why)) {
                return false;
            }
            // Settled from here on: what differs is Seabass's own work, and
            // settleForPutBack() looks for others' writes itself.
            m_libraryWatch->forget(pathToUtf8(target));
            return true;
        };
    }
    // Also where the record holds a sidecar of its own (#418): it comes
    // after the database, and the stick's would lie beside that until then.
    const auto prepared = infrastructure::settleForPutBack(putBack, failure, stillSame);
    written = prepared == infrastructure::PutBackPrepared::Written;
    return prepared != infrastructure::PutBackPrepared::Failed;
}

bool FilesystemBackupStore::libraryAsLastSeen(const fs::path &target, std::string &why)
{
    const std::string file = pathToUtf8(target);
    if (!m_libraryWatch || !m_libraryWatch->watches(file)) {
        return true;
    }
    // No until the look says yes: a wait that ends because another program
    // wrote the file may never come to it.
    MayReplace may = MayReplace::NotNow;
    m_libraryWatch->noteHold(file);
    (void)retryWhileOpen(file, [&] {
        may = m_libraryWatch->mayReplace(file, why);
        return may != MayReplace::NotNow;
    }, {pathFromUtf8(file + "-wal"), pathFromUtf8(file + "-journal")});
    // The wait that ended has forgotten why.
    if (may == MayReplace::Changed) {
        noteChangedByAnother({file});
    } else if (may == MayReplace::CannotTell) {
        noteCouldNotLook();
    }
    return may == MayReplace::Yes;
}

// What another program wrote since `contents` was put at `target`: the file
// itself, by its size and first bytes, and for a database a log beside it.
// settleForPutBack() left none with content there, so one that is there now
// is theirs (#584). The library's file comes first.
std::vector<std::string> FilesystemBackupStore::writtenSinceReplaced(const fs::path &target, const std::string &contents)
{
    const std::string file = pathToUtf8(target);
    std::vector<std::string> theirs;
    const auto now = infrastructure::StickDatabaseStamp::fileStamp(target, 100);
    if (now.looked && (!now.present || now.size != contents.size() || (now.headRead && !contents.starts_with(now.head)))) {
        theirs.push_back(file);
    }
    if (target.extension() == ".db") {
        for (const char *log : {"-wal", "-journal"}) {
            if (infrastructure::sidecarHasContent(pathFromUtf8(file + log))) {
                if (theirs.empty()) {
                    theirs.push_back(file);
                }
                theirs.push_back(file + log);
            }
        }
    }
    return theirs;
}

FilesystemBackupStore::Unwritten FilesystemBackupStore::unwritten(const fs::path &target, const fs::path &recordDir)
{
    if (!recordStillThere(recordDir)) {
        return {pathToUtf8(target), "the stick was taken out"};
    }
    const bool couldNotLook = notWrittenForWantOfALook();
    const bool changed = !couldNotLook && lastReplaceFoundFileChanged();
    return {pathToUtf8(target), whyNotWritten(), couldNotLook, !couldNotLook && lastReplaceFoundFileOpen() && !changed, false, changed};
}

bool FilesystemBackupStore::restoreFromArchive(const fs::path &recordDir, const OpenedArchive &opened,
                                               const std::vector<std::pair<std::string, std::string>> &entries,
                                               std::string *failure, std::size_t *filesWritten,
                                               const std::function<void()> &afterFile)
{
    *filesWritten = 0;
    std::error_code ec;
    std::set<fs::path> inArchive;
    for (const auto &entry : entries) {
        inArchive.insert(resolveRecordedPath(entry.second));
    }
    // A database before its -wal and -journal (#413): its sidecars on the
    // stick are settled before anything of it is written, and not first
    // replaced by the record's.
    std::map<fs::path, std::size_t> position;
    for (std::size_t i = 0; i < entries.size(); ++i) {
        position.emplace(resolveRecordedPath(entries[i].second), i);
    }
    const auto rank = [&](std::size_t i) {
        const std::string path = pathToUtf8(resolveRecordedPath(entries[i].second));
        for (const std::string_view sidecar : {std::string_view("-wal"), std::string_view("-journal")}) {
            if (path.ends_with(sidecar)) {
                const auto db = position.find(pathFromUtf8(path.substr(0, path.size() - sidecar.size())));
                if (db != position.end()) {
                    return std::make_pair(db->second, 1);
                }
            }
        }
        return std::make_pair(i, 0);
    };
    std::vector<std::size_t> order(entries.size());
    std::iota(order.begin(), order.end(), std::size_t{0});
    std::stable_sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) { return rank(a) < rank(b); });
    for (const std::size_t i : order) {
        const auto &[entryName, originalPath] = entries[i];
        const std::size_t index = opened.indexes[i];
        // Stopped at the first failure, so the reason names it: going on
        // would let a later, different failure overwrite the reason (a
        // stick out of room reported as a damaged backup) and put back
        // more files the caller then has to roll back.
        std::string contents;
        try {
            contents = opened.reader->readEntryToString(index);
        } catch (const std::exception &e) {
            *failure = entryName + " in the backup's archive cannot be read: " + e.what();
            return false;
        }
        const fs::path target = resolveRecordedPath(originalPath);
        paths::makeFolderOnStick(target.parent_path(), m_stickRoot, ec, &m_rootAsGiven);  // refused: the write below says so
        bool writtenBeside = false;
        std::string why;
        std::function<MayReplace()> stillSame;
        const bool library = m_libraryWatch && infrastructure::isLibraryFile(pathToUtf8(target));
        // A song, a cover or an analysis file is asked about as well (#585).
        const bool watched = m_libraryWatch && m_libraryWatch->watches(pathToUtf8(target));
        if (watched) {
            stillSame = [&] { return m_libraryWatch->mayReplace(pathToUtf8(target), why); };
        }
        if (target.extension() == ".db") {
            if (!libraryAsLastSeen(target, why)) {
                m_lastRestoreUnwritten = unwritten(target, recordDir);
                *failure = "could not write " + pathToUtf8(target) + lastReplaceNote() + (why.empty() ? std::string() : ": " + why);
                return false;
            }
            if (beforeSettleHook()) {
                beforeSettleHook()(pathToUtf8(target));
            }
            if (!settleBeforePuttingBack(recordDir, target, contents, why, writtenBeside, stillSame)) {
                *failure = why;
                m_lastRestoreUnwritten = unwritten(target, recordDir);
                return false;
            }
        }
        if (!writtenBeside && !writeFileDurablyAtomic(pathToUtf8(target), contents, WhenOpen::Wait, stillSame)) {
            // A write, not a read: the archive was fine, the volume was not.
            m_lastRestoreUnwritten = unwritten(target, recordDir);
            // Nor the volume when another program has the file open or
            // changed it, or it cannot be looked at: the room on the stick
            // would point at the wrong cause.
            const bool open = lastReplaceFoundFileOpen() || lastReplaceFoundFileChanged() || !why.empty();
            const auto available = open ? std::nullopt : availableBytes(target.parent_path());
            *failure = "could not write " + pathToUtf8(target) + lastReplaceNote()
                       + (why.empty() ? std::string() : ": " + why)
                       + (available ? " (" + megabytes(*available) + " MB free there)" : std::string());
            // It may have failed before the question right before the
            // replace. What another program wrote meanwhile is told now, so
            // the rollback puts nothing over it (#500).
            if (stillSame && !lastReplaceFoundFileChanged()) {
                (void)stillSame();
            }
            return false;
        }
        ++*filesWritten;
        if (watched) {
            // Ours now, and looked at anew below: when that is not reached,
            // it is not one another program changed.
            m_libraryWatch->forget(pathToUtf8(target));
        }
        constexpr std::int64_t Year2000 = 946'684'800;
        const std::int64_t recorded = opened.reader->entries()[index].mtimeUnix;
        if (recorded > Year2000) {
            std::error_code timeEc;
            // Header-only toFileClock(), as the write side does, for the
            // same reason: the file clock's epoch is not the Unix one
            // (MSVC counts from 1601), and this file does not depend on
            // stick_tree_walker.cpp. Apple's libc++ has no clock_cast at
            // all, so a bare one does not compile there.
            const std::chrono::system_clock::time_point asSystem{std::chrono::seconds(recorded)};
            fs::last_write_time(target, infrastructure::toFileClock(asSystem), timeEc);
        }
        if (watched && !library) {
            m_libraryWatch->look(pathToUtf8(target), &contents);  // an older backup of this undo may have it too
        }
        if (library) {
            // At once, and before anything beside it is removed: what differs
            // from here on is another program's work (#584). So is what was
            // written since the replace; left open: a write in between that
            // left the size and the first bytes, which every commit of
            // SQLite's into the database itself changes.
            m_libraryWatch->look(pathToUtf8(target), &contents);
            const std::vector<std::string> theirs = writtenSinceReplaced(target, contents);
            if (!theirs.empty() && recordStillThere(recordDir)) {
                infrastructure::noteChangedByAnother(theirs);
                m_lastRestoreUnwritten = unwritten(target, recordDir);
                *failure = "put back " + pathToUtf8(target) + ", and another program wrote " + theirs.back() + " right after that";
                return false;
            }
        }
        if (target.extension() == ".db") {
            // A database put back next to a -wal or -journal left by a
            // crash mid-save would have those frames replayed over it on
            // the next open: the restore silently undone, or worse, a
            // mix of two generations. The archive holds the state to go
            // back to; the sidecars belong to the state being abandoned.
            bool journalWent = false;
            for (const char *sidecar : {"-wal", "-shm", "-journal"}) {
                fs::path side = target;
                side += sidecar;
                if (inArchive.contains(side)) {
                    continue;
                }
                // Through removeEntry(), and the result is the restore's
                // result. The sweep in #35 put every -wal/-shm site under
                // "a generated name, and a failure is cleanup noise" --
                // true of the others, not of this one. The paragraph
                // above says what a surviving sidecar does: its frames
                // are replayed over the file on the next open, and the
                // restore is undone or half-undone. Reporting that as a
                // completed restore is the worst answer available.
                //
                // The realistic trigger here is Windows rather than
                // decomposition: something still has the -wal open, and
                // the delete is refused.
                std::string sidecarFailure;
                if (beforeRemovalHook()) {
                    beforeRemovalHook()(pathToUtf8(side));
                }
                // Asked before every try: what another program wrote since the
                // look above is in the log, or in the database (#584).
                std::error_code sideEc;
                const bool there = existsAsWindowsSaysIt(longPathSafe(side), sideEc) || sideEc;
                journalWent = journalWent || (there && side.extension() == ".db-journal");
                std::function<MayReplace()> asLastSeen;
                if (library) {
                    asLastSeen = [&] { return m_libraryWatch->mayReplace(pathToUtf8(target), sidecarFailure); };
                }
                if (there && !infrastructure::removeWhileOpen(pathToUtf8(side), sidecarFailure, asLastSeen)
                    && recordStillThere(recordDir)) {
                    if (lastReplaceFoundFileChanged()) {
                        m_lastRestoreUnwritten = unwritten(target, recordDir);
                    }
                    *failure = "restored " + pathToUtf8(target) + ", but " + pathToUtf8(side.filename())
                               + " beside it could not be removed" + lastReplaceNote() + ", and its contents would be replayed over the "
                                 "restored file: " + sidecarFailure;
                    return false;
                }
                // The same look as for a file the save created, below: a
                // stick pulled mid-removal leaves the sidecar on it, and
                // its frames replayed over the restored file on the next
                // open. Only a removal with the stick still there counts.
                if (!recordStillThere(recordDir)) {
                    *failure = "restored " + pathToUtf8(target) + ", but " + pathToUtf8(side.filename())
                               + " beside it could not be removed: the stick was taken out, and the file is still on it";
                    return false;
                }
            }
            if (library && journalWent) {
                // One that SQLite had zeroed: the watch saw it, and it going
                // is Seabass's own work.
                m_libraryWatch->look(pathToUtf8(target), &contents);
            }
        }
        // Said only now, with everything about this file done: its time
        // set back and, for a database, the old -wal, -shm and -journal
        // beside it gone. The caller flushes the stick's log and talks to
        // the page here; said right after the write, a restored database
        // lay beside the old log for that much longer, and a stick pulled
        // then is #480's damage.
        afterFile();
    }
    return true;
}

FilesystemBackupStore::DirectoryState &FilesystemBackupStore::stateFor(const fs::path &dir)
{
    auto it = m_directoryState.find(pathToUtf8(dir));
    if (it != m_directoryState.end()) {
        return it->second;
    }
    DirectoryState state;
    std::error_code ec;
    for (const auto &entry : fs::recursive_directory_iterator(dir, ec)) {
        if (!entry.is_regular_file()) {
            continue;
        }
        const std::string name = pathToUtf8(entry.path().filename());
        if (name != ManifestFileName && name != DescriptionFileName && name != IdentityFileName
            && name != NamedBeforeFileName) {
            std::error_code sizeEc;  // see directorySize(): -1 would make this 16 EB
            const std::uintmax_t bytes = entry.file_size(sizeEc);
            if (!sizeEc) {
                state.sizeBytes += bytes;
            }
        }
    }
    return m_directoryState.emplace(pathToUtf8(dir), std::move(state)).first->second;
}

std::vector<BackupRecord> FilesystemBackupStore::list()
{
    std::vector<BackupRecord> records;
    std::error_code ec;
    if (!fs::is_directory(m_baseDirectory, ec)) {
        return records;
    }

    for (const auto &entry : fs::directory_iterator(m_baseDirectory, ec)) {
        if (!entry.is_directory()) {
            continue;
        }
        // Only directories this store wrote. Anything else under the
        // backups folder (a folder the user put there, another tool's
        // output) used to be listed as an Automatic record and, sorting
        // first, be the first thing prune() removed.
        // The manifest is written last, whole, and is the record's commit
        // marker. A directory holding only backup.zip is a backup that
        // died between its archive and its manifest (a pull, a crash, and
        // under earlier builds a stick that filled up) and not a record:
        // listed, it showed in Manage Backups as an empty entry and, with
        // no origin line to read, counted as automatic and pushed real
        // records out of prune's keep window. prune() sweeps it once it is
        // a day old (sweepDeadRecords), so it does not sit unlisted on a
        // stick taking space nobody could reclaim.
        std::error_code manifestEc;
        if (!fs::is_regular_file(entry.path() / ManifestFileName, manifestEc)) {
            continue;
        }
        BackupRecord record;
        record.id = pathToUtf8(entry.path().filename());
        record.path = pathToUtf8(entry.path());
        size_t dash = record.id.find('-');
        record.label = dash == std::string::npos ? "" : record.id.substr(dash + 1);
        record.description = infrastructure::readWholeFile(entry.path() / DescriptionFileName).value_or(std::string());
        record.identity = identityOf(record.id);
        record.sizeBytes = directorySize(entry.path());
        const Manifest manifest = readManifest(entry.path());
        // A manifest that is there and cannot be read says nothing about
        // whose record this is. Listed, it would count as Automatic and be
        // among the first things prune() and releaseAutomaticBackups()
        // delete, a backup the user made included. Left out it is never
        // chosen for deletion, and sweepDeadRecords() leaves it alone
        // too, since its manifest is there; restore() refuses it either
        // way, so a listed entry would offer nothing it could do.
        if (!manifest.readable) {
            continue;
        }
        record.origin = manifest.origin.value_or(BackupOrigin::Automatic);
        for (const auto &[onDisk, originalPath] : manifest.entries) {
            record.filePaths.push_back(pathToUtf8(resolveRecordedPath(originalPath)));
        }
        for (const std::string &recorded : manifest.absent) {
            record.absentPaths.push_back(pathToUtf8(resolveRecordedPath(recorded)));
        }
        for (const MovedNote &note : manifest.moved) {
            record.movedPaths.emplace_back(pathToUtf8(resolveRecordedPath(note.from)),
                                           pathToUtf8(resolveRecordedPath(note.to)));
        }
        if (!manifest.moved.empty()) {
            const std::optional<std::string> text = namedBeforeText(entry.path());
            record.namedBeforeUnread = !text;
            if (text) {
                for (auto &[to, libraries] : readNamedBefore(*text)) {
                    record.namedBeforeMove.emplace(pathToUtf8(resolveRecordedPath(to)), std::move(libraries));
                }
            }
            if (!text || !text->empty()) {
                for (const auto &[from, to] : record.movedPaths) {
                    record.namedBeforeMove.try_emplace(to);
                }
            }
        }
        records.push_back(std::move(record));
    }

    // Backup ids are timestamp-prefixed, so lexical order is chronological.
    std::sort(records.begin(), records.end(), [](const auto &a, const auto &b) { return a.id < b.id; });
    return records;
}

std::vector<BackupRecord> FilesystemBackupStore::pruneCandidates(size_t keepCount)
{
    std::vector<BackupRecord> automatic;
    for (auto &record : list()) {  // oldest first
        if (record.origin == BackupOrigin::Automatic) {
            automatic.push_back(std::move(record));
        }
    }
    if (automatic.size() <= keepCount) {
        return {};
    }
    automatic.resize(automatic.size() - keepCount);
    return automatic;
}

std::vector<BackupRecord> FilesystemBackupStore::staleAutomaticRecords(const std::set<std::string> &keep)
{
    std::vector<BackupRecord> stale;
    for (auto &record : list()) {  // oldest first
        if (record.origin == BackupOrigin::Automatic && keep.count(record.id) == 0) {
            stale.push_back(std::move(record));
        }
    }
    return stale;
}

application::PruneResult FilesystemBackupStore::prune(size_t keepCount)
{
    application::PruneResult result;
    // As Free Up Space does (undoableBackupIds()): the backups of a save that
    // did not finish are the only way back (#429).
    const InterruptedSaveNote unfinished = readInterruptedSaveNote(pathToUtf8(m_baseDirectory));
    if (unfinished.unreadable) {
        result.noteUnreadable = true;
        result.noteReadFailed = unfinished.readFailed;
        return result;
    }
    sweepDeadRecords(m_baseDirectory);
    const std::vector<BackupRecord> automatic = pruneCandidates(keepCount);
    for (const BackupRecord &record : automatic) {
        if (std::find(unfinished.ids.begin(), unfinished.ids.end(), record.id) != unfinished.ids.end()) {
            result.keptForUndo++;
            continue;
        }
        // removeTree() takes links as names and never follows one out of
        // the record, and it tells what it could not remove. Nothing
        // removed with no error is the directory having gone already,
        // which is fine. What is not fine is counting bytes freed for a
        // record still sitting on the stick: a refusal here (a read-only
        // folder, a name this filesystem will not resolve for unlink)
        // used to leave the caller reporting nothing freed and nothing
        // wrong.
        std::error_code ec;
        const auto removal = removeTree(pathFromUtf8(record.path), m_baseDirectory);
        noteNameReleased(record.path);
        if (!removal.ok() || existsAsWindowsSaysIt(longPathSafe(pathFromUtf8(record.path)), ec) || ec) {
            tellRecordStayed(record.id, removal);
            result.failed++;
            continue;
        }
        result.removed++;
        result.bytesFreed += record.sizeBytes;
    }
    return result;
}

std::uint64_t FilesystemBackupStore::releaseAutomaticBackups(std::uint64_t bytesWanted,
                                                            const std::set<std::string> &spare,
                                                            std::vector<std::string> *released)
{
    sweepDeadRecords(m_baseDirectory);
    if (bytesWanted == 0) {
        return 0;
    }
    std::vector<BackupRecord> automatic;
    for (auto &record : list()) {  // oldest first
        if (record.origin == BackupOrigin::Automatic) {
            automatic.push_back(std::move(record));
        }
    }
    // The newest automatic record is never released here, and neither is
    // anything in `spare` -- the records of the save that just finished,
    // which together are what Undo Last Save restores. A stick tight
    // enough that even those have to go is not a situation to resolve by
    // quietly deleting the only undo the user has left.
    if (automatic.size() <= 1) {
        return 0;
    }

    std::uint64_t freed = 0;
    for (size_t i = 0; i + 1 < automatic.size() && freed < bytesWanted; ++i) {
        if (spare.contains(automatic[i].id)) {
            continue;
        }
        const auto removal = removeTree(pathFromUtf8(automatic[i].path), m_baseDirectory);
        noteNameReleased(automatic[i].path);
        if (removal.ok()) {
            freed += automatic[i].sizeBytes;
            if (released) {
                released->push_back(automatic[i].id);
            }
            if (afterReleaseHook()) {
                afterReleaseHook()(automatic[i].id);
            }
        } else {
            tellRecordStayed(automatic[i].id, removal);
        }
    }
    return freed;
}

void FilesystemBackupStore::setDescription(const std::string &id, const std::string &description)
{
    fs::path dir = recordDirFor(m_baseDirectory, id);
    std::error_code ec;
    if (!fs::is_directory(dir, ec)) {
        return;
    }
    std::ofstream out(dir / DescriptionFileName, std::ios::trunc);
    out << description;
}

std::string FilesystemBackupStore::archiveFileOf(const std::string &id) const
{
    return pathToUtf8(recordDirFor(m_baseDirectory, id) / ArchiveFileName);
}

std::string FilesystemBackupStore::identityOf(const std::string &id) const
{
    std::string text = infrastructure::readWholeFile(recordDirFor(m_baseDirectory, id) / IdentityFileName).value_or(std::string());
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r' || text.back() == ' ')) {
        text.pop_back();
    }
    return text;
}

bool FilesystemBackupStore::isThere(const std::string &id) const
{
    const fs::path dir = recordDirFor(m_baseDirectory, id);
    std::error_code ec;
    return !dir.empty() && fs::symlink_status(dir, ec).type() != fs::file_type::not_found;
}

bool FilesystemBackupStore::isRestorable(const std::string &id) const
{
    const fs::path dir = recordDirFor(m_baseDirectory, id);
    std::error_code ec;
    if (!fs::is_directory(dir, ec)) {
        return false;
    }
    const Manifest manifest = readManifest(dir);
    return manifest.readable && (!manifest.entries.empty() || !manifest.absent.empty() || !manifest.moved.empty())
           && isKnownManifestVersion(manifest.version)
           && fs::is_regular_file(dir / ArchiveFileName, ec);
}

namespace
{
std::atomic<std::size_t> backedUpOpenings{0};
}

std::size_t FilesystemBackupStore::backedUpOpeningsForTesting()
{
    return backedUpOpenings.load();
}

FilesystemBackupStore::BackedUpReader FilesystemBackupStore::backedUpReader(const std::string &id) const
{
    struct Opened
    {
        Manifest manifest;
        OpenedArchive archive;
        std::map<std::string, std::size_t> byKey;  // normalized path key -> manifest index
        bool open = false;
    };
    auto opened = std::make_shared<Opened>();
    ++backedUpOpenings;
    try {
        const fs::path dir = recordDirFor(m_baseDirectory, id);
        opened->manifest = readManifest(dir);
        std::string failure;
        if (opened->manifest.readable && isKnownManifestVersion(opened->manifest.version)
            && openArchive(dir, opened->manifest.entries, &failure, opened->archive)) {
            for (std::size_t i = 0; i < opened->manifest.entries.size(); ++i) {
                opened->byKey.emplace(
                    application::normalizedPathKey(pathToUtf8(resolveRecordedPath(opened->manifest.entries[i].second))), i);
            }
            opened->open = true;
        }
    } catch (const std::exception &) {
        opened->open = false;
    }
    return [opened](const std::string &file) -> std::optional<std::string> {
        if (!opened->open) {
            return std::nullopt;
        }
        const auto it = opened->byKey.find(application::normalizedPathKey(file));
        if (it == opened->byKey.end()) {
            return std::nullopt;
        }
        try {
            return opened->archive.reader->readEntryToString(opened->archive.indexes[it->second]);
        } catch (const std::exception &) {
            return std::nullopt;
        }
    };
}

void FilesystemBackupStore::forgetLastRestore()
{
    m_lastRestoreError.clear();
    m_lastRestoreUnwritten.reset();
    m_lastRestoreStuckMove.reset();
    m_lastRestoreShortOfRoom.reset();
    m_lastRestoreBackupUnreadable = false;
    m_lastArchiveRepair.clear();
    m_lastPreRestoreId.reset();
    m_lastRestoreMoves.clear();
    m_lastRestoreLeftMoves = false;
    m_lastRestoreKept.clear();
    m_lastRestoreUncopied.clear();
    m_lastRestoreFoundDamaged.clear();
}

bool FilesystemBackupStore::restore(const std::string &id)
{
    return restoreCaught(id, false);
}

bool FilesystemBackupStore::putBackChanged(const std::string &id)
{
    return restoreCaught(id, true);
}

bool FilesystemBackupStore::restoreCaught(const std::string &id, bool onlyChanged)
{
    forgetLastRestore();
    // An answer, never an exception: the callers decide on the bool and
    // say lastRestoreError(). restoreUnguarded() catches what it can put
    // right itself (a move note that cannot be written, below); this is
    // for whatever else throws.
    try {
        return restoreUnguarded(id, onlyChanged);
    } catch (const std::exception &e) {
        m_lastRestoreError = std::string("the restore stopped: ") + e.what();
        return false;
    }
}

bool FilesystemBackupStore::mayRestoreAll(const std::vector<std::string> &ids,
                                          const std::function<bool(std::size_t, std::size_t)> &onFile, std::string *refusedAt)
{
    forgetLastRestore();
    try {
        AfterRestores after;
        std::vector<PreparedRestore> records;
        std::vector<std::string> overwritten;
        std::size_t files = 0;
        std::uint64_t used = 0;  // for good, by the restores so far
        std::uint64_t peak = 0;
        const auto willBe = [&](const fs::path &path, std::optional<std::uintmax_t> size) {
            after[application::normalizedPathKey(pathToUtf8(path))] = size;
        };
        for (const std::string &id : ids) {
            *refusedAt = id;
            PreparedRestore &record = records.emplace_back();
            if (!prepareRestore(id, record, &after)) {
                return false;
            }
            files += record.manifest.entries.size();
            overwritten.insert(overwritten.end(), record.currentPaths.begin(), record.currentPaths.end());
            std::uint64_t largest = 0;
            std::uint64_t needed = restoreSpaceNeeded(record.manifest.entries, record.opened, &after, &largest);
            // Then the stick as this restore leaves it, in its order.
            for (std::size_t i = 0; i < record.manifest.entries.size(); ++i) {
                willBe(resolveRecordedPath(record.manifest.entries[i].second),
                       record.opened.reader->entries()[record.opened.indexes[i]].size);
            }
            for (const std::string &recorded : record.manifest.absent) {
                const fs::path target = resolveRecordedPath(recorded);
                if (!record.keep.contains(application::normalizedPathKey(pathToUtf8(target)))) {
                    std::error_code ec;
                    const std::uintmax_t size = sizeNow(target, ec, &after);
                    needed += ec ? 0 : size;  // copied before it is removed
                    willBe(target, std::nullopt);
                }
            }
            for (const auto &move : record.moves) {
                willBe(move.to, std::nullopt);
                willBe(move.from, move.sizeBytes);
            }
            // The copies of what it replaced stay; the temporary file goes.
            peak = std::max(peak, used + needed);
            used += needed - largest;
        }
        if (!roomFor(peak, files, overwritten)) {
            return false;
        }
        std::size_t done = 0;
        for (std::size_t i = 0; i < records.size(); ++i) {
            *refusedAt = ids[i];
            if (!verifyArchive(records[i].manifest.entries, &m_lastRestoreError, records[i].opened,
                               [&] { return onFile(++done, files); })) {
                m_lastRestoreBackupUnreadable = true;
                return false;
            }
        }
        return true;
    } catch (const std::exception &e) {
        m_lastRestoreError = std::string("the check stopped: ") + e.what();
        return false;
    }
}

bool FilesystemBackupStore::thereNow(const fs::path &path, std::error_code &ec, const AfterRestores *after)
{
    if (after) {
        if (const auto it = after->find(application::normalizedPathKey(pathToUtf8(path))); it != after->end()) {
            return it->second.has_value();
        }
    }
    return existsAsWindowsSaysIt(longPathSafe(path), ec);
}

std::uintmax_t FilesystemBackupStore::sizeNow(const fs::path &path, std::error_code &ec, const AfterRestores *after)
{
    if (after) {
        if (const auto it = after->find(application::normalizedPathKey(pathToUtf8(path))); it != after->end()) {
            ec = it->second ? std::error_code() : std::make_error_code(std::errc::no_such_file_or_directory);
            return it->second.value_or(0);
        }
    }
    return fs::file_size(longPathSafe(path), ec);
}

bool FilesystemBackupStore::prepareRestore(const std::string &id, PreparedRestore &record, const AfterRestores *after)
{
    fs::path &dir = record.dir;
    Manifest &manifest = record.manifest;
    OpenedArchive &opened = record.opened;
    std::vector<PreparedRestore::PendingMove> &moves = record.moves;
    std::set<std::string> &keep = record.keep;
    std::vector<std::string> &currentPaths = record.currentPaths;
    dir = recordDirFor(m_baseDirectory, id);
    std::error_code ec;
    if (!fs::is_directory(dir, ec)) {
        m_lastRestoreError = "backup " + id + " is not on the stick";
        return false;
    }
    manifest = readManifest(dir);
    if (manifest.entries.empty() && manifest.absent.empty() && manifest.moved.empty()) {
        m_lastRestoreError = "backup " + id + " lists no files";
        return false;  // nothing was ever backed up for this id
    }
    if (!isKnownManifestVersion(manifest.version)) {
        // Not a shape this build wrote: refuse rather than misinterpret
        // it. This is the only reason the version line still exists.
        m_lastRestoreError = "backup " + id + " is not a record this build wrote";
        return false;
    }
    if (!manifest.readable) {
        // Restoring from the lines that did parse would put back fewer
        // files than were backed up, or put one back under a cut name.
        m_lastRestoreError = "the manifest of backup " + id + " is damaged";
        m_lastRestoreBackupUnreadable = true;
        return false;
    }

    // The archive first, before anything is copied or written: a backup
    // that is missing, damaged or short of an entry is refused with
    // nothing else done -- the pre-restore copy below used to be made
    // first, and stayed on the stick, a permanent record of files that
    // were never touched.
    if (!openArchive(dir, manifest.entries, &m_lastRestoreError, opened)) {
        m_lastRestoreBackupUnreadable = true;
        return false;
    }
    m_lastArchiveRepair = opened.repair;
    if (!m_lastArchiveRepair.empty() && m_archiveRepairLog && !after) {
        m_archiveRepairLog(m_lastArchiveRepair);
    }

    // The files the save moved, each to go back to where it was, newest
    // first: every one checked before anything is written, so a restore
    // that cannot move one of them back moves none, and writes nothing
    // else either. A move the save noted and never made (it failed right
    // after the note), or one already undone, leaves the file where it
    // was: nothing to do. A file at both ends, or at neither, is a stick
    // someone else has changed since, and guessing which copy is the file
    // is not a restore. Nor is moving a file of another size than the one
    // the save moved: a rekordbox export or a person has put another file
    // there since. A note from before sizes were recorded is taken as it
    // stands, as it always was.
    for (std::size_t i = manifest.moved.size(); i > 0; --i) {
        const MovedNote &note = manifest.moved[i - 1];
        const fs::path from = resolveRecordedPath(note.from);
        const fs::path to = resolveRecordedPath(note.to);
        if (m_leaveOnStick.contains(application::normalizedPathKey(pathToUtf8(to)))) {
            continue;
        }
        std::error_code fromEc;
        std::error_code toEc;
        const bool atFrom = thereNow(from, fromEc, after);
        const bool atTo = thereNow(to, toEc, after);
        if (fromEc || toEc) {
            m_lastRestoreError = "could not tell whether " + pathToUtf8(fromEc ? from : to) + " is there ("
                                 + (fromEc ? fromEc : toEc).message() + "). It was not moved back; check that Seabass "
                                 "may read that folder on the stick, then restore again";
            return false;
        }
        const auto listed = [&](const fs::path &path, const std::string &recorded) {
            return application::normalizedPathKey(pathToUtf8(resolveRecordedPath(recorded)))
                   == application::normalizedPathKey(pathToUtf8(path));
        };
        const bool madeNew = std::any_of(manifest.absent.begin(), manifest.absent.end(),
                                         [&](const std::string &recorded) { return listed(from, recorded); });
        if (atFrom && !atTo) {
            // Never moved, or already back. Set aside and deleted since, or
            // back already: what has the name now is all there is of it, so
            // it is not removed as the file the save made.
            if (madeNew) {
                keep.insert(application::normalizedPathKey(pathToUtf8(from)));
                m_lastRestoreKept.push_back(pathToUtf8(from));
                if (m_archiveRepairLog && !after) {
                    m_archiveRepairLog(pathToUtf8(from) + " is kept: the file it took the place of is no longer at "
                                       + pathToUtf8(to));
                }
            }
            continue;
        }
        // Moved aside for a new file under its name (SaveContext::setAside()):
        // the record holds that name as absent too, so the new one is
        // removed below, before this one goes back.
        const bool replaced = atFrom && atTo && madeNew;
        // The way back of such a restore would write the new file over the
        // one that could not be read, before moving it.
        if (atTo && std::any_of(manifest.entries.begin(), manifest.entries.end(),
                                [&](const auto &entry) { return listed(to, entry.second); })) {
            m_lastRestoreError = pathToUtf8(to) + " is as it was before Seabass made a new one: it could not be read, "
                                 "and this would write over it. To have a new one again, run Analyse again for its track";
            return false;
        }
        if (atFrom == atTo && !replaced) {
            m_lastRestoreStuckMove = {pathToUtf8(from), pathToUtf8(to), atFrom};
            m_lastRestoreError = atFrom ? pathToUtf8(from) + " and " + pathToUtf8(to) + " are both there, so which "
                                              "is the file the save moved cannot be told"
                                        : pathToUtf8(to) + ", which the backed-up save moved there, is gone";
            return false;
        }
        std::error_code sizeEc;
        const std::uintmax_t size = sizeNow(to, sizeEc, after);
        if (sizeEc) {
            m_lastRestoreError = "could not read the size of " + pathToUtf8(to) + ": " + sizeEc.message();
            return false;
        }
        if (note.sizeBytes && size != *note.sizeBytes
            && !m_moveBackChanged.contains(application::normalizedPathKey(pathToUtf8(to)))) {
            m_lastRestoreError = pathToUtf8(to) + " is " + std::to_string(size) + " bytes, and the file the save moved "
                                 "there was " + std::to_string(*note.sizeBytes)
                                 + " bytes: another file has been put there since, so it is not moved away";
            return false;
        }
        moves.push_back({from, to, size});
    }

    // Preserve the "always back up before writing" invariant for restore
    // itself: the current on-disk contents of every target path get their
    // own backup (label "pre-restore") before being overwritten. Same for
    // both layouts -- it is keyed on the recorded original path, which v3
    // did not change.
    for (const auto &[onDisk, originalPath] : manifest.entries) {
        const fs::path target = resolveRecordedPath(originalPath);
        // A file whose stat FAILS is included, not dropped. This list is
        // what gets copied aside before the restore overwrites anything,
        // so a target that is there but could not be examined must be
        // protected rather than quietly written over -- and it is also
        // what the free-space check is computed from.
        std::error_code existsEc;
        if (thereNow(target, existsEc, after) || existsEc) {
            currentPaths.push_back(pathToUtf8(target));
        }
    }
    // A file the record holds as absent is removed below, so what is
    // there now is kept the same way.
    for (const std::string &recorded : manifest.absent) {
        const fs::path target = resolveRecordedPath(recorded);
        const std::string key = application::normalizedPathKey(pathToUtf8(target));
        if (m_leaveOnStick.contains(key)) {
            keep.insert(key);
        }
        if (keep.contains(key)) {
            continue;
        }
        std::error_code existsEc;
        if (thereNow(target, existsEc, after) || existsEc) {
            currentPaths.push_back(pathToUtf8(target));
        }
    }
    return true;
}

void FilesystemBackupStore::keepOnlyChanged(PreparedRestore &record) const
{
    auto &entries = record.manifest.entries;
    auto &indexes = record.opened.indexes;
    // A database and its -wal and -journal are one: what is put back of them
    // is all of one moment.
    const auto databaseOf = [](std::string path) {
        for (const std::string_view sidecar : {std::string_view("-wal"), std::string_view("-journal")}) {
            if (path.ends_with(sidecar)) {
                path.resize(path.size() - sidecar.size());
                break;
            }
        }
        return path;
    };
    std::set<std::string> recorded;
    for (const auto &[name, path] : entries) {
        recorded.insert(pathToUtf8(resolveRecordedPath(path)));
    }
    std::set<std::string> changed;
    for (std::size_t i = 0; i < entries.size(); ++i) {
        const std::string file = pathToUtf8(resolveRecordedPath(entries[i].second));
        const std::string whole = databaseOf(file);
        if (changed.contains(whole)) {
            continue;
        }
        std::error_code ec;
        const std::uintmax_t size = fs::file_size(longPathSafe(pathFromUtf8(file)), ec);
        bool same = !ec && size == record.opened.reader->entries()[indexes[i]].size;
        if (same) {
            const std::optional<std::string> now = readWholeFile(pathFromUtf8(file));
            same = now && *now == record.opened.reader->readEntryToString(indexes[i]);
        }
        if (same && file.ends_with(".db")) {
            for (const char *sidecar : {"-wal", "-journal"}) {
                std::error_code sideEc;
                const bool there = existsAsWindowsSaysIt(longPathSafe(pathFromUtf8(file + sidecar)), sideEc) || sideEc;
                same = same && (!there || recorded.contains(file + sidecar));
            }
        }
        if (!same) {
            changed.insert(whole);
        }
    }
    std::vector<std::pair<std::string, std::string>> entriesLeft;
    std::vector<std::size_t> indexesLeft;
    for (std::size_t i = 0; i < entries.size(); ++i) {
        if (changed.contains(databaseOf(pathToUtf8(resolveRecordedPath(entries[i].second))))) {
            entriesLeft.push_back(entries[i]);
            indexesLeft.push_back(indexes[i]);
        }
    }
    entries = std::move(entriesLeft);
    indexes = std::move(indexesLeft);
}

bool FilesystemBackupStore::restoreUnguarded(const std::string &id, bool onlyChanged)
{
    PreparedRestore record;
    if (!prepareRestore(id, record, nullptr)) {
        return false;
    }
    if (onlyChanged) {
        keepOnlyChanged(record);
    }
    const fs::path &dir = record.dir;
    const Manifest &manifest = record.manifest;
    const OpenedArchive &opened = record.opened;
    const std::vector<PreparedRestore::PendingMove> &moves = record.moves;
    const std::set<std::string> &keep = record.keep;
    std::vector<std::string> &currentPaths = record.currentPaths;

    // Refused up front when the stick cannot hold it: putting the files
    // back writes each one whole beside the old (writeFileDurablyAtomic,
    // a temporary file then a rename) and first keeps a copy of what it
    // overwrites, so the room it needs is known before it starts. On a
    // nearly full stick that copy used to be the thing that made the
    // restore impossible, and the failure then read as a damaged backup
    // (issue #27).
    if (!onlyChanged
        && !roomFor(restoreSpaceNeeded(manifest.entries, opened), manifest.entries.size(), currentPaths)) {
        return false;
    }
    // Only now inflate every entry to check it: a record refused for space
    // (a large sync, on a USB 2 stick) is refused without that wait.
    if (!verifyArchive(manifest.entries, &m_lastRestoreError, opened)) {
        m_lastRestoreBackupUnreadable = true;
        return false;
    }
    if (!onlyChanged && (!currentPaths.empty() || !moves.empty())) {
        // The user asked for this restore, so the copy of what it is
        // about to overwrite is theirs and Seabass never releases it. A
        // move it undoes is noted there the other way round, so the
        // restore can itself be undone. None when there is nothing to
        // copy and nothing to move: an empty record nothing removes.
        //
        // A file that is damaged on the stick has no copy to keep: it is
        // left out, named (lastRestoreUncopied()), and replaced all the
        // same, or it would stop the very restore that mends it (#295).
        // Any other file that does not read still refuses the restore.
        const auto damaged = [this, &dir](const std::string &file) {
            if (damageReading(file).empty() || !recordStillThere(dir)) {
                return false;
            }
            if (m_mayReplaceDamaged && !m_mayReplaceDamaged->contains(application::normalizedPathKey(file))) {
                m_lastRestoreFoundDamaged = file;
                return false;
            }
            m_lastRestoreUncopied.push_back(file);
            return true;
        };
        try {
            BackupRecord copy = makeRecord(currentPaths, "pre-restore", {}, BackupOrigin::UserRequested, damaged);
            // A database left out takes its sidecars along. Alone in the
            // record, a -wal would be put back beside another generation of
            // its database and replayed over it: restoreFromArchive() clears
            // them only for a database it writes. Made again, since which
            // files do not read is known only now.
            std::set<std::string> leftOut;
            for (const std::string &file : m_lastRestoreUncopied) {
                leftOut.insert(application::normalizedPathKey(file));
                if (pathFromUtf8(file).extension() == ".db") {
                    for (const char *sidecar : {"-wal", "-shm", "-journal"}) {
                        leftOut.insert(application::normalizedPathKey(file + sidecar));
                    }
                }
            }
            const auto isLeftOut = [&leftOut](const std::string &file) {
                return leftOut.contains(application::normalizedPathKey(file));
            };
            if (std::any_of(copy.filePaths.begin(), copy.filePaths.end(), [&](const std::string &recorded) {
                    return isLeftOut(pathToUtf8(resolveRecordedPath(recorded)));
                })) {
                if (!removeUnnamed(copy.id)) {
                    throw std::runtime_error("the copy " + copy.id + " holds the log of a damaged database and could not be removed");
                }
                std::vector<std::string> sidecars;
                std::erase_if(currentPaths, [&](const std::string &file) {
                    if (!isLeftOut(file)) {
                        return false;
                    }
                    if (std::find(m_lastRestoreUncopied.begin(), m_lastRestoreUncopied.end(), file) == m_lastRestoreUncopied.end()) {
                        sidecars.push_back(file);
                    }
                    return true;
                });
                m_lastRestoreUncopied.insert(m_lastRestoreUncopied.end(), sidecars.begin(), sidecars.end());
                copy = makeRecord(currentPaths, "pre-restore", {}, BackupOrigin::UserRequested, damaged);
            }
            if (copy.filePaths.empty() && moves.empty()) {
                removeUnnamed(copy.id); // every file was left out
            } else {
                m_lastPreRestoreId = copy.id;
            }
        } catch (const std::exception &e) {
            m_lastRestoreError = std::string("could not keep a copy of what the restore would overwrite: ") + e.what();
            return false;
        }
    }

    std::size_t filesWritten = 0;
    // Each file put back or removed is said to the caller (#482): a restore
    // of many files is a long wait, and silence through it looks stuck.
    // Said after the file, so nothing about what is written, in which
    // order or when it is flushed changes.
    const std::size_t filesToDo = manifest.entries.size() + manifest.absent.size();
    std::size_t filesDone = 0;
    const auto afterFile = [&] {
        ++filesDone;
        if (m_restoreProgress) {
            m_restoreProgress(filesDone, filesToDo);
        }
    };
    bool restored = restoreFromArchive(dir, opened, manifest.entries, &m_lastRestoreError, &filesWritten, afterFile);
    // Then the files the record says were not there: the save created
    // them, and the stick it gives back has none. After the entries, so a
    // restore refused for a damaged entry removes nothing.
    for (std::size_t i = 0; restored && i < manifest.absent.size(); ++i) {
        const fs::path target = resolveRecordedPath(manifest.absent[i]);
        if (keep.contains(application::normalizedPathKey(pathToUtf8(target)))) {
            afterFile();  // kept is done too: the last step says all of them
            continue;
        }
        if (beforeRemovalHook()) {
            beforeRemovalHook()(pathToUtf8(target));
        }
        std::error_code existsEc;
        if (!existsAsWindowsSaysIt(longPathSafe(target), existsEc) && !existsEc) {
            // Gone already -- or the stick is gone with it, which is a
            // pulled stick and a file still on it. removeEntry() answers
            // "gone" for both; the record on the stick tells them apart.
            if (recordStillThere(dir)) {
                afterFile();
                continue;
            }
            m_lastRestoreError = removalLostStick(manifest.absent[i], target);
            restored = false;
            break;
        }
        if (beforeRemoveEntryHook()) {
            beforeRemoveEntryHook()(pathToUtf8(target));
        }
        std::string removeFailure;
        const bool watched = m_libraryWatch && m_libraryWatch->watches(pathToUtf8(target));
        // Asked again before every try to remove it: another program may
        // have opened and written it since, or while Seabass waited (#577).
        const auto asLastSeen = [&] { return m_libraryWatch->mayReplace(pathToUtf8(target), removeFailure); };
        if (!libraryAsLastSeen(target, removeFailure)
            || (watched && !infrastructure::removeWhileOpen(pathToUtf8(target), removeFailure, asLastSeen))) {
            m_lastRestoreUnwritten = unwritten(target, dir);
            m_lastRestoreUnwritten->toRemove = true;
            if (recordStillThere(dir) && !notWrittenForWantOfALook() && !lastReplaceFoundFileOpen() && !removeFailure.empty()) {
                // Tried, and refused by the stick: nothing was to be written.
                m_lastRestoreUnwritten->why = removeFailure;
            }
            m_lastRestoreError = "could not remove " + pathToUtf8(target) + lastReplaceNote() + ", which the backed-up save created"
                                 + (removeFailure.empty() ? std::string() : ": " + removeFailure);
            restored = false;
            break;
        }
        if (!watched && !infrastructure::removeWhileOpen(pathToUtf8(target), removeFailure)) {
            m_lastRestoreError = "could not remove " + pathToUtf8(target) + lastReplaceNote()
                                 + ", which the backed-up save created"
                                 + (removeFailure.empty() ? std::string() : ": " + removeFailure);
            restored = false;
            break;
        }
        // The same look after the removal: a stick pulled between the look
        // above and the removal leaves the file on it, and removeEntry()
        // has just answered "gone" for it. Only a removal with the stick
        // still there counts as removed (#297).
        if (!recordStillThere(dir)) {
            m_lastRestoreError = removalLostStick(manifest.absent[i], target);
            restored = false;
            break;
        }
        ++filesWritten;
        if (watched) {
            m_libraryWatch->look(pathToUtf8(target));
        }
        afterFile();
    }
    // Then the moves checked above. Each noted in the pre-restore record
    // BEFORE it is made, as a save notes its own (SaveContext::noteMoved),
    // so a crash between the two leaves a note of a move that did not
    // happen, which is nothing to do. All or nothing: a note that cannot
    // be written or a rename that fails moves back what this restore had
    // already moved, before it answers.
    std::vector<const PreparedRestore::PendingMove *> made;
    std::vector<std::string> renamed;  // under both names
    for (const PreparedRestore::PendingMove &move : moves) {
        if (!restored) {
            break;
        }
        try {
            if (beforeRestoreMoveHook() && m_lastPreRestoreId) {
                beforeRestoreMoveHook()(pathToUtf8(m_baseDirectory / pathFromUtf8(*m_lastPreRestoreId)), made.size());
            }
            if (m_lastPreRestoreId) {
                recordMoved(*m_lastPreRestoreId, pathToUtf8(move.to), pathToUtf8(move.from), move.sizeBytes);
            }
        } catch (const std::exception &e) {
            m_lastRestoreError = "could not note moving " + pathToUtf8(move.to) + " back, so it was not moved: " + e.what();
            restored = false;
            break;
        }
        std::error_code moveEc;
        paths::makeFolderOnStick(move.from.parent_path(), m_stickRoot, moveEc, &m_rootAsGiven);
        moveEc.clear();  // refused or not, the move below says what came of it
        // Looked at above, but other files were restored since, and a rename
        // writes over what has the name.
        if (existsAsWindowsSaysIt(longPathSafe(move.from), moveEc) || moveEc) {
            m_lastRestoreError = "could not move " + pathToUtf8(move.to) + " back to " + pathToUtf8(move.from) + ": "
                                 + (moveEc ? moveEc.message() : "another file has been put there since");
            restored = false;
            break;
        }
        if (!retryWhileOpen(pathToUtf8(move.to), [&] {
                infrastructure::renameEntry(move.to, move.from, moveEc);
                return !moveEc;
            })) {
            m_lastRestoreError = "could not move " + pathToUtf8(move.to) + " back to " + pathToUtf8(move.from)
                                 + lastReplaceNote() + ": "
                                 + moveEc.message();
            restored = false;
            break;
        }
        made.push_back(&move);
        renamed.insert(renamed.end(), {pathToUtf8(move.from), pathToUtf8(move.to)});
    }
    if (!restored && !made.empty()) {
        std::vector<std::string> stuck;
        const PuttingBack now;
        for (auto it = made.rbegin(); it != made.rend(); ++it) {
            std::error_code backEc;
            if (!retryWhileOpen(pathToUtf8((*it)->from), [&] {
                    infrastructure::renameEntry((*it)->from, (*it)->to, backEc);
                    return !backEc;
                })) {
                stuck.push_back(pathToUtf8((*it)->from) + " (" + backEc.message() + ")");
                // For the caller's own rollback, which tries again.
                m_lastRestoreMoves.push_back({pathToUtf8((*it)->to), pathToUtf8((*it)->from), (*it)->sizeBytes});
            }
        }
        if (!stuck.empty()) {
            // Said, not hidden: these files are where the half-done
            // restore put them, and the record of this restore notes them.
            m_lastRestoreLeftMoves = true;
            filesWritten += stuck.size();
            m_lastRestoreError += "; and " + std::to_string(stuck.size())
                                  + " file(s) it had moved back could not be returned to where they were: ";
            for (size_t i = 0; i < stuck.size(); ++i) {
                m_lastRestoreError += (i == 0 ? "" : ", ") + stuck[i];
            }
        }
        made.clear();
    }
    // Once for all of them, also when they were moved back again.
    fsyncDirectoriesContaining(renamed);
    // A move is Seabass's own work: an older backup may put back a file under
    // either name.
    for (const std::string &file : renamed) {
        if (m_libraryWatch && m_libraryWatch->watches(file)) {
            m_libraryWatch->look(file);
        }
    }
    for (const PreparedRestore::PendingMove *move : made) {
        m_lastRestoreMoves.push_back({pathToUtf8(move->to), pathToUtf8(move->from), move->sizeBytes});
    }
    if (!restored && filesWritten == 0 && m_lastPreRestoreId) {
        // Nothing was overwritten, so the copy protects nothing -- and on
        // a stick that has just run out of room it would be the thing
        // taking the room. Once a file has been put back it stays: it is
        // the last safe state if the caller's rollback fails too.
        removeUnnamed(*m_lastPreRestoreId);
        m_lastPreRestoreId.reset();
    }
    return restored;
}

bool FilesystemBackupStore::roomFor(std::uint64_t needed, std::size_t files, const std::vector<std::string> &overwritten)
{
    // Measured on every volume involved -- the backups directory's, and
    // each target's, since a recorded path can be absolute and off the
    // stick -- and the smallest counts. A volume that cannot be measured is
    // left out rather than read as full, also one that gives a size of zero:
    // before this check existed such a restore simply ran, and a write that
    // then fails still says so.
    std::optional<std::uint64_t> available;
    const auto measure = [&](const fs::path &path) {
        if (const auto bytes = availableBytes(path)) {
            available = std::min(available.value_or(*bytes), *bytes);
        }
    };
    measure(m_baseDirectory);
    for (const std::string &path : overwritten) {
        measure(pathFromUtf8(path).parent_path());
    }
    if (roomForTesting()) {
        available = roomForTesting();
    }
    if (available && *available < needed) {
        m_lastRestoreShortOfRoom = {needed, *available};
        m_lastRestoreError = "not enough space on the stick to put " + std::to_string(files) +
                             " file(s) back: needs about " + megabytes(needed) + " MB, " + megabytes(*available) +
                             " MB free";
        return false;
    }
    return true;
}

bool FilesystemBackupStore::openArchive(const fs::path &dir, const std::vector<std::pair<std::string, std::string>> &entries,
                                        std::string *failure, OpenedArchive &opened) const
{
    std::error_code ec;
    if (!fs::exists(dir / ArchiveFileName, ec)) {
        *failure = "the backup's archive is missing";
        return false;
    }
    try {
        opened.file = std::make_unique<stick_backup::PosixArchiveFile>(dir / ArchiveFileName,
                                                                        stick_backup::PosixArchiveFile::OpenMode::ReadOnly);
        std::string openError;
        opened.reader = stick_backup::Zip64Reader::tryOpen(*opened.file, &openError);
        if (!opened.reader.has_value()) {
            // A torn append (see recordedLength()): the part recorded
            // before it is read and restored, and the tear is said.
            // Anything else is damage, refused in the reader's words.
            const std::optional<std::uint64_t> recorded = recordedLength(*opened.file, entries);
            if (!recorded) {
                *failure = "the backup's archive is damaged: " + openError;
                return false;
            }
            opened.recordedPart = std::make_unique<ArchivePrefix>(*opened.file, *recorded);
            opened.reader = stick_backup::Zip64Reader::open(*opened.recordedPart);
            opened.repair = tornAppendNote(pathToUtf8(dir.filename()), openError, opened.file->size(), *recorded,
                                           entries.size());
        }
        for (const auto &[entryName, originalPath] : entries) {
            auto index = opened.reader->findEntry(entryName);
            if (!index.has_value()) {
                *failure = "the backup's archive lacks " + entryName;
                return false;
            }
            opened.indexes.push_back(*index);
        }
    } catch (const std::exception &e) {
        *failure = std::string("the backup's archive cannot be read: ") + e.what();
        return false;
    }
    return true;
}

bool FilesystemBackupStore::verifyArchive(const std::vector<std::pair<std::string, std::string>> &entries,
                                          std::string *failure, const OpenedArchive &opened,
                                          const std::function<bool()> &onFile) const
{
    try {
        for (std::size_t i = 0; i < entries.size(); ++i) {
            if (!opened.reader->verifyCrc(opened.indexes[i])) {
                *failure = entries[i].first + " in the backup's archive is damaged (checksum)";
                return false;
            }
            if (onFile && !onFile()) {
                *failure = "cancelled";
                return false;
            }
        }
    } catch (const std::exception &e) {
        *failure = std::string("the backup's archive cannot be read: ") + e.what();
        return false;
    }
    return true;
}

std::uint64_t FilesystemBackupStore::restoreSpaceNeeded(const std::vector<std::pair<std::string, std::string>> &entries,
                                                        const OpenedArchive &opened, const AfterRestores *after,
                                                        std::uint64_t *largestFile) const
{
    // A plain sum of what comes back plus what is there now overstated the
    // peak by about half -- the pre-restore copy is deflated, and each file
    // is renamed into place before the next temporary is written -- and
    // refused undos that would have fitted. The bound here is what the
    // peak cannot exceed: the copy at the files' own size, one temporary
    // file the size of the largest entry, and the clusters the files that
    // come back bigger, or are gone now, take for good. Whole old files come
    // back, so their sizes are known and nothing is guessed.
    //
    // For each file its two entries in the archive and its line in the
    // manifest, well under 1 KB. Once: a cluster each for the record's folder,
    // the end of its archive, its manifest, the note of the undo, the lock
    // that keeps others from writing, the end of the log, and the end of the
    // temporary file.
    constexpr std::uint64_t HeadroomPerFile = 1024;
    constexpr std::uint64_t HeadroomBase = 7 * ClusterGrowth::LargestCluster;
    std::error_code ec;
    std::uint64_t current = 0;
    std::uint64_t largest = 0;
    ClusterGrowth growth;
    std::set<fs::path> foldersGone;
    for (std::size_t i = 0; i < entries.size(); ++i) {
        const std::uint64_t comesBack = opened.reader->entries()[opened.indexes[i]].size;
        const fs::path target = resolveRecordedPath(entries[i].second);
        // One question, one answer. This used to be is_regular_file()
        // and then file_size(), two stats sharing one error_code, and
        // when the file went between them the second came back as
        // uintmax_t(-1) with nothing reading `ec`: `current` wrapped
        // round to one byte less and the growth got nothing for a file
        // that comes back whole. The estimate went DOWN by the size of
        // that file, and this is the figure that decides whether a
        // restore is refused for space. file_size() alone fails for
        // anything that is not a regular file, which is all the first
        // stat was asking; a size it cannot give is read as nothing
        // there, the same as before for a file that is absent.
        const std::uintmax_t measured = sizeNow(target, ec, after);
        const std::uint64_t sizeThere = ec ? 0 : measured;
        current += sizeThere;
        largest = std::max(largest, comesBack);
        growth.add(sizeThere, comesBack);
        std::error_code folderEc;
        if (ec && !fs::exists(longPathSafe(target.parent_path()), folderEc) && !folderEc) {
            foldersGone.insert(target.parent_path());
        }
    }
    // An analysis file's folder is alone in one of its own.
    growth.addFolders(2 * foldersGone.size());
    if (largestFile) {
        *largestFile = largest;
    }
    return current + largest + growth.bytes() + HeadroomBase + HeadroomPerFile * entries.size();
}

std::optional<std::uint64_t> FilesystemBackupStore::restoreSpaceNeeded(const std::string &id) const
{
    const fs::path dir = recordDirFor(m_baseDirectory, id);
    if (dir.empty()) {
        return std::nullopt;
    }
    const Manifest manifest = readManifest(dir);
    OpenedArchive opened;
    std::string ignored;
    if (!openArchive(dir, manifest.entries, &ignored, opened)) {
        return std::nullopt;  // a figure without the archive's sizes would read as a real one
    }
    return restoreSpaceNeeded(manifest.entries, opened);
}

bool FilesystemBackupStore::remove(const std::string &id)
{
    const bool removed = removeUnnamed(id);
    if (removed) {
        noteNameReleased(pathToUtf8(recordDirFor(m_baseDirectory, id)));
    }
    return removed;
}

bool FilesystemBackupStore::removeUnnamed(const std::string &id)
{
    fs::path dir = recordDirFor(m_baseDirectory, id);
    if (dir.empty()) {
        std::fprintf(stderr,
                     "backup store: \"%s\" was not removed: it is not the name of a backup in this store (a separator, "
                     "\".\" or \"..\" in it, or empty). Nothing needs doing.\n",
                     id.c_str());
        return false;
    }
    std::error_code ec;
    if (!fs::is_directory(dir, ec)) {
        return false;
    }
    // A failed removal used to answer "> 0" (remove_all's -1), and so to
    // report a removal that did not happen. discardBackupsTakenThisSave()
    // counts what it removed against what stayed, and both sides of that
    // count came from here. removeTree() tells the failure, and does not
    // follow a link out of the record. Nor into one: recordDirFor() keeps
    // an id to one name in the store, and removeTree(dir, base) refuses a
    // link on the way should anything else ever build the path.
    const auto removal = removeTree(dir, m_baseDirectory);
    if (!removal.ok()) {
        tellRecordStayed(id, removal);
    }
    return removal.ok() && removal.removed > 0;
}

}  // namespace seabass::infrastructure::backup
