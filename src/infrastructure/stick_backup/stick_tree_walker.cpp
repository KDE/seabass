// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/stick_backup/stick_tree_walker.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <memory>
#include <system_error>
#include <vector>

#include "infrastructure/engine/engine_library_layout.hpp"
#include "infrastructure/file_clock.hpp"
#include "infrastructure/local/browsed_backup_root.hpp"
#include "infrastructure/long_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/stick_backup/restored_databases.hpp"

namespace seabass::infrastructure::stick_backup
{

namespace fs = std::filesystem;

namespace
{

// macOS lets nobody list .DocumentRevisions-V100 (d--x--x--x, root's).
constexpr std::array<std::string_view, 6> ExcludedRootDirectories = {
    "System Volume Information", "$RECYCLE.BIN",    ".Trashes",
    ".Spotlight-V100",           ".fseventsd",      ".DocumentRevisions-V100",
};
constexpr std::string_view WriteLockPath = "Seabass/backups/.write.lock";
// The browse cache's own marker. A backup taken from one must not carry
// it: restored onto a stick it would be a stray file (the marker names
// the directory it was written for, so it would not be honoured -- but
// it need not travel at all).
constexpr std::string_view BrowsedBackupMarker = local::BrowsedBackupMarkerName;

std::string_view firstComponent(std::string_view relativePath)
{
    std::size_t slash = relativePath.find('/');
    return slash == std::string_view::npos ? relativePath : relativePath.substr(0, slash);
}

std::string_view lastComponent(std::string_view relativePath)
{
    std::size_t slash = relativePath.rfind('/');
    return slash == std::string_view::npos ? relativePath : relativePath.substr(slash + 1);
}

// One open directory in the depth-first walk, with the relative path that
// leads to it ("" at the root, otherwise "Contents/Album/").
struct WalkLevel
{
    std::unique_ptr<DirectoryReader> reader;
    std::string prefix;
    fs::path folder;
    bool empty = true;
};

void notRead(TreeWalk &walk, const std::string &place, const std::error_code &ec)
{
    walk.unreadable.push_back(place);
    if (ec != std::errc::permission_denied && ec != std::errc::operation_not_permitted) {
        walk.broken.insert(place);
    }
}

void meetTestError(WalkStep step, const std::string &relativePath, std::error_code &ec)
{
    if (!ec && walkErrorForTesting) {
        ec = walkErrorForTesting(step, relativePath);
    }
}

}  // namespace

std::function<std::error_code(WalkStep, const std::string &)> walkErrorForTesting;

bool TreeWalk::couldNotLookAt(std::string_view relativePath) const
{
    return std::any_of(unreadable.begin(), unreadable.end(), [relativePath](const std::string &place) {
        return relativePath.substr(0, place.size()) == place
            && (place.back() == '/' || relativePath.size() == place.size() || relativePath[place.size()] == '/');
    });
}

bool isRestoreLeftover(std::string_view relativePath)
{
    const std::string_view name = lastComponent(relativePath);
    return engine::endsWith(name, RestoreTempSuffix) || name.find(RestoreAsideSuffix) != std::string_view::npos;
}

bool isExcludedFromBackup(std::string_view relativePath, bool isDirectory)
{
    std::string_view first = firstComponent(relativePath);
    for (std::string_view excluded : ExcludedRootDirectories) {
        if (first == excluded) {
            return true;
        }
    }
    // The record of what the last restore wrote onto this stick is about
    // this stick alone: carried in a backup onto another, it would vouch
    // for a database it never saw.
    if (relativePath == WriteLockPath || relativePath == BrowsedBackupMarker || relativePath == RestoredDatabasesPath) {
        return true;
    }
    if (isDirectory) {
        return false;
    }
    return engine::isSqliteShmFile(lastComponent(relativePath)) || isRestoreLeftover(relativePath);
}

bool isUnreadableOnAHealthyStick(std::string_view place, bool broken)
{
    if (place.ends_with('/')) {
        place.remove_suffix(1);
    }
    if (isExcludedFromBackup(place, true) || isExcludedFromBackup(place, false)) {
        return true;
    }
    if (broken) {
        return false;
    }
    const std::string_view first = firstComponent(place);
    // chkdsk writes FOUND.000 on FAT, found.000 on NTFS.
    std::string found(first.substr(0, 6));
    std::transform(found.begin(), found.end(), found.begin(),
                   [](char c) { return c >= 'a' && c <= 'z' ? static_cast<char>(c - 'a' + 'A') : c; });
    return first == "lost+found" || first == ".TemporaryItems" || found == "FOUND." || first.starts_with(".Trash-");
}

std::int64_t toUnixSeconds(fs::file_time_type time)
{
    using namespace std::chrono;
    auto sys = toSystemClock(time);
    return duration_cast<seconds>(sys.time_since_epoch()).count();
}

fs::file_time_type fromUnixSeconds(std::int64_t secondsSinceEpoch)
{
    using namespace std::chrono;
    system_clock::time_point sys{seconds(secondsSinceEpoch)};
    return toFileClock(sys);
}

std::string archiveNameOf(const fs::path &path)
{
    return seabass::pathToGenericUtf8(path);
}

namespace
{
bool folderReadable(const fs::path &folder, const std::string &relativePath, std::error_code &ec)
{
#if defined(_WIN32)
    const DirectoryReader reader(folder, ec);
#else
    const fs::directory_iterator reader(folder, ec);
#endif
    meetTestError(WalkStep::MayRead, relativePath, ec);
    return !ec;
}
}  // namespace

bool stickRootReadable(const fs::path &root, std::error_code &ec)
{
    return folderReadable(root, {}, ec);
}

TreeWalk walkStickTree(const fs::path &root, application::CancellationToken cancel)
{
    TreeWalk walk;
    std::error_code ec;
    // Lexical, not fs::relative(): the latter canonicalizes, which follows
    // symlinks (a link would be recorded under its target's name) and
    // costs a realpath per entry.
    fs::path rootNormalized = root.lexically_normal();
    if (rootNormalized.filename().empty()) {
        rootNormalized = rootNormalized.parent_path();
    }
    // Depth-first by hand rather than fs::recursive_directory_iterator, so
    // that every directory is opened through longPathSafe(). On Windows
    // the recursive iterator cannot descend into a directory whose path is
    // past MAX_PATH: it reports "No such file or directory" for a
    // directory that plainly exists, and everything below it is then
    // silently missing from the backup while the run still reports
    // Complete, because walk.skipped only becomes a warning and warnings
    // do not change the outcome status. A long-ish artist/album path on a
    // stick mounted at a long-ish mount point reaches that depth easily.
    //
    // Carrying the relative prefix down as we go also keeps the entry
    // names clean: lexically_relative() would otherwise have to reconcile
    // a \\?\ prefix that appears partway down the tree against a root
    // that does not have one.
    std::vector<WalkLevel> stack;
    {
        auto reader = std::make_unique<DirectoryReader>(rootNormalized, ec);
        if (!ec) {
            stickRootReadable(rootNormalized, ec);
        }
        meetTestError(WalkStep::Open, {}, ec);
        if (ec) {
            walk.rootError = ec.message();
            walk.skipped.push_back(seabass::pathToUtf8(root) + ": " + ec.message());
            return walk;
        }
        stack.push_back({std::move(reader), std::string(), rootNormalized});
    }

    std::size_t sinceCancelCheck = 0;
    while (!stack.empty()) {
        fs::path childPath;
        const bool listed = stack.back().reader->next(childPath, ec);
        meetTestError(WalkStep::List, stack.back().prefix, ec);
        if (!listed || ec) {
            if (ec) {
                if (stack.back().prefix.empty()) {
                    walk.rootListedInPart = true;
                } else {
                    notRead(walk, stack.back().prefix, ec);
                }
                walk.skipped.push_back(stack.back().prefix + ": " + ec.message());
                ec.clear();
            } else if (stack.back().empty && !stack.back().prefix.empty()) {
                // Not in `skipped`: a healthy stick has such folders too
                // (lost+found), with nothing of theirs in the backup.
                if (!folderReadable(stack.back().folder, stack.back().prefix, ec)) {
                    notRead(walk, stack.back().prefix, ec);
                    ec.clear();
                }
            }
            stack.pop_back();
            continue;
        }
        stack.back().empty = false;
        const std::string prefix = stack.back().prefix;
        if (++sinceCancelCheck >= 256) {
            sinceCancelCheck = 0;
            if (cancel.cancelled()) {
                walk.cancelled = true;
                break;
            }
        }

        // Prefixed for every query: a child of a directory that was still
        // short enough to reach unprefixed can itself be past MAX_PATH,
        // and there the unprefixed query fails and a perfectly readable
        // file gets recorded as unreadable. Single-file operations
        // (symlink_status, last_write_time, file_size) do honour the
        // prefix -- it is only directory listing that does not, which is
        // what DirectoryReader is for.
        const fs::path full = longPathSafe(childPath);
        const std::string relative = prefix + archiveNameOf(childPath.filename());

        std::error_code statusEc;
        fs::file_status linkStatus = fs::symlink_status(full, statusEc);
        meetTestError(WalkStep::Look, relative, statusEc);
        const auto couldNotLook = [&walk, &relative, &statusEc] {
            // Windows lists a name ending in a dot or a space and then does
            // not find it.
            const bool oddName = relative.ends_with('.') || relative.ends_with(' ');
            if (statusEc != std::errc::no_such_file_or_directory || oddName) {
                notRead(walk, relative, statusEc);
            }
        };
        if (statusEc) {
            couldNotLook();
            walk.skipped.push_back(relative + ": " + statusEc.message());
            continue;
        }
        if (fs::is_symlink(linkStatus)) {
            walk.skipped.push_back(relative + ": symbolic link");
            continue;
        }
        const bool isDirectory = fs::is_directory(linkStatus);
        if (isExcludedFromBackup(relative, isDirectory)) {
            if (!isDirectory && fs::is_regular_file(linkStatus) && isRestoreLeftover(relative)) {
                walk.restoreLeftovers.push_back(relative);
            }
            continue;
        }
        if (!isDirectory && !fs::is_regular_file(linkStatus)) {
            walk.skipped.push_back(relative + ": not a regular file");
            continue;
        }

        TreeEntry treeEntry;
        treeEntry.relativePath = relative;
        treeEntry.isDirectory = isDirectory;
        fs::file_time_type mtime = fs::last_write_time(full, statusEc);
        if (statusEc) {
            couldNotLook();
            walk.skipped.push_back(relative + ": " + statusEc.message());
            continue;
        }
        treeEntry.mtimeUnix = toUnixSeconds(mtime);
        if (!isDirectory) {
            treeEntry.size = fs::file_size(full, statusEc);
            if (statusEc) {
                couldNotLook();
                walk.skipped.push_back(relative + ": " + statusEc.message());
                continue;
            }
            walk.totalFileBytes += treeEntry.size;
        }
        walk.entries.push_back(std::move(treeEntry));

        if (isDirectory) {
            std::error_code openEc;
            auto child = std::make_unique<DirectoryReader>(full, openEc);
            meetTestError(WalkStep::Open, relative, openEc);
            if (openEc) {
                notRead(walk, relative + "/", openEc);
                walk.skipped.push_back(relative + ": " + openEc.message());
                continue;
            }
            stack.push_back({std::move(child), relative + "/", full});
        }
    }
    // A stick pulled during the walk: what was not listed is not gone.
    if (!walk.cancelled && walk.rootError.empty()) {
        if (!stickRootReadable(rootNormalized, ec)) {
            walk.rootError = ec.message();
        }
    }
    std::sort(walk.entries.begin(), walk.entries.end(),
              [](const TreeEntry &a, const TreeEntry &b) { return a.relativePath < b.relativePath; });
    return walk;
}

}  // namespace seabass::infrastructure::stick_backup
