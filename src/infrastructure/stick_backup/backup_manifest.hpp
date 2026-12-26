// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "infrastructure/hashing/sha256.hpp"

namespace seabass::infrastructure::stick_backup
{

inline constexpr std::string_view ManifestEntryName = "SEABASS-MANIFEST.tsv";
// The comment at the end of an archive whose names are as the stick stores
// them (#489). A backup a Mac made before held every accented name
// decomposed, whatever the stick had. Seabass 1.0 reads past it and writes
// none, so its update takes it away.
inline constexpr std::string_view NamesAsStoredMark = "Seabass: names as stored";

// Written into a backup only when the run that made it could not read
// everything off the stick: what was lost, and why. Plain text, readable
// with `unzip -p backup.zip SEABASS-SALVAGE.txt` on a machine that has
// never heard of Seabass, which is the point -- a salvage backup is the
// one somebody reads in a hurry.
//
// Archive metadata, not stick content: like the manifest, it is never
// restored onto a stick.
inline constexpr std::string_view SalvageLogEntryName = "SEABASS-SALVAGE.txt";

// True for the entries that describe the archive rather than belonging
// to the library inside it. One list, so a reader and a writer cannot
// disagree about which is which.
inline bool isArchiveMetadataEntry(std::string_view name)
{
    return name == ManifestEntryName || name == SalvageLogEntryName;
}

enum class BackupStatus
{
    Complete,
    PartialCancelled,   // user stopped it and chose "keep for later"
    PartialConflict,    // Engine DJ / rekordbox appeared mid-run; DB set skipped
    PartialDbTooLarge,  // DB set refused (> 1 GiB); everything else captured
    PartialSkipped,     // some files could not be read (open failed, changed while read, unwalkable); the rest captured
};

std::string_view toString(BackupStatus status);
std::optional<BackupStatus> backupStatusFromString(std::string_view text);

struct ManifestRow
{
    enum class Kind
    {
        File,
        Directory
    };
    Kind kind = Kind::File;
    std::string path;  // archive-relative, forward slashes, no trailing '/'
    std::uint64_t size = 0;
    std::int64_t mtimeUnix = 0;
    hashing::Sha256Digest sha256{};  // files only
    // Free-form per-row data; today the SQLite DB-set fingerprint on
    // `.db` / `-wal` / `-journal` rows, empty otherwise.
    std::string extra;
    // The entry's ZIP CRC32 (files only). Redundant with the central
    // directory on purpose: together with path, size and mtime it makes
    // the manifest a complete second copy of every CD field that matters,
    // so damage to a carried entry's CD record is caught without
    // re-reading its data.
    std::uint32_t crc32 = 0;
    // What this file was on the stick, when the archive holds less of it
    // than that: a salvage read that stopped part-way. Zero means the
    // entry is whole, which is every row a healthy stick produces.
    //
    // Both numbers are needed and neither can be dropped. `size` is what
    // the archive holds, so a restore knows how many bytes to write;
    // this is what the file was, so anything reading the backup can say
    // how much is missing instead of presenting a truncated file as
    // complete. A restore that writes 4 MB of a 9 MB track over a good
    // copy, silently, is the failure this exists to prevent.
    std::uint64_t salvagedFromSize = 0;
    // The stick-side size and mtime of a database whose archive entry was
    // rewritten after capture (by a vacuum): `size` and `mtimeUnix` then
    // describe the archive's bytes, and these describe the stick's file,
    // so the stat diff can still carry a stick database that has not
    // changed since. Zero: the row describes the stick as it was captured,
    // which is every row except a rewritten one.
    std::uint64_t stickSize = 0;
    std::int64_t stickMtimeUnix = 0;
};

// One run's worth of "what this update did", kept so a backup can say
// how it got to be what it is.
//
// The header describes only the newest generation: an update overwrites
// createdAtUnix, status and the counts, and what the previous runs did is
// gone. For an archive that is updated for months that is most of its
// story -- when it last actually changed, whether a run came off a
// damaged stick, which one was taken before the gig. Each commit appends
// one of these and carries the older ones forward.
struct GenerationRow
{
    std::int64_t createdAtUnix = 0;
    BackupStatus status = BackupStatus::Complete;
    std::size_t added = 0;
    std::size_t changed = 0;
    std::size_t removed = 0;
    // Read off the stick during this run. Deliberately not the archive's
    // resulting size: the manifest is serialized inside commit(), so a
    // generation cannot know how big it made the file, and a field that
    // is always zero is worse than one that is not there.
    std::uint64_t bytesRead = 0;
    // What the backup was called at the time, so a rename does not
    // rewrite history.
    std::string userName;
};

// How many generations an archive remembers. A backup updated nightly
// for a year would otherwise carry 365 rows in a file that is read on
// every open; the oldest are dropped first. Nothing depends on a row
// being present, so losing the tail costs only the display.
inline constexpr std::size_t MaxGenerationRows = 50;

// What parse() says, at the start of its error, about a manifest written
// in a format version this Seabass does not know: one a newer Seabass
// wrote. Not damage, and never to be reported as such.
inline constexpr std::string_view UnsupportedManifestVersionError = "unsupported manifest version";

inline bool isUnsupportedManifestVersion(std::string_view parseError)
{
    return parseError.substr(0, UnsupportedManifestVersionError.size()) == UnsupportedManifestVersionError;
}

// What a person is told about such a backup, wherever it is opened: it is
// whole, only too new, so nothing suggests deleting it.
inline constexpr std::string_view NewerSeabassBackupMessage =
    "This backup was made by a newer Seabass. Update Seabass to use it.";

// What a writer says when the manifest's CRC is wrong but its text still
// parses unchecked: all the music is still in there, so the backup can
// still be restored -- what refuses is changing it, never "cannot be
// recovered".
inline constexpr std::string_view DamagedManifestRefusal =
    "This backup's list of files is damaged, so Seabass does not change it. It can still be restored.";

// The archive's own index of what it holds, written as the last entry
// before the central directory on every update. It is the integrity
// layer ZIP lacks: the central directory has no checksum of its own, so
// a flipped byte in a CD filename would otherwise restore a file under
// the wrong name with every byte "correct". It is also the stat-diff's
// picture of the previous backup.
//
// Format: tab-separated text, one row per line, so it stays readable via
// `unzip -p backup.zip SEABASS-MANIFEST.tsv` and needs no JSON library.
//
//   seabass-stick-manifest<TAB>version<TAB>stickIdentifier<TAB>label<TAB>status<TAB>createdAtUnix[<TAB>libraryFingerprint[<TAB>sourceReadOnly[<TAB>userName]]]
//   g<TAB>createdAtUnix<TAB>status<TAB>added<TAB>changed<TAB>removed<TAB>bytesRead<TAB>userName
//   f<TAB>path<TAB>size<TAB>mtimeUnix<TAB>crc32hex<TAB>sha256hex<TAB>extra[<TAB>salvagedFromSize[<TAB>stickSize<TAB>stickMtimeUnix]]
//   d<TAB>path<TAB>0<TAB>mtimeUnix<TAB><TAB><TAB>
//   ...
//   #sha256<TAB>hex-of-everything-above
//
// Text fields escape tab, newline and backslash as \t \n \\ -- the only
// three characters that could break the row grammar.
struct BackupManifest
{
    // Version 2 added the stick-side stat (fields nine and ten of an `f`
    // row) a vacuum writes on the rows it rewrote. A manifest is written
    // as version 2 only when a row carries it, and as version 1 otherwise,
    // so a backup that was never vacuumed stays readable by Seabass 1.0.x;
    // a vacuumed one is refused there as an unsupported version, not as a
    // malformed manifest. Both versions are read.
    static constexpr int FormatVersion = 2;
    static constexpr int FormatVersionWithoutStickStat = 1;
    // The version serialize() writes for this manifest.
    int formatVersion() const;

