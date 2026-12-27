// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <system_error>

namespace seabass::infrastructure
{

// The decision longPathSafe() makes, as text only: the same on every platform, so a
// test can run it anywhere. A Windows path of this spelling needs the long-path form
// when it is longer than the limit longPathSafe() works to and is not already in it.
inline bool needsLongPathForm(const std::wstring &native)
{
    return native.size() > 240 && native.rfind(L"\\\\?\\", 0) != 0;
}

// The long-path form of an absolute Windows path that has been through
// lexically_normal(): \\?\C:\... for a drive path, and \\?\UNC\server\share\... for a
// share (\\server\share\...), which the plain prefix in front of the share's own two
// backslashes would not reach. Text only, like needsLongPathForm().
inline std::wstring longPathForm(const std::wstring &normal)
{
    if (normal.size() > 2 && normal[0] == L'\\' && normal[1] == L'\\') {
        return L"\\\\?\\UNC\\" + normal.substr(2);
    }
    return L"\\\\?\\" + normal;
}

// On Windows, paths longer than the classic MAX_PATH (260) need the \\?\
// prefix to be reached at all, and long artist/album/title paths get
// there easily. Identity elsewhere.
//
// The prefix has to be applied per call, not once at the top of an
// operation: it does not survive a path being taken apart and rebuilt,
// and a std::filesystem call handed the unprefixed path does not fail
// loudly. fs::remove() past MAX_PATH returns false with its error_code
// set to *success*, which is indistinguishable from "it was already
// gone" -- see RestoreStickBackup::writeEntry for what that cost.
inline std::filesystem::path longPathSafe(const std::filesystem::path &absolute)
{
#if defined(_WIN32)
    const std::wstring native = absolute.native();
    if (needsLongPathForm(native)) {
        return std::filesystem::path(longPathForm(std::filesystem::path(native).lexically_normal().native()));
    }
#endif
    return absolute;
}

// Lists one directory, one entry at a time, in a way that survives the
// \\?\ prefix.
//
// std::filesystem::directory_iterator cannot be used for this on Windows.
// Handed a \\?\ path it does not fail -- it silently enumerates the
// process's current working directory instead, reporting success. Every
// name it then yields is a real file that is not in the directory that
// was asked about, joined onto the path that was asked about, so the
// results look plausible and are entirely wrong. Verified side by side:
// FindFirstFileW on exactly the same \\?\ pattern returns the directory's
// two real files, while directory_iterator returns 155 entries from the
// build tree the test happened to be run from.
//
// That single defect is what made two separate bugs possible: the stick
// walker could not descend past MAX_PATH (so backups silently omitted
// whole subtrees while still reporting Complete), and fs::remove_all
// spins forever on such a tree instead of reporting that it is stuck.
class DirectoryReader
{
public:
    // Opens `directory` (prefixed internally when it needs it). On
    // failure `ec` is set and next() reports the directory as empty.
    DirectoryReader(const std::filesystem::path &directory, std::error_code &ec);
    ~DirectoryReader();
    DirectoryReader(const DirectoryReader &) = delete;
    DirectoryReader &operator=(const DirectoryReader &) = delete;

