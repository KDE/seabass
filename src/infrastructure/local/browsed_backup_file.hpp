// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>

#include "application/ports/cancellation_token.hpp"

namespace seabass::infrastructure::local
{

// What a path under an extracted stick-backup cache names inside the
// backup's archive: opening a backup pulls out only its catalogs, so
// artwork and audio files stay in the archive and are read from there on
// demand (#226).
struct BrowsedBackupEntry
{
    std::filesystem::path archivePath;
    std::string entryName;              // forward slashes, from the backup's root ("Contents/x.mp3")
    std::uint64_t size = 0;             // uncompressed
    std::int64_t mtimeUnix = 0;         // the entry's own timestamp
    std::int64_t archiveMtimeUnix = 0;  // the archive file's, for cache keys
};

// A browsed-backup cache root, resolved once and then asked about many
// paths (a queue's rows, a library's covers): the walk up to the marker is
// done one time, not once per path.
class BrowsedBackupRoot
{
public:
    // The browsed-backup cache root at or above `path` (the marker
    // directory), when there is one.
    static std::optional<BrowsedBackupRoot> atOrAbove(const std::filesystem::path &path);

    // The archive entry `path` names, when `path` lies under the root and
    // the archive holds it. Nullopt for a path outside the root or an
    // entry the backup does not have -- a damaged or missing entry reads
    // as "not available", never as a hang.
    std::optional<BrowsedBackupEntry> entryFor(const std::filesystem::path &path) const;

    const std::filesystem::path &root() const { return m_root; }
    const std::filesystem::path &archive() const { return m_archive; }

private:
    BrowsedBackupRoot(std::filesystem::path root, std::filesystem::path archive)
        : m_root(std::move(root)), m_archive(std::move(archive))
    {
    }

    std::filesystem::path m_root;
    std::filesystem::path m_archive;
};

// The archive entry `path` names, when `path` lies under the extracted
// catalog of a browsed stick backup (found by walking up to the marker
// directory, so any depth works) and the archive holds it. Nullopt for a
// path on a real stick, outside every cache, or an entry the backup does
// not have -- a damaged or missing entry reads as "not available", never
// as a hang.
std::optional<BrowsedBackupEntry> browsedBackupEntryFor(const std::filesystem::path &path);

// The entry's bytes, straight out of the archive. Nothing is ever written
// into the archive.
std::optional<std::string> readBrowsedBackupFile(const BrowsedBackupEntry &entry);

// The bytes of the entry from `offset` on, at most `maxBytes` of them;
// empty at or past its end. A stored entry, as every audio file in a full
// stick backup is, is read at that offset and nowhere else; a deflated one
// is inflated up to it.
std::optional<std::string> readBrowsedBackupFileRange(const BrowsedBackupEntry &entry, std::uint64_t offset,
                                                      std::size_t maxBytes);

// What a running extract owns, shared between its worker and whoever
// cancels it. The worker registers the partial name (and the final one
// after the rename) in `files` and leaves them registered; the canceller
// sets `cancelled` and removes whatever is still registered, so no
// extract outlives the cancel -- not even one that finished in the
// window before its swallowed result. The consumer of a successful
// result takes the file over instead (and erases it from `files`).
struct BrowsedBackupExtractFlight
{
    std::mutex mutex;
    bool cancelled = false;
    std::set<std::filesystem::path> files;
};

// What extractBrowsedBackupFile() made: the extract's file, and whether
// the entry's data is damaged -- a wrong CRC, a wrong length or a broken
// compressed stream -- while still unpacking, to its full length or as
// far as it went with at least some bytes. Such an extract is played with
// a warning, not refused (#226): a damaged entry is not a missing one. An
// archive that cannot be read at all is not damage and refuses the track.
struct BrowsedBackupExtract
{
    std::filesystem::path file;
    bool damaged = false;
};

// The message a track whose audio cannot be read out of the backup at all
// is refused with (a missing entry, an archive that will not open or read,
// nothing that unpacked): shared with PlaybackController, so a damaged
// extract the player finds nothing playable in is refused with the same
// words.
std::string browsedBackupAudioUnreadableMessage();

// The entry extracted to a fresh file in the app's extracts folder
// (paths::localExtractsDir(), on disk where the system temp directory is
// RAM on Linux): streamed in chunks to a partial name, never past the
// length the entry claims, checked against the archive's CRC and renamed.
// The caller owns the file and removes it when done with it -- a damaged
// one like any other, and it is never written anywhere else. Throws
// OperationCancelled when `cancel` fires, and otherwise std::runtime_error
// with a text for the user (no free space, an entry with nothing readable
// at all, an archive that cannot be read); nothing is left behind then.
// `flight` carries the paths to the canceller for the window after the
// last look at the token.
BrowsedBackupExtract extractBrowsedBackupFile(
    const BrowsedBackupEntry &entry,
    const application::CancellationToken &cancel = application::CancellationToken::none(),
    const std::shared_ptr<BrowsedBackupExtractFlight> &flight = nullptr);

// An extract is named "seabass-extract-<pid>-<start id>-<serial>" and the
// entry's extension (".part" after it while it is being written). Not the
// entry's whole name: a long one would pass the file name limit.
inline constexpr const char *ExtractFilePrefix = "seabass-extract-";

// Test hook, never called by the app: while held, every extract's worker
// parks after its first written chunk (flushed, so the partial is on
// disk) and waits, so a test can land its cancel deterministically inside
// a running extract instead of racing a poll against the worker finishing
// first (browsed_backup_browse_test cases 10-12, #226). Release with
// hold=false.
void holdExtractsMidStreamForTesting(bool hold);

// Removes the extracts of processes that are gone: what a crash left.
// Called once at startup.
void removeStaleBrowsedBackupExtracts() noexcept;

}  // namespace seabass::infrastructure::local