    std::string stickIdentifier;
    std::string stickLabel;
    BackupStatus status = BackupStatus::Complete;
    std::int64_t createdAtUnix = 0;
    // domain::LibraryFingerprint::serialize() of the library as backed
    // up; empty for backups written before it existed or when the library
    // could not be read. Opaque here: only the domain parses it.
    std::string libraryFingerprint;
    // The stick was mounted read-only when this was taken: a damaged
    // filesystem the kernel had already refused writes to. What was read
    // off it is whatever survived, so the backup is an emergency copy and
    // says so wherever it is offered -- restoring one over a working
    // library is a last resort, not an ordinary restore.
    bool sourceReadOnly = false;

    // What the person called this backup, free text, empty when they
    // never named one. "before the Berlin gig", not a filename.
    //
    // It lives here, inside the archive, rather than in the archive's
    // name, because the name is identity: <stick label>.zip is how a
    // backup is matched to its stick, and the .journal, .lock and
    // .compacting siblings are derived from it by appending a suffix.
    // Renaming the file would break all of that, and orphan the
    // .seabass-backup-source marker, which stores the absolute path.
    //
    // The cost of keeping it here is that changing it means rewriting
    // the manifest, and there is no way to replace one entry in a zip --
    // compacting builds a whole new archive and needs the free space to
    // do it. So this is set when a backup is written; a later rename
    // reads from a sibling file that wins over this one, which is the
    // only way to rename a multi-gigabyte archive for free.
    std::string userName;
    // Oldest first; at most MaxGenerationRows.
    std::vector<GenerationRow> generations;
    std::vector<ManifestRow> rows;

    std::string serialize() const;

    // Verifies the trailer hash and the grammar; any problem yields nullopt
    // with the reason in `error`. Never trust a manifest that fails this.
    static std::optional<BackupManifest> parse(std::string_view text, std::string *error = nullptr);

    const ManifestRow *findRow(std::string_view path) const;

    // The last update did not finish, and the library of the last complete
    // run is whole in this backup, with perhaps some new music beside it.
    // When that run was; 0 when the log does not go back that far.
    //
    // Recorded as PartialSkipped in the header while the last generation says
    // PartialCancelled. Nothing else writes the two apart, and Seabass 1.0.x
    // reads it as an incomplete backup.
    std::optional<std::int64_t> wholeLibraryFrom() const;
    // The libraries whose database is whole in this backup, as the pages name
    // them. Of a backup that is not complete one may be older than the rest:
    // what an update could not read keeps the copy it had.
    std::vector<std::string> librariesHeld() const;
    void markWholeLibrary() { status = BackupStatus::PartialSkipped; }  // after its generation is recorded
};

// Whether a backup's names are as the stick stores them (#489), for the
// restore and for the update of it: the archive ends with NamesAsStoredMark
// (`endComment`), or its last run was on Linux or Windows and was complete
// or the archive's only run. Those name a FAT32 or exFAT stick "ABCD-1234"
// and "ABCD1234", a Mac by a long UUID and any of them, without a serial, by
// "<label>-<size>"; a complete run saw every name as the stick stores it,
// and an only run had no Mac's rows to carry forward. A backup a Mac made
// before #489 holds every accented name decomposed, whatever the stick had.
bool namesAreAsStored(std::string_view endComment, const BackupManifest &manifest);

std::string escapeManifestField(std::string_view raw);
std::optional<std::string> unescapeManifestField(std::string_view escaped);

}  // namespace seabass::infrastructure::stick_backup