    // Writes the next child's full path into `child` and returns true, or
    // returns false when the directory is exhausted or unreadable. "." and
    // ".." are never reported.
    bool next(std::filesystem::path &child, std::error_code &ec);

private:
    struct State;
    std::unique_ptr<State> m_state;
};

// What is at `path`, told without following it: a folder of its own, a
// link of any kind, or something else (a file, nothing at all).
//
// Asked of the system directly rather than of std::filesystem, because
// the standard libraries Seabass is built with do not agree on what a
// link is. MSVC's reports a directory junction as the non-standard
// file_type::junction, neither a symlink nor a directory, while its
// directory_entry::is_directory() follows one; MinGW's libstdc++ sees no
// links at all on Windows (its lstat is stat), so is_symlink() is never
// true there and every walk goes through. A tree walk or a deletion that
// trusts any of those can leave the stick and act on the folder a link
// points at.
//
// On Windows any entry carrying FILE_ATTRIBUTE_REPARSE_POINT is a Link:
// junctions, directory symlinks and volume mount points, and also cloud
// placeholders (a OneDrive folder not yet downloaded). Refusing those is
// the safe side: what a placeholder holds lives on a server and on the
// user's other machines, and nothing Seabass walks or deletes belongs in
// one. Elsewhere it is symlink_status().
//
// Never throws. A path that is not there is Other with `ec` clear; `ec`
// is set only when the system could not say, and then the answer is
// Other too, so a caller that treats "not a RealFolder" as "keep out"
// gets the safe answer either way.
enum class FolderKind
{
    RealFolder,
    Link,
    Other,
};
FolderKind folderKind(const std::filesystem::path &path, std::error_code &ec) noexcept;
// Tests: the paths that carry the mark of a cloud placeholder, which only
// Windows' own cloud services can make. A Link to folderKind() then, and
// none to isSymlinkOrJunction(), as there. Set before any thread asks.
std::function<bool(const std::filesystem::path &path)> &cloudEntriesForTesting();

// A folder of its own, not a link to one: folderKind() == RealFolder.
bool isRealFolder(const std::filesystem::path &path, std::error_code &ec) noexcept;

// A link of any kind, to a file or a folder: folderKind() == Link. For a
// walk that must not report a file it reaches through a link, the same
// on every toolchain: MinGW's library calls a file symlink on Windows a
// regular file.
bool isLink(const std::filesystem::path &path, std::error_code &ec) noexcept;

// A symlink or a junction, and nothing else: on Windows the reparse tag
// is read, so a OneDrive placeholder or a deduplicated file, which are
// reparse points too, is not one; elsewhere a symlink. Never throws;
// `ec` is set, and the answer false, only when the system could not say
// (a missing path is not one, without an error).
bool isSymlinkOrJunction(const std::filesystem::path &path, std::error_code &ec) noexcept;

// The file or folder `path` leads to, every link resolved, on every
// toolchain (MinGW's library resolves none). Empty with `ec` set when it
// leads nowhere or the system could not say. Never throws.
std::filesystem::path linkResolved(const std::filesystem::path &path, std::error_code &ec) noexcept;

// Whether this user may not write the file at `path`: on Windows its
// read-only attribute, elsewhere access(W_OK) (its mode, or a read-only
// mount). POSIX follows a link; Windows answers for the link itself. Ask
// isSymlinkOrJunction() first where the link matters. Never throws; `ec` is set, and
// the answer false, only when the system could not say (a missing path is
// not one, without an error).
bool isWriteProtectedFile(const std::filesystem::path &path, std::error_code &ec) noexcept;

// Whether the file is known to be owned by another user than this one.
// False on Windows, which isWriteProtectedFile() asks for the read-only
// attribute only.
bool belongsToAnotherUser(const std::filesystem::path &path) noexcept;

// Deletes `path` and everything under it, deepest first, reaching every
// entry through longPathSafe() and listing through DirectoryReader.
// Returns how many entries were removed.
//
// Use this instead of std::filesystem::remove_all for any tree that could
// contain a path past MAX_PATH. remove_all never returns on one: it
// retries the entry it cannot reach rather than giving up, so it spins at
// 100% CPU forever -- through the error_code overload, and also when its
// own root argument is already prefixed, because directory_iterator
// wanders off to the working directory as described above.
//
// A link (junction, directory or file symlink, dangling or not) is removed
// as the name it is and never descended into, also when it is `path`
// itself; what it leads to is left alone. That is asked of the system, not
// of std::filesystem, which on MinGW follows a junction. Failures are not
// reported here (see removeTree()); this is the best-effort form.
std::uintmax_t removeTreeBestEffort(const std::filesystem::path &path);

// What removeTree() did: how many names it removed, and the first thing
// that went wrong, if anything. A tree that is not wholly gone has
// `error` set and `failedAt` naming the entry; the rest was still tried.
struct TreeRemoval
{
    std::uintmax_t removed = 0;
    std::error_code error;
    std::filesystem::path failedAt;
    bool ok() const { return !error; }
    // Why the tree is not wholly gone, as one clause naming the entry, for
    // a caller to start with what it was removing and end with what to do
    // next. A refusal from removeTree(path, root) says it was a link, or
    // the path not being inside the root. Empty when ok().
    std::string why() const;
};

// Why removeTree(path, root) refused before removing anything. They come
// back in TreeRemoval::error, in treeRemovalCategory(), with failedAt
// naming the folder or the path concerned.
//   ThroughLink   a folder between the root and the path is a link (on
//                 Windows also a junction, a mount point or a cloud
//                 placeholder), so the path leads somewhere else
//   OutsideRoot   the path is not spelled as a name inside the root: it
//                 is the root itself, starts elsewhere, or has ".", ".."
//                 or an empty name on the way
//   NameWindowsAlters  on Windows a folder on the way ends in a dot or a
//                 space, or holds a colon (see foldersOnTheWay())
enum class TreeRemovalRefusal
{
    ThroughLink = 1,
    OutsideRoot,
    NameWindowsAlters,
};
const std::error_category &treeRemovalCategory() noexcept;
std::error_code make_error_code(TreeRemovalRefusal refusal) noexcept;

// removeTreeBestEffort() with its failures told, for a caller that must
// know the tree is gone (a delete the user asked for must not be reported
// as done when part of it stayed). A link, to a file or a folder, dangling
// or not, is removed as the name it is, also as `path` itself; what it
// leads to is not touched. A read-only name is made writable first. The
// walk asks the system once per entry, and does not guard against another
// program swapping a folder for a link while it runs.
[[nodiscard]] TreeRemoval removeTree(const std::filesystem::path &path);

// removeTree() for a path inside a folder Seabass trusts: the backup
// store, the folder an archive lives in, a cache folder of its own.
// Every folder between `root` and `path` must be a real folder, not a
// link, or nothing is removed and the refusal is told (TreeRemovalRefusal).
//
// removeTree(path) alone takes a link *inside* the tree as a name, but a
// link on the way *to* `path` is followed by the system before the walk
// starts: with "door" a link, removeTree(root/door/victim) deletes
// victim in the folder door leads to. Checking only the parent is not
// enough (a link two folders up still leads out), and it would refuse a
// root the user made a link, or /tmp on macOS.
//
// `root` itself may be a link: it is the place the caller chose, and a
// backups folder the user moved elsewhere and linked back, or /var on
// macOS, is still that place. `path` must be spelled as `root` followed
// by names, the way callers build it (root / id); a trailing separator is
// dropped, so a link at the end is still removed as a name. The check is
// made from the top down. On POSIX it is made with descriptors: every folder
// on the way, and every folder of the tree, is opened with O_NOFOLLOW
// relative to the one above it, and the removal is relative to the folder
// held open, so a second program swapping a folder for a link between the
// check and the removal changes nothing about what is removed (#186); the
// price is one descriptor held per level, so a tree deeper than the limit of
// the process (256 by default on macOS) is told as an error with its entry,
// not removed half and silently. On
// Windows the check and the removal are two steps, and a junction swapped in
// between is not guarded against.
[[nodiscard]] TreeRemoval removeTree(const std::filesystem::path &path, const std::filesystem::path &root);

// Test seam (#186): called between a folder having been looked at and used, so a test can swap it for a
// link in that very gap, as another program could. `folder` is the one concerned, `gap` which gap:
//   OnTheWay       a folder on the way to the path, looked at, about to be opened
//   BeforeRemoval  the last folder on the way, held open, before the removal begins
//   BeforeListing  a folder of the tree, looked at, about to be opened to be listed
// Never set outside tests.
enum class TreeGap
{
    OnTheWay,
    BeforeRemoval,
    BeforeListing,
};
void setTreeRemovalGapForTesting(std::function<void(const std::filesystem::path &folder, TreeGap gap)> hook);

// removeTree(path, root) without the failure told: nothing is removed
// through a link on the way, and the count is then 0.
std::uintmax_t removeTreeBestEffort(const std::filesystem::path &path, const std::filesystem::path &root);

// Total size of every regular file at or under `path`, listing through
// DirectoryReader for the same reason removeTreeBestEffort does:
// fs::recursive_directory_iterator cannot descend past MAX_PATH, and on
// Windows it does not even fail there -- it reports success while
// enumerating the working directory, so a total built from it can count
// files that are not in the tree at all and miss the ones that are.
//
// Unreadable entries contribute zero rather than propagating an error:
// this is a figure to show a person, and one unreadable file should not
// discard the rest. Note that fs::file_size reports failure as
// (uintmax_t)-1, so a caller adding it up without checking turns a single
// bad file into a nonsense total.
//
// Symlinks are neither counted nor followed: a link's target can sit
// outside the tree being measured.
std::uintmax_t directoryTreeSizeBytes(const std::filesystem::path &path);

}  // namespace seabass::infrastructure

template<>
struct std::is_error_code_enum<seabass::infrastructure::TreeRemovalRefusal> : std::true_type
{
};
