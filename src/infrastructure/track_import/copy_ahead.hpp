// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "infrastructure/hashing/sha256.hpp"
#include "infrastructure/track_import/verified_file_copy.hpp"

namespace seabass::infrastructure::track_import
{

// A file copied ahead waits under ImportVerifiedSuffix
// (verified_file_copy.hpp), and is copied there through that name with
// ImportTempSuffix after it: 37 characters more than its own name. The
// import plan keeps a name to 120 UTF-16 units (stickSafeFileName), so
// the two fit in the 255 a stick allows; a longer name, of a plan made
// otherwise, is not copied ahead (roomForWaitingName) and the save
// copies it as it copies any. While a
// CopyAhead lives it holds its waiting files (holdImportWaitingFile()):
// the import's leftover sweep (sweepImportLeftovers) leaves them, and
// takes any other, left by an import that was interrupted.

// `destination` with ImportVerifiedSuffix after its name.
std::filesystem::path waitingNameFor(const std::filesystem::path &destination);

// Whether `path` lies inside `root` (not `root` itself), by their
// spelling, the case of their letters folded when `foldCase`: the copy
// folds it on Windows, whose filesystems take "E:/Contents" and
// "e:/contents" for one folder, and nowhere else.
bool pathInside(const std::filesystem::path &root, const std::filesystem::path &path, bool foldCase);

// The longest name, in UTF-16 units, FAT32 and exFAT take.
inline constexpr std::size_t MaxStickNameUnits = 255;

// Whether the name of `destination` leaves room for its waiting name and
// that one's temporary name within MaxStickNameUnits.
bool roomForWaitingName(const std::filesystem::path &destination);

// One file to copy ahead: from the computer to its planned place on the
// stick (the import plan's Contents/<artist>/<album>/<file>).
struct CopyAheadFile {
    std::filesystem::path source;
    // Absolute, inside the stick's root.
    std::filesystem::path destination;
};

// A file on the stick, copied and verified against its source, under its
// waiting name. What the save then takes instead of copying the file
// again (ImportTrackChange::setCopiedAhead): it renames `waiting` to
// `destination` once the file is still these bytes, never by its name
// alone.
struct CopiedAhead {
    std::filesystem::path destination;
    std::filesystem::path waiting;
    std::uint64_t bytes = 0;
    hashing::Sha256Digest sha256{};
    // FileCopyResult::endsSha256.
    std::string endsSha256;
    // The source's modification time when it was copied: what its
    // analysis is compared with, whatever time the stick gave the copy.
    std::filesystem::file_time_type sourceModified{};
    // Set by CopyAhead::flush(): the file is on the device, not only in
    // the system's cache. The save refuses a file that is not.
    bool flushed = false;
};

// Copies the audio files of an import onto the stick while their
// analysis runs, one after the other on one worker thread of its own.
// Each goes to its waiting name through copyFileVerified (a temporary
// name, read back and compared with the source, then renamed), without a
// flush of its own: flush() flushes the stick once after the last.
//
// Never writes a database, and never a file under a destination's own
// name: the save does that, in one normal save with its backup, so the
// rows and the files of a track land together. What the endings do:
//   - Keep: wait(), flush(), then the save, with copied() handed to each
//     track's change; the save renames each file it takes away from its
//     waiting name;
//   - Cancel, or a save that failed: removeCopied();
//   - the stick pulled: the waiting files stay, without rows, until an
//     import into their folder sweeps them, or a copy ahead to the same
//     place takes them (Resume): as they are when they hold the source's
//     bytes, read whole (takeWaitingFile()), replaced otherwise.
// Whatever the ending, the destructor tries to remove every file still
// under its waiting name (removeCopied()). That fails only when the stick
// is gone, the case above; on a stick that is still there nothing the save
// did not take stays behind. So the CopyAhead lives until the save has
// ended, never shorter.
//
// The caller holds the stick's write lock for the whole of it, from
// start() to the end of the save or removeCopied(): one writer at a time.
class CopyAhead
{
public:
    // The bytes free on the filesystem of `path`; nullopt when it cannot
    // be asked.
    using SpaceQuery = std::function<std::optional<std::uint64_t>(const std::filesystem::path &path)>;

    struct Options {
        // Unset: storageprobe::diskSpace.
        SpaceQuery availableSpace;
        // Kept free on the stick beyond the files: what the save needs
        // for the libraries and its backup.
        std::uint64_t reserveBytes = std::uint64_t{64} << 20;
        // Each file is counted at its size rounded up to this, the
        // largest cluster a FAT32 or exFAT stick usually has.
        std::uint64_t clusterBytes = std::uint64_t{128} << 10;
        std::size_t chunkSize = std::size_t{1} << 20;
        // Called on the worker thread when the file at `index` is on the
        // stick, verified, under its waiting name.
        std::function<void(std::size_t index)> onStick;
        // Called on the worker thread with the bytes of the file at
        // `index` written so far.
        std::function<void(std::size_t index, std::uint64_t written)> progress;
    };

    CopyAhead(std::filesystem::path stickRoot, std::vector<CopyAheadFile> files, Options options);
    // Cancels, waits for the worker, and removes what the save did not
    // take, as removeCopied() does.
    ~CopyAhead();
    CopyAhead(const CopyAhead &) = delete;
    CopyAhead &operator=(const CopyAhead &) = delete;

    // Why the files cannot be copied at all, in words for the person:
    // what, why, and what to do. Empty when they can. Asks the stick for
    // its free room now.
    std::string refusal() const;

    // Starts the worker after refusal() found nothing; otherwise returns
    // that and starts nothing. Once only.
    std::string start();

    void cancel();
    // Returns when the worker has stopped: every file done, a cancel, or
    // the stick full.
    void wait();

    // The file at `index`, once it is on the stick under its waiting
    // name; nullopt before, or when it was not copied.
    std::optional<CopiedAhead> copied(std::size_t index) const;
    // Why the file at `index` was not copied; empty when it was, or was
    // not tried.
    std::string error(std::size_t index) const;
    // How many files are on the stick so far.
    std::size_t onStickCount() const;
    // Why the worker stopped before the last file other than by a cancel
    // (the stick ran out of room, or did not say how much it has), in
    // words for the person; empty otherwise.
    std::string stopped() const;
    // Whether the worker stopped for a cancel.
    bool cancelled() const;
    // Whether cancel() was called, whether or not the worker saw it.
    bool cancelRequested() const;

    // After wait(): flushes the stick once, for every file copied, and
    // marks them flushed. Empty when it did; otherwise why not, and none
    // is marked.
    std::string flush();

    // After wait(): takes away what this copy put on the stick and the
    // save has not taken: every file still under its waiting name, the
    // temporary file of one it started to copy, and the folders made for
    // them that are empty now. A file under a destination's own name is never touched.
    // Returns the files removed.
    std::vector<std::filesystem::path> removeCopied();

private:
    struct State;
    std::unique_ptr<State> m_state;
};

}  // namespace seabass::infrastructure::track_import
