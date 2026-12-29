// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/track_import/verified_file_copy.hpp"
#include "infrastructure/undo_fingerprint.hpp"

#include <algorithm>
#include <cstdint>
#include <exception>
#include <initializer_list>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <system_error>
#include <vector>

#include "application/path_key.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/fs_remove.hpp"
#include "infrastructure/no_replace_rename.hpp"
#include "infrastructure/paths/file_times.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/long_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/stick_backup/posix_archive_file.hpp"
#include "infrastructure/stick_file_writer.hpp"

namespace seabass::infrastructure::track_import
{

namespace
{

namespace fs = std::filesystem;
using stick_backup::PosixArchiveFile;

// The SHA-256 of a whole file, read in pieces. nullopt on a cancel.
std::optional<hashing::Sha256Digest> hashOf(const PosixArchiveFile &file, std::vector<std::byte> &buffer,
                                            const application::CancellationToken &cancel)
{
    hashing::Sha256 hasher;
    for (std::uint64_t offset = 0; offset < file.size();) {
        if (cancel.cancelled()) {
            return std::nullopt;
        }
        const std::size_t piece = static_cast<std::size_t>(std::min<std::uint64_t>(buffer.size(), file.size() - offset));
        file.readAt(offset, std::span<std::byte>(buffer.data(), piece));
        hasher.update(std::span<const std::byte>(buffer.data(), piece));
        offset += piece;
    }
    return hasher.finish();
}

// The buffer a file of `bytes` is read through: no larger than the file, as
// a megabyte made for every small one is most of the work in a build
// without optimisation. Never empty, whatever the file grows to meanwhile.
std::vector<std::byte> bufferFor(std::uint64_t bytes, std::size_t atMost = std::size_t{1} << 20)
{
    constexpr std::size_t AtLeast = 4096;
    return std::vector<std::byte>(
        static_cast<std::size_t>(std::clamp<std::uint64_t>(bytes, AtLeast, std::max(atMost, AtLeast))));
}

// Whether something is under `path`, a dangling link included. nullopt
// when the filesystem would not say (no permission, a stick being
// pulled): "could not ask" is not "nothing there".
std::optional<bool> somethingAt(const fs::path &path)
{
    std::error_code ec;
    const fs::file_status status = fs::symlink_status(longPathSafe(path), ec);
    if (status.type() == fs::file_type::not_found) {
        return false;
    }
    if (ec || status.type() == fs::file_type::none) {
        return std::nullopt;
    }
    return true;
}

// The folders create_directories() would have to make for `folder`,
// deepest first: what a copy that then fails takes away again.
std::vector<fs::path> missingFolders(const fs::path &folder)
{
    std::vector<fs::path> missing;
    std::error_code ec;
    for (fs::path at = folder; !at.empty() && at != at.root_path(); at = at.parent_path()) {
        // Not exists(), which follows a link: a link that points nowhere
        // is something this call did not make and must not take away.
        const fs::file_status status = fs::symlink_status(longPathSafe(at), ec);
        if (status.type() != fs::file_type::not_found) {
            break;
        }
        missing.push_back(at);
    }
    return missing;
}

// `text` with each of `paths` in it cut to the file's name.
std::string namesOnly(std::string text, std::initializer_list<fs::path> paths)
{
    for (const fs::path &path : paths) {
        const std::string spelled = pathToUtf8(path);
        const std::string name = pathToUtf8(path.filename());
        if (spelled.empty() || spelled == name) {
            continue;
        }
        for (size_t at = text.find(spelled); at != std::string::npos; at = text.find(spelled, at + name.size())) {
            text.replace(at, spelled.size(), name);
        }
    }
    return text;
}

FileCopyResult copy(const fs::path &source, const fs::path &destination, const FileCopyOptions &options)
{
    FileCopyResult result;
    const std::string name = pathToUtf8(destination.filename());
    // The source by its name only, as every text here says a file: the
    // errors go into the stick's log, and the computer's folders do not.
    const std::string sourceName = pathToUtf8(source.filename());
    std::error_code ec;

    if (!fs::is_regular_file(longPathSafe(source), ec)) {
        result.error = sourceName + " is not a file that can be read";
        return result;
    }
    fs::path temp = destination;
    temp += ImportTempSuffix;

    const auto refusedPlace = [&](const fs::path &place) {
        const std::optional<bool> there = somethingAt(place);
        if (!there) {
            result.error = "could not look at the place for " + name + " on the stick; not copied";
        } else if (*there && place == destination) {
            result.error = name + " is on the stick already; not replaced";
        }
        return !there || (*there && place == destination);
    };
    if (refusedPlace(destination)) {
        return result;
    }
    // A source offered under the temporary name would be emptied by the
    // copy of itself.
    if (fs::equivalent(longPathSafe(source), longPathSafe(temp), ec)) {
        result.error = sourceName + " is the leftover of an interrupted import; not copied";
        return result;
    }
    ec.clear();

    const std::vector<fs::path> made = missingFolders(destination.parent_path());
    // Takes away what this call put there: the temporary file, and the
    // folders it made, while they are empty.
    const auto discard = [&]() {
        std::error_code ignored;
        fs::remove(longPathSafe(temp), ignored);
        for (const fs::path &folder : made) {
            fs::remove(longPathSafe(folder), ignored);  // refuses a folder with something in it
        }
    };
    const auto fail = [&](std::string why) {
        discard();
        result = {};
        result.error = std::move(why);
        return result;
    };

    try {
        paths::makeFolderOnStick(destination.parent_path(), {}, ec);
        if (ec) {
            return fail("could not create the folder for " + name + ": " + ec.message());
        }
        // A leftover goes rather than being opened: it may be a link.
        fs::remove(longPathSafe(temp), ec);
        ec.clear();

        // The source's time before the first byte is read, to know
        // afterwards that nothing wrote to it meanwhile.
        const fs::file_time_type modified = seabass::infrastructure::lastWriteTime(longPathSafe(source), ec);
        if (ec) {
            return fail("could not read the modification time of " + sourceName);
        }

        const PosixArchiveFile in(longPathSafe(source), PosixArchiveFile::OpenMode::ReadOnly);
        const std::uint64_t size = in.size();
        std::vector<std::byte> buffer = bufferFor(size, options.chunkSize);
        hashing::Sha256 hasher;
        bool cancelled = false;
        {
            // The temporary file starts empty whatever the remove above
            // did. A large file is sent on to the stick as it is copied,
            // and closed later, as a restore's are (#525).
            StickFileWriter out(longPathSafe(temp), pathToUtf8(destination));
            for (std::uint64_t offset = 0; offset < size;) {
                if (options.cancel.cancelled()) {
                    cancelled = true;
                    break;
                }
                const std::size_t piece = static_cast<std::size_t>(std::min<std::uint64_t>(buffer.size(), size - offset));
                in.readAt(offset, std::span<std::byte>(buffer.data(), piece));
                out.append(std::span<const std::byte>(buffer.data(), piece));
                hasher.update(std::span<const std::byte>(buffer.data(), piece));
                offset += piece;
                if (options.progress) {
                    options.progress(offset);
                }
            }
            if (!cancelled) {
                if (options.flushEach) {
                    out.barrier();
                }
                // Flushed, or to be flushed with the others by the caller
                // (flushEach). The read-back below opens its own descriptor.
                out.finish();
            }
        }
        if (cancelled) {
            discard();
            result.cancelled = true;
            return result;
        }
        const hashing::Sha256Digest read = hasher.finish();
        // Before the source is looked at again below, which then vouches
        // for these two MB too.
        // Asked by the song's own name: a copy made ahead goes to a waiting
        // name, and gets the song's (with the same extension) only later.
        std::string ends;
        if (undoComparesByEnds(source, size) || undoComparesByEnds(destination, size)) {
            ends = undoEndsHashOfFile(longPathSafe(source), size, false).value_or(std::string());
        }

        // The source as it is now: one that grew, shrank or was written
        // to while it was read (a tagger rewrites a tag in place, at the
        // same size) is not one file's bytes.
        const std::uintmax_t sizeNow = fs::file_size(longPathSafe(source), ec);
        const bool sizeKept = !ec && sizeNow == size;
        const fs::file_time_type modifiedNow = seabass::infrastructure::lastWriteTime(longPathSafe(source), ec);
        if (!sizeKept || ec || modifiedNow != modified) {
            return fail(sourceName + " changed while it was copied; not imported");
        }

        // What landed, read back through a handle of its own.
        {
            const PosixArchiveFile landed(longPathSafe(temp), PosixArchiveFile::OpenMode::ReadOnly);
            if (landed.size() != size) {
                return fail(name + " did not arrive on the stick as it was read; not imported");
            }
            const auto found = hashOf(landed, buffer, options.cancel);
            if (!found) {
                cancelled = true;
            } else if (*found != read) {
                return fail(name + " did not arrive on the stick as it was read; not imported");
            }
        }
        if (cancelled) {
            discard();
            result.cancelled = true;
            return result;
        }

        // As finely as it was read (#218): MinGW's own setter keeps whole seconds.
        seabass::infrastructure::setLastWriteTime(longPathSafe(temp), modified, ec);
        ec.clear();
        // Asked again: the copy of a large file takes minutes.
        if (refusedPlace(destination)) {
            return fail(result.error);
        }
        // Nothing at the temporary name is no other program's doing (#524).
        const auto copyGone = [&] {
            return fail("could not place " + name + ": its new copy was gone from the stick before it got its name. "
                        + "Check that the stick is plugged in, then import it again.");
        };
        if (!isStillAsWritten(longPathSafe(temp), size, ec)) {
            if (ec == std::errc::no_such_file_or_directory) {
                return copyGone();
            }
            // fail() takes away what is there now, a file or an empty folder:
            // the name is an import's own, and a file left there would go at
            // the next import. A folder with something in it stays.
            return fail("could not place " + name + ": "
                        + (ec ? ec.message() : std::string("another program changed its temporary file")));
        }
        if (options.beforePlacing) {
            options.beforePlacing(size, read);
        }
        // Never over a file that came there since: the write lock keeps
        // other Seabasses away, not a file manager or a sync program (#583).
        const NoReplaceRename placed = renameNoReplace(temp, destination);
        if (placed.status == NoReplaceRename::Status::TargetExists) {
            return fail(name + " is on the stick already; not replaced");
        }
        if (placed.status != NoReplaceRename::Status::Renamed) {
            if (fs::symlink_status(longPathSafe(temp), ec).type() == fs::file_type::not_found) {
                return copyGone();
            }
            return fail("could not place " + name + ": " + placed.error);
        }
        if (placed.oldNameRemains) {
            std::error_code ignored;
            fs::remove(longPathSafe(temp), ignored);  // else the next import's sweep takes it
        }
        // The file is in place from here, whatever the flush of its
        // folder's entry does.
        result.copied = true;
        result.bytes = size;
        result.sha256 = read;
        result.endsSha256 = ends;
        result.sourceModified = modified;
        try {
            fsyncDirectoryContaining(pathToUtf8(destination));
        } catch (...) {
        }
        return result;
    } catch (const std::exception &e) {
        discard();
        result = {};
        result.error = "copy failed";  // short enough to need no memory
        // The reader's own text names the files in full: they are said
        // by name.
        result.error = "could not copy " + name + ": " + namesOnly(e.what(), {longPathSafe(source), longPathSafe(temp), longPathSafe(destination),
                                                                         source, temp, destination});
        return result;
    } catch (...) {
        // Not a std::exception: a progress callback's own.
        discard();
        result = {};
        result.error = "copy failed";
        return result;
    }
}

bool endsWith(const std::string &name, const std::string &suffix)
{
    return name.size() > suffix.size() && name.compare(name.size() - suffix.size(), suffix.size(), suffix) == 0;
}

bool endsWithTempSuffix(const std::string &name)
{
    return endsWith(name, ImportTempSuffix);
}

// The waiting files live CopyAheads hold, by their path key.
struct HeldWaitingFiles {
    std::mutex lock;
    std::set<std::string> keys;
};

HeldWaitingFiles &heldWaitingFiles()
{
    static HeldWaitingFiles held;
    return held;
}

std::string waitingKey(const fs::path &waiting)
{
    return application::normalizedPathKey(pathToUtf8(waiting.lexically_normal()));
}

// A folder of its own, told both ways: symlink_status() and the
// junction-aware folderKind() (MinGW's library sees no links on Windows).
bool realFolder(const fs::path &path)
{
    std::error_code ec;
    if (!fs::is_directory(fs::symlink_status(longPathSafe(path), ec)) || ec) {
        return false;
    }
    return isRealFolder(path, ec) && !ec;
}

// `folder` itself when it is `stickRoot` or inside it and the root and
// every folder from it down to `folder` is a real folder, never a link,
// so nothing outside the stick is reached; otherwise nothing.
std::optional<fs::path> realChainTo(const fs::path &stickRoot, const fs::path &folder)
{
    const fs::path root = stickRoot.lexically_normal();
    const fs::path relative = folder.lexically_normal().lexically_relative(root);
    if (relative.empty() || relative.is_absolute() || *relative.begin() == "..") {
        return std::nullopt;
    }
    fs::path at = root;
    if (!realFolder(at)) {
        return std::nullopt;
    }
    for (const fs::path &segment : relative) {
        if (segment.empty() || segment == ".") {
            continue;
        }
        if (segment == "..") {
            return std::nullopt;
        }
        at /= segment;
        if (!realFolder(at)) {
            return std::nullopt;
        }
    }
    return at;
}

// A regular file of its own: not a link (told both ways), not a folder.
bool realFile(const fs::path &path, std::uint64_t *bytes)
{
    std::error_code ec;
    const fs::file_status status = fs::symlink_status(longPathSafe(path), ec);
    if (ec || !fs::is_regular_file(status) || isLink(path, ec) || ec) {
        return false;
    }
    if (bytes) {
        const std::uintmax_t size = fs::file_size(longPathSafe(path), ec);
        if (ec) {
            return false;
        }
        *bytes = static_cast<std::uint64_t>(size);
    }
    return true;
}

bool leftoverName(const std::string &name)
{
    return endsWithTempSuffix(name) || endsWith(name, ImportVerifiedSuffix);
}

// Whether a live CopyAhead holds this leftover: a waiting file by its own
// name, and the temporary file it is copying into
// ("<waiting>.seabass-import-tmp") by the waiting name it will get.
bool leftoverHeld(const fs::path &file)
{
    if (importWaitingFileHeld(file)) {
        return true;
    }
    const std::string name = pathToUtf8(file.filename());
    if (!endsWithTempSuffix(name)) {
        return false;
    }
    const std::string waiting = name.substr(0, name.size() - std::char_traits<char>::length(ImportTempSuffix));
    return endsWith(waiting, ImportVerifiedSuffix) && importWaitingFileHeld(file.parent_path() / pathFromUtf8(waiting));
}

std::vector<fs::path> sweep(const fs::path &stickRoot, const fs::path &folder)
{
    std::vector<fs::path> removed;
    const std::optional<fs::path> chain = realChainTo(stickRoot, folder);
    if (!chain || *chain == stickRoot.lexically_normal()) {
        return removed;
    }
    const fs::path at = *chain;
    std::error_code ec;
    std::vector<fs::path> leftovers;
    {
        DirectoryReader reader(at, ec);
        if (ec) {
            return removed;
        }
        fs::path child;
        while (reader.next(child, ec)) {
            std::error_code statEc;
            const fs::file_status status = fs::symlink_status(longPathSafe(child), statEc);
            if (statEc || !fs::is_regular_file(status)) {
                continue;
            }
            const std::string name = pathToUtf8(child.filename());
            if (leftoverName(name) && !leftoverHeld(child)) {
                leftovers.push_back(child);
            }
        }
    }
    for (const fs::path &leftover : leftovers) {
        std::string failure;
        if (removeEntry(leftover, failure)) {
            removed.push_back(leftover);
        }
    }
    return removed;
}

}  // namespace

bool holdImportWaitingFile(const fs::path &waiting)
{
    try {
        const std::string key = waitingKey(waiting);
        HeldWaitingFiles &held = heldWaitingFiles();
        std::lock_guard<std::mutex> guard(held.lock);
        return held.keys.insert(key).second;
    } catch (...) {
        return false;
    }
}

void releaseImportWaitingFile(const fs::path &waiting)
{
    try {
        const std::string key = waitingKey(waiting);
        HeldWaitingFiles &held = heldWaitingFiles();
        std::lock_guard<std::mutex> guard(held.lock);
        held.keys.erase(key);
    } catch (...) {
    }
}

bool importWaitingFileHeld(const fs::path &waiting)
{
    try {
        const std::string key = waitingKey(waiting);
        HeldWaitingFiles &held = heldWaitingFiles();
        std::lock_guard<std::mutex> guard(held.lock);
        return held.keys.count(key) != 0;
    } catch (...) {
        // Not known: held, so the sweep keeps it.
        return true;
    }
}

std::vector<fs::path> sweepImportLeftovers(const fs::path &stickRoot, const fs::path &folder)
{
    try {
        return sweep(stickRoot, folder);
    } catch (...) {
        return {};
    }
}

std::string fileMatches(const fs::path &path, std::uint64_t bytes, const hashing::Sha256Digest &sha256)
{
    std::string name = "the file";
    try {
        name = pathToUtf8(path.filename());
        std::error_code ec;
        const fs::file_status status = fs::symlink_status(longPathSafe(path), ec);
        if (ec || !fs::is_regular_file(status)) {
            return name + " is not on the stick as a file";
        }
        const PosixArchiveFile file(longPathSafe(path), PosixArchiveFile::OpenMode::ReadOnly);
        if (file.size() != bytes) {
            return name + " on the stick is not the size it was copied at";
        }
        std::vector<std::byte> buffer = bufferFor(bytes);
        const auto found = hashOf(file, buffer, application::CancellationToken{});
        if (!found || *found != sha256) {
            return name + " on the stick does not hold the bytes it was copied with";
        }
        return {};
    } catch (...) {
        return "could not read " + name + " on the stick";
    }
}

FileCopyResult takeWaitingFile(const fs::path &source, const fs::path &waiting, const application::CancellationToken &cancel)
{
    FileCopyResult result;
    try {
        std::error_code ec;
        if (!fs::is_regular_file(fs::symlink_status(longPathSafe(waiting), ec)) || ec
            || !endsWith(pathToUtf8(waiting.filename()), ImportVerifiedSuffix)) {
            return result;
        }
        if (!fs::is_regular_file(longPathSafe(source), ec) || ec) {
            return result;
        }
        const fs::file_time_type modified = seabass::infrastructure::lastWriteTime(longPathSafe(source), ec);
        if (ec) {
            return result;
        }
        std::vector<std::byte> buffer;
        std::optional<hashing::Sha256Digest> read;
        std::uint64_t size = 0;
        {
            const PosixArchiveFile in(longPathSafe(source), PosixArchiveFile::OpenMode::ReadOnly);
            size = in.size();
            {
                const PosixArchiveFile left(longPathSafe(waiting), PosixArchiveFile::OpenMode::ReadOnly);
                if (left.size() != size) {
                    return result;
                }
            }
            buffer = bufferFor(size);
            read = hashOf(in, buffer, cancel);
        }
        if (!read) {
            result.cancelled = true;
            return result;
        }
        // Before the source is looked at again below (see copy()). By the
        // song's name, not the waiting one (.seabass-import-ok).
        if (undoComparesByEnds(source, size)) {
            result.endsSha256 = undoEndsHashOfFile(longPathSafe(source), size, false).value_or(std::string());
        }
        const std::uintmax_t sizeNow = fs::file_size(longPathSafe(source), ec);
        if (ec || sizeNow != size) {
            return result;
        }
        const fs::file_time_type modifiedNow = seabass::infrastructure::lastWriteTime(longPathSafe(source), ec);
        if (ec || modifiedNow != modified) {
            return result;
        }
        {
            const PosixArchiveFile left(longPathSafe(waiting), PosixArchiveFile::OpenMode::ReadOnly);
            if (left.size() != size) {
                return result;
            }
            const auto found = hashOf(left, buffer, cancel);
            if (!found) {
                result.cancelled = true;
                return result;
            }
            if (*found != *read) {
                return result;
            }
        }
        result.copied = true;
        result.bytes = size;
        result.sha256 = *read;
        result.sourceModified = modified;
        return result;
    } catch (...) {
        return FileCopyResult{};
    }
}

FileCopyResult copyFileVerified(const fs::path &source, const fs::path &destination, const FileCopyOptions &options)
{
    try {
        return copy(source, destination, options);
    } catch (...) {
        // A path that cannot be spelled, or no memory for the message.
        FileCopyResult result;
        result.error = "copy failed";  // fits a string's own buffer: cannot throw
        return result;
    }
}

std::vector<ImportLeftover> findImportLeftovers(const fs::path &stickRoot, const application::CancellationToken &cancel)
{
    std::vector<ImportLeftover> found;
    const fs::path contents = stickRoot.lexically_normal() / ImportContentsFolder;
    if (!realChainTo(stickRoot, contents)) {
        return found;
    }
    std::vector<fs::path> folders{contents};
    while (!folders.empty()) {
        cancel.throwIfCancelled();
        const fs::path folder = folders.back();
        folders.pop_back();
        std::error_code ec;
        DirectoryReader reader(folder, ec);
        if (ec) {
            continue;
        }
        fs::path child;
        while (reader.next(child, ec)) {
            cancel.throwIfCancelled();
            std::error_code kindEc;
            const FolderKind kind = folderKind(child, kindEc);
            if (kindEc || kind == FolderKind::Link) {
                continue;
            }
            if (kind == FolderKind::RealFolder) {
                if (realFolder(child)) {
                    folders.push_back(child);
                }
                continue;
            }
            const std::string name = pathToUtf8(child.filename());
            if (!leftoverName(name)) {
                continue;
            }
            std::uint64_t bytes = 0;
            if (!realFile(child, &bytes) || leftoverHeld(child)) {
                continue;
            }
            found.push_back({child, endsWith(name, ImportVerifiedSuffix), bytes});
        }
    }
    return found;
}

std::string importLeftoverRefusal(const fs::path &stickRoot, const fs::path &path)
{
    try {
        const fs::path contents = stickRoot.lexically_normal() / ImportContentsFolder;
        const fs::path file = path.lexically_normal();
        const fs::path relative = file.lexically_relative(contents);
        if (relative.empty() || relative.is_absolute() || *relative.begin() == ".." || *relative.begin() == ".") {
            return "This file is not in the stick's Contents folder, where Seabass copies tracks, so Seabass leaves it "
                   "alone.";
        }
        if (!leftoverName(pathToUtf8(file.filename()))) {
            return "This file's name is not one Seabass gives to a copy in progress, so Seabass leaves it alone.";
        }
        if (!realChainTo(stickRoot, file.parent_path())) {
            return "A folder on the way to this file is a link or is gone, so Seabass leaves the file alone.";
        }
        std::error_code ec;
        if (!fs::exists(fs::symlink_status(longPathSafe(file), ec)) && !isLink(file, ec)) {
            return "This file is no longer there.";
        }
        if (!realFile(file, nullptr)) {
            return "This is a link or a folder, not a file Seabass copied, so Seabass leaves it alone.";
        }
        if (leftoverHeld(file)) {
            return "An import is copying into this file right now. Seabass leaves it until that import is done.";
        }
        return {};
    } catch (...) {
        return "Seabass could not check this file, so it leaves it alone. Run the check again to see it anew.";
    }
}

}  // namespace seabass::infrastructure::track_import
