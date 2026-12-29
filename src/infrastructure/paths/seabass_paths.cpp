// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/paths/seabass_paths.hpp"

#if !defined(_WIN32)
#include <sys/stat.h>
#include <cerrno>
#endif
#include "application/path_key.hpp"
#include "domain/track_matching.hpp"
#include "infrastructure/fs_remove.hpp"
#include "infrastructure/paths/absence_check.hpp"
#include "infrastructure/paths/file_times.hpp"
#include "infrastructure/paths/presence.hpp"
#include "infrastructure/paths/stored_name.hpp"
#include "infrastructure/paths/twin_names.hpp"
#include "infrastructure/file_clock.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/long_paths.hpp"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <system_error>
#include <vector>
#include <cstring>

#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace seabass::infrastructure::paths
{

namespace
{
constexpr const char *StickDirName = "Seabass";
constexpr const char *BackupsSubdir = "backups";
constexpr const char *CachesSubdir = "caches";
constexpr const char *OrphanedSubdir = "orphaned";
constexpr const char *MetadataSubdir = "metadata";
constexpr const char *FullSubdir = "full";

// An environment variable as a path, or empty when unset or blank. On
// Windows the narrow environment is in the ANSI code page, so a profile
// directory named for an account outside it (a Japanese user name) would
// not survive std::getenv(). _wgetenv() is no better in a process that
// starts through main(): the CRT builds its wide environment lazily by
// converting the narrow one, code page and all. GetEnvironmentVariableW
// reads the OS's own Unicode block. The variable names are ASCII.
fs::path envPath(const char *name)
{
#if defined(_WIN32)
    const std::wstring wideName(name, name + std::strlen(name));
    std::wstring value(MAX_PATH, L'\0');
    DWORD length = ::GetEnvironmentVariableW(wideName.c_str(), value.data(), static_cast<DWORD>(value.size()));
    if (length >= value.size()) {
        value.resize(length);
        length = ::GetEnvironmentVariableW(wideName.c_str(), value.data(), static_cast<DWORD>(value.size()));
    }
    if (length > 0 && length < value.size()) {
        value.resize(length);
        return fs::path(value);
    }
#else
    const char *value = std::getenv(name);
    if (value != nullptr && *value != '\0') {
        return fs::path(value);
    }
#endif
    return {};
}

fs::path homeDirectory()
{
#if defined(_WIN32)
    if (const fs::path profile = envPath("USERPROFILE"); !profile.empty()) {
        return profile;
    }
    const fs::path drive = envPath("HOMEDRIVE");
    const fs::path path = envPath("HOMEPATH");
    if (!drive.empty() && !path.empty()) {
        // "C:" + "\Users\x": concatenation, not operator/, which would
        // put a separator after the drive letter's colon.
        fs::path home = drive;
        home += path;
        return home;
    }
#else
    if (const fs::path home = envPath("HOME"); !home.empty()) {
        return home;
    }
#endif
    // No home is not a situation to invent a path for -- returning "."
    // would scatter Seabass data through whatever directory the process
    // happened to start in.
    return fs::path(".");
}
}  // namespace

std::string stickRootForCatalogPath(const std::string &catalogPath)
{
    return pathToUtf8(pathFromUtf8(catalogPath).parent_path());
}

std::string normalStickRoot(const std::string &stickRoot)
{
    fs::path root = pathFromUtf8(stickRoot).lexically_normal();
    // A trailing separator survives lexically_normal() as an empty last
    // element. A bare root has no relative part, and its separator stays.
    if (!root.has_filename() && root.has_relative_path()) {
        root = root.parent_path();
    }
    return pathToUtf8(root);
}

std::string normalStickRootForCatalogPath(const std::string &catalogPath)
{
    return normalStickRoot(pathToUtf8(pathFromUtf8(normalStickRoot(catalogPath)).parent_path()));
}

namespace
{

// `path` without the "\\?\" prefix longPathSafe() puts on a long path,
// "\\?\UNC\server" back to "\\server", so a prefixed and a plain spelling
// of one place have the same names. The path itself elsewhere.
fs::path withoutLongPathPrefix(const fs::path &path)
{
    using Char = fs::path::value_type;
    const fs::path::string_type &native = path.native();
    const auto slash = [](Char c) { return c == Char('\\') || c == Char('/'); };
    // The prefix is \\?\ (or //?/): taken off, and \\?\UNC\ of a share becomes \\ again.
    if (native.size() >= 4 && slash(native[0]) && slash(native[1]) && native[2] == Char('?') && slash(native[3])) {
        const bool unc = native.size() >= 8 && (native[4] == Char('U') || native[4] == Char('u'))
                         && (native[5] == Char('N') || native[5] == Char('n')) && (native[6] == Char('C') || native[6] == Char('c'))
                         && slash(native[7]);
        if (!unc) {
            return fs::path(native.substr(4));
        }
        // The share's long-path form, "\\?\UNC\server\share", is "\\server\share".
        return fs::path(fs::path::string_type(2, Char('\\')) + native.substr(8));
    }
    return path;
}

// The names of `path` made lexically normal, root name and root directory
// first where it has them, without the empty name a trailing separator
// leaves.
std::vector<fs::path> lexicalNames(const fs::path &path)
{
    std::vector<fs::path> names;
    for (const fs::path &name : path.lexically_normal()) {
        if (!name.empty()) {
            names.push_back(name);
        }
    }
    return names;
}

}  // namespace

std::optional<std::string> spellingBelowStickRoot(const std::string &stickRoot, const std::string &file)
{
    try {
        fs::path rootPath = withoutLongPathPrefix(pathFromUtf8(stickRoot));
        const fs::path filePath = withoutLongPathPrefix(pathFromUtf8(file));
        // A bare drive ("D:") handed over as a stick root means the drive's
        // root, as a stick on Windows is one. Only Windows paths have a
        // root name.
        if (rootPath.has_root_name() && !rootPath.has_root_directory() && !rootPath.has_relative_path()) {
            rootPath += fs::path::preferred_separator;
        }
        // Otherwise a path with a root directory and one without are not
        // one place: "D:x" is below drive D's current folder.
        if (rootPath.has_root_directory() != filePath.has_root_directory()) {
            return std::nullopt;
        }
        const std::vector<fs::path> root = lexicalNames(rootPath);
        const std::vector<fs::path> names = lexicalNames(filePath);
        if (root.empty() || names.size() <= root.size()) {
            return std::nullopt;
        }
        // The root's names by key: the root is the caller's and the stick
        // is one place however its letters were handed over. What is below
        // it is the stored spelling, and keeps the file's own letters.
        for (std::size_t i = 0; i < root.size(); ++i) {
            const std::string ours = pathToGenericUtf8(root[i]);
            const std::string theirs = pathToGenericUtf8(names[i]);
            if (ours != theirs && application::normalizedPathKey(ours) != application::normalizedPathKey(theirs)) {
                return std::nullopt;
            }
        }
        std::string below;
        for (std::size_t i = root.size(); i < names.size(); ++i) {
            const std::string name = pathToUtf8(names[i]);
            // A relative path climbing above where it starts keeps its
            // ".." when made normal: not below the root.
            if (name == "..") {
                return std::nullopt;
            }
            below += "/" + name;
        }
        return below;
    } catch (const std::exception &) {
        // A path that is not UTF-8, or no memory to spell it.
        return std::nullopt;
    }
}

namespace
{

std::function<void(const fs::path &, std::set<std::string> &)> &folderListingTestRule()
{
    static std::function<void(const fs::path &, std::set<std::string> &)> rule;
    return rule;
}

// A path a library stores, to ask the stick about: a backslash separates
// folders in it, as it does to application::normalizedPathKey, also where
// the system takes it for a letter of a name.
fs::path storedPath(const std::string &path)
{
    std::string separated = path;
    if (fs::path::preferred_separator == '/') {  // path-ok: the system's separator, for a file path
        std::replace(separated.begin(), separated.end(), '\\', '/');
    }
    return pathFromUtf8(separated);
}

// What `folder` lists, whole, or nullopt on any failure.
std::optional<std::set<std::string>> listedNames(const fs::path &folder)
{
    try {
        std::error_code ec;
        DirectoryReader reader(folder, ec);
        if (ec) {
            return std::nullopt;
        }
        std::set<std::string> names;
        fs::path child;
        while (reader.next(child, ec)) {
            names.insert(pathToUtf8(child.filename()));
        }
        if (ec) {
            return std::nullopt;
        }
        if (const auto &rule = folderListingTestRule()) {
            rule(folder, names);
        }
        return names;
    } catch (...) {
        // A name that is not UTF-8, or no memory: not a listing to go by.
        return std::nullopt;
    }
}

}  // namespace

void setFolderListingRuleForTesting(std::function<void(const fs::path &folder, std::set<std::string> &names)> rule)
{
    folderListingTestRule() = std::move(rule);
}

const std::optional<std::set<std::string>> &FolderNames::of(const fs::path &folder, bool again)
{
    static const std::optional<std::set<std::string>> none;
    try {
        const std::string key = pathToGenericUtf8(folder);
        const auto known = m_names.find(key);
        if (known != m_names.end()) {
            if (!again) {
                return known->second.names;
            }
            // Read again only where the folder may have changed since the
            // kept listing: a file made, moved in or taken out there moves
            // its modification time on the filesystems that keep it, and
            // only that can change what it lists (#172). A change within
            // the same timestamp tick as the listing leaves the time equal,
            // so, as git does with an index entry, the kept listing is
            // trusted only where the folder's time now is older than the
            // wall-clock time the listing was taken at by a margin of two
            // seconds; anything closer, or a time moved since, reads
            // again. Where the time stands still from before the listing,
            // as on FAT32 and exFAT, the kept listing answers. They fold
            // case, so of two capitalisations "one file" is right there
            // anyway; two forms of an accent can be two files, and a delete
            // starts from listings of its own (AskWhoseRow).
            std::error_code ec;
            const fs::file_time_type modified = seabass::infrastructure::lastWriteTime(folder, ec);
            if (!ec
                && infrastructure::toSystemClock(modified) + std::chrono::seconds(2) <= known->second.listedAt) {
                return known->second.names;
            }
        }
        // The wall-clock time is taken before the listing: a change between
        // the two leaves the folder's time not clearly older than it, and
        // the next question reads again.
        const std::chrono::system_clock::time_point listedAt = std::chrono::system_clock::now();
        std::optional<std::set<std::string>> names = listedNames(folder);
        if (known != m_names.end()) {
            known->second.names = std::move(names);
            known->second.listedAt = listedAt;
            known->second.byKey.reset();
            return known->second.names;
        }
        return m_names.emplace(key, Listing{std::move(names), listedAt, std::nullopt}).first->second.names;
    } catch (...) {
        return none;
    }
}

const std::vector<std::string> &FolderNames::ofKey(const fs::path &folder, const std::string &key)
{
    static const std::vector<std::string> none;
    const auto known = m_names.find(pathToGenericUtf8(folder));
    if (known == m_names.end() || !known->second.names) {
        return none;
    }
    Listing &listing = known->second;
    if (!listing.byKey) {
        std::unordered_map<std::string, std::vector<std::string>> byKey;
        byKey.reserve(listing.names->size());
        for (const std::string &name : *listing.names) {
            byKey[application::normalizedPathKey(name)].push_back(name);
        }
        listing.byKey = std::move(byKey);
    }
    const auto found = listing.byKey->find(key);
    return found == listing.byKey->end() ? none : found->second;
}

std::optional<bool> sameFileOnStick(const std::string &a, const std::string &b, FolderNames &folders)
{
    try {
        const fs::path first = storedPath(a).lexically_normal();
        const fs::path second = storedPath(b).lexically_normal();
        std::error_code ec;
        if (!fs::exists(longPathSafe(first), ec) || ec || !fs::exists(longPathSafe(second), ec) || ec) {
            return std::nullopt;
        }
        // Both on the stick, absolute: from a relative path the folders
        // would be listed from wherever the process is.
        if (first.root_path().empty()
            || pathToGenericUtf8(first.root_path()) != pathToGenericUtf8(second.root_path())) {
            return std::nullopt;
        }
        std::vector<fs::path> ours;
        std::vector<fs::path> theirs;
        for (const fs::path &part : first.relative_path()) {
            if (!part.empty()) {
                ours.push_back(part);
            }
        }
        for (const fs::path &part : second.relative_path()) {
            if (!part.empty()) {
                theirs.push_back(part);
            }
        }
        if (ours.size() != theirs.size()) {
            return std::nullopt;
        }
        // Down the folders both spellings lead through, as the folders
        // list them.
        fs::path folder = first.root_path();
        for (std::size_t i = 0; i < ours.size(); ++i) {
            const std::string one = pathToUtf8(ours[i]);
            const std::string other = pathToUtf8(theirs[i]);
            if (one == other) {
                folder /= ours[i];
                continue;
            }
            // A kept listing for "two entries"; for "one", read again when
            // the folder's time has moved, which a file made since in the
            // other spelling would change.
            bool listsOne = false;
            bool listsOther = false;
            for (const bool again : {false, true}) {
                const auto &names = folders.of(folder, again);
                if (!names) {
                    return std::nullopt;
                }
                listsOne = names->count(one) > 0;
                listsOther = names->count(other) > 0;
                if (listsOne && listsOther) {
                    // Two entries, and both paths there: two places.
                    return false;
                }
            }
            if (!listsOne && !listsOther) {
                // Neither spelling listed, yet both open (a folder "ARTIST"
                // asked as "Artist" and "artist" on a disk folding case):
                // both are the folder's one entry of that key, where it
                // has exactly one.
                const std::vector<std::string> &entries = folders.ofKey(folder, application::normalizedPathKey(one));
                if (entries.size() != 1) {
                    return std::nullopt;
                }
                folder /= pathFromUtf8(entries.front());
                continue;
            }
            // One entry, which the other spelling, there as well, opens.
            folder /= listsOne ? ours[i] : theirs[i];
        }
        // A Mac opens "é" stored composed and decomposed as one name, and
        // lists both decomposed: two files look like one from here (#479).
        if (domain::accentsWrittenOtherwise(a, b)) {
            NameListings listings;
            if (troubleWithNames(first, &listings) || troubleWithNames(second, &listings)) {
                return std::nullopt;
            }
        }
        return true;
    } catch (const std::exception &) {
        // A path that is not UTF-8, or no memory to spell it.
        return std::nullopt;
    }
}

OtherAccentForms otherAccentForms(const std::string &file, const std::string &stickRoot, FolderNames &folders)
{
    OtherAccentForms found;
    try {
        const auto ascii = [](const std::string &text) {
            return std::all_of(text.begin(), text.end(), [](char c) { return static_cast<unsigned char>(c) < 0x80; });
        };
        const std::optional<std::string> below = spellingBelowStickRoot(stickRoot, file);
        if (!below || ascii(*below)) {
            return found;
        }
        std::vector<fs::path> places{pathFromUtf8(stickRoot)};
        for (const fs::path &part : pathFromUtf8(below->substr(1))) {
            const std::string name = pathToUtf8(part);
            std::vector<fs::path> next;
            for (const fs::path &folder : places) {
                if (ascii(name)) {
                    next.push_back(folder / part);
                    continue;
                }
                const Looked looked = lookAt(folder);
                if (looked.notThere()) {
                    continue;
                }
                if (looked.cannotTell() || !folders.of(folder)) {
                    found.cannotTell = true;
                    continue;
                }
                for (const std::string &entry : folders.ofKey(folder, application::normalizedPathKey(name))) {
                    next.push_back(folder / pathFromUtf8(entry));
                }
            }
            places = std::move(next);
        }
        for (const fs::path &place : places) {
            const std::string spelled = pathToUtf8(place);
            const std::optional<std::string> its = spellingBelowStickRoot(stickRoot, spelled);
            if (!its || *its == *below) {
                continue;
            }
            const Looked looked = lookAt(place);
            if (looked.cannotTell()) {
                found.cannotTell = true;
            } else if (looked.isFile()) {
                found.files.push_back(spelled);
            }
        }
    } catch (const std::exception &) {
        // A path that is not UTF-8, or no memory to spell it.
        found.cannotTell = true;
    }
    return found;
}

namespace
{

// Whether the stick `file` belongs to is in: the first folder on the way to
// it is there, or a library's folder, or the stick's list of files to delete.
// The root alone does not tell: a stick pulled out can leave its empty mount
// folder.
bool stickIsIn(const std::string &file, const std::string &stickRoot)
{
    const fs::path root = pathFromUtf8(stickRoot);
    std::error_code ec;
    if (!fs::is_directory(longPathSafe(root), ec)) {
        return false;
    }
    const std::optional<std::string> below = spellingBelowStickRoot(stickRoot, file);
    const fs::path way = below ? pathFromUtf8(below->substr(1)) : fs::path();
    return (way.has_parent_path() && fs::is_directory(longPathSafe(root / *way.begin()), ec))
        || fs::is_directory(longPathSafe(root / "PIONEER"), ec) || fs::is_directory(longPathSafe(root / "Engine Library"), ec)
        || fs::exists(longPathSafe(stickPendingDeletions(root)), ec);
}

}  // namespace

IsItGone isItGone(const std::string &file, const std::string &stickRoot, FolderNames &folders)
{
    using Answer = IsItGone::Answer;
    // exists() answers false for BOTH "it is gone" and "I could not look", and
    // only the error code tells them apart. Untested, a file Seabass could not
    // examine, on a stick with a failing cell or in a folder it cannot search,
    // was taken for one already dealt with: left on the stick, and dropped
    // from the list so that no later pass would ever try it again.
    //
    // Asked of Windows itself under libstdc++ (the MinGW build), whose
    // exists() reads an access-denied file as absent, with no error (#217).
    //
    // Prefixed: a track under a long artist/album path can sit past MAX_PATH,
    // where the unprefixed call answers "not there" about a file that is.
    const fs::path path = longPathSafe(pathFromUtf8(file));
    std::error_code ec;
    if (existsAsWindowsSaysIt(path, ec)) {
        return {Answer::There, {}, {}};
    }
    if (ec) {
        return {Answer::CannotTell, {}, "could not tell whether the file is still there: " + ec.message()};
    }
    // A name the folder lists and this computer cannot open reads as absent.
    if (const std::error_code doubt = doubtAboutName(path)) {
        return {Answer::CannotTell, {}, doubt.message()};
    }
    OtherAccentForms others = otherAccentForms(file, stickRoot, folders);
    // A file of a stick that was pulled out is not gone. Looked at once more
    // after that: the stick may be back since the first look.
    if (!stickIsIn(file, stickRoot)) {
        return {Answer::CannotTell, {}, "the stick was taken out"};
    }
    if (existsAsWindowsSaysIt(path, ec)) {
        return {Answer::There, {}, {}};
    }
    if (ec) {
        return {Answer::CannotTell, {}, "could not tell whether the file is still there: " + ec.message()};
    }
    if (!others.files.empty()) {
        return {Answer::OtherName, std::move(others.files.front()), {}};
    }
    if (others.cannotTell) {
        return {Answer::CannotTell, {},
                "could not tell whether the file is still there: a folder on the way could not be read"};
    }
    return {Answer::Gone, {}, {}};
}

OtherAccentForms storedAccentForm(const std::string &file, const std::string &stickRoot, FolderNames &folders)
{
    OtherAccentForms found;
    try {
        const std::optional<std::string> below = spellingBelowStickRoot(stickRoot, file);
        if (!below || !infrastructure::hasAccent(*below) || !infrastructure::listsNamesDecomposed(pathFromUtf8(stickRoot))) {
            return found;
        }
        fs::path listed = pathFromUtf8(stickRoot);
        fs::path stored = listed;
        for (const fs::path &part : pathFromUtf8(below->substr(1))) {
            const std::string name = pathToUtf8(part);
            if (!infrastructure::hasAccent(name)) {
                listed /= part;
                stored /= part;
                continue;
            }
            const std::vector<std::string> entries = folders.of(listed)
                ? folders.ofKey(listed, application::normalizedPathKey(name))
                : std::vector<std::string>{};
            if (entries.size() != 1) {
                found.cannotTell = true;
                return found;
            }
            const fs::path entry = listed / pathFromUtf8(entries.front());
            const std::string its = infrastructure::storedName(entry, entries.front(), true);
            // Not the composed form, as far as storedName() could see: then
            // nothing may be there under it, or the two can't be told apart.
            if (const std::string composed = application::composedPathSpelling(entries.front());
                its != composed && !lookAt(listed / pathFromUtf8(composed)).notThere()) {
                found.cannotTell = true;
                return found;
            }
            listed = entry;
            stored /= pathFromUtf8(its);
        }
        const std::string spelled = pathToUtf8(stored);
        const std::optional<std::string> its = spellingBelowStickRoot(stickRoot, spelled);
        if (!its || !domain::accentsWrittenOtherwise(*its, *below)) {
            return found;
        }
        const Looked looked = lookAt(listed);
        if (looked.cannotTell() || infrastructure::doubtAboutName(listed)) {
            found.cannotTell = true;
        } else if (looked.isFile()) {
            found.files.push_back(spelled);
        }
    } catch (const std::exception &) {
        found.cannotTell = true;
    }
    return found;
}

bool opensByOtherAccentForm(const std::string &file, const std::string &stored, const std::string &stickRoot)
{
    try {
        if (!infrastructure::listsNamesDecomposed(pathFromUtf8(stickRoot))
            || application::normalizedPathKey(file) != application::normalizedPathKey(stored)
            || !domain::accentsWrittenOtherwise(file, stored)) {
            return false;
        }
        const fs::path one = pathFromUtf8(file);
        const fs::path other = pathFromUtf8(stored);
        std::error_code ec;
        const bool same = infrastructure::sameEntryForTesting ? infrastructure::sameEntryForTesting(one, other)
                                                              : fs::equivalent(one, other, ec) && !ec;
        return same && !infrastructure::doubtAboutName(other);
    } catch (const std::exception &) {
        return false;
    }
}

std::vector<bool> mayBeAnotherTracks(const std::vector<std::string> &rows, const std::string &file, bool listed,
                                     FolderNames &folders)
{
    const auto two = [&](const std::string &a, const std::string &b) {
        return domain::accentsWrittenOtherwise(a, b) && sameFileOnStick(a, b, folders) != std::optional<bool>(true);
    };
    std::vector<bool> anothers(rows.size(), false);
    for (std::size_t i = 0; i < rows.size(); ++i) {
        anothers[i] = anothers[i] || (listed && two(rows[i], file));
        for (std::size_t j = i + 1; j < rows.size(); ++j) {
            if (two(rows[i], rows[j])) {
                // With a row of its own spelling, only what differs from it.
                anothers[i] = anothers[i] || !listed;
                anothers[j] = anothers[j] || !listed;
            }
        }
    }
    return anothers;
}

std::vector<bool> mayBeAnotherTracks(const std::vector<std::string> &rows, const std::string &file, bool listed,
                                     AskWhoseRow &ask)
{
    const auto plain = [](const std::string &path) {
        try {
            return pathToGenericUtf8(storedPath(path).lexically_normal());
        } catch (const std::exception &) {
            return path;
        }
    };
    std::vector<bool> anothers = mayBeAnotherTracks(rows, file, listed, ask.folders);
    for (std::size_t i = 0; i < rows.size(); ++i) {
        if (anothers[i]) {
            ask.ofTwoTracks.insert(plain(rows[i]));
            if (listed) {
                ask.ofTwoTracks.insert(plain(file));
            }
        }
    }
    if (ask.ofTwoTracks.empty() && !ask.libraryNotRead) {
        return anothers;
    }
    const bool fileOfTwo = ask.libraryNotRead || ask.ofTwoTracks.contains(plain(file));
    for (std::size_t i = 0; i < rows.size(); ++i) {
        anothers[i] = anothers[i] || ask.ofTwoTracks.contains(plain(rows[i]))
            || (fileOfTwo && domain::accentsWrittenOtherwise(rows[i], file)
                && sameFileOnStick(rows[i], file, ask.folders) != std::optional<bool>(true));
    }
    return anothers;
}

void learnTwoTracks(const std::vector<std::string> &paths, AskWhoseRow &ask)
{
    std::map<std::string, std::set<std::string>> byKey;
    for (const std::string &path : paths) {
        // An accent, in either form, is not ASCII.
        if (std::any_of(path.begin(), path.end(), [](char c) { return static_cast<unsigned char>(c) >= 0x80; })) {
            byKey[application::normalizedPathKey(path)].insert(path);
        }
    }
    for (const auto &[key, spelled] : byKey) {
        if (spelled.size() > 1) {
            (void)mayBeAnotherTracks(std::vector<std::string>(spelled.begin(), spelled.end()), {}, false, ask);
        }
    }
}

std::optional<bool> isRowOfFile(const std::string &rowFile, const std::string &file, FolderNames &folders)
{
    if (spelledAlike(rowFile, file)) {
        return true;
    }
    try {
        const fs::path first = fs::absolute(storedPath(rowFile)).lexically_normal();
        const fs::path second = fs::absolute(storedPath(file)).lexically_normal();
        const std::optional<bool> told = sameFileOnStick(pathToUtf8(first), pathToUtf8(second), folders);
        if (told == std::optional<bool>(false)) {
            return told;
        }
        if (!told) {
            const Looked row = lookAt(first);
            const Looked wanted = lookAt(second);
            if (row.cannotTell() || wanted.cannotTell() || (!row.notThere() && !wanted.notThere())) {
                return std::nullopt;
            }
        }
        const auto partsOf = [](const fs::path &path) {
            std::vector<fs::path> parts;
            for (const fs::path &part : path.relative_path()) {
                if (!part.empty()) {
                    parts.push_back(part);
                }
            }
            return parts;
        };
        const std::vector<fs::path> ours = partsOf(first);
        const std::vector<fs::path> theirs = partsOf(second);
        if (ours.size() != theirs.size() || first.root_path() != second.root_path()) {
            return std::nullopt;
        }
        // From the last folder both spellings lead through that is there.
        std::size_t depth = 0;
        fs::path start = first.root_path();
        while (depth + 1 < ours.size() && ours[depth] == theirs[depth]) {
            start /= ours[depth++];
        }
        for (Looked at = lookAt(start); !at.isFolder(); at = lookAt(start)) {
            if (at.cannotTell()) {
                return std::nullopt;
            }
            if (!at.notThere() || depth == 0) {
                return true;  // no folder, so no file below it
            }
            start = start.parent_path();
            --depth;
        }
        // What the folders below hold under the key, level by level. Also
        // where both open: a disk folding case opens a third spelling as
        // one of two files, and may be read as the other elsewhere.
        std::vector<fs::path> held{start};
        for (; depth < ours.size(); ++depth) {
            const std::string one = pathToUtf8(ours[depth]);
            const std::string other = pathToUtf8(theirs[depth]);
            const std::string key = application::normalizedPathKey(one);
            std::vector<fs::path> below;
            for (const fs::path &folder : held) {
                const Looked at = lookAt(folder);
                if (at.cannotTell()) {
                    return std::nullopt;
                }
                if (!at.isFolder()) {
                    continue;
                }
                const auto &names = folders.of(folder, true);
                if (!names) {
                    return std::nullopt;
                }
                if (one != other && names->count(one) > 0 && names->count(other) > 0) {
                    return false;
                }
                if (one == other && names->count(one) > 0) {
                    below.push_back(folder / ours[depth]);
                    continue;
                }
                for (const std::string &name : folders.ofKey(folder, key)) {
                    below.push_back(folder / pathFromUtf8(name));
                }
            }
            held = std::move(below);
        }
        return held.size() <= 1 ? std::optional<bool>(true) : std::nullopt;
    } catch (const std::exception &) {
        // A path that is not UTF-8, or no memory to spell it.
        return std::nullopt;
    }
}

bool spelledAlike(const std::string &a, const std::string &b)
{
    if (a == b) {
        return true;
    }
    try {
        return pathToGenericUtf8(pathFromUtf8(a)) == pathToGenericUtf8(pathFromUtf8(b));
    } catch (const std::exception &) {
        return false;
    }
}

namespace
{
std::function<bool(const fs::path &)> &stickRootTestRule()
{
    static std::function<bool(const fs::path &)> rule;
    return rule;
}
}  // namespace

void setStickRootRuleForTesting(std::function<bool(const fs::path &root)> accepts)
{
    stickRootTestRule() = std::move(accepts);
}

bool isStickRoot(const fs::path &root, std::error_code &ec) noexcept
{
    ec.clear();
    try {
        if (!fs::is_directory(root, ec) || ec) {
            return false;
        }
        if (const auto &rule = stickRootTestRule(); rule && rule(root)) {
            return true;
        }
        std::error_code library;
        if (fs::is_directory(root / "PIONEER", library) || fs::is_directory(root / "Engine Library", library)) {
            return true;
        }
#if defined(_WIN32)
        return root == root.root_path();
#else
        struct stat inside;
        struct stat above;
        const fs::path parent = root.parent_path().empty() ? fs::path("/") : root.parent_path();
        if (::stat(root.c_str(), &inside) != 0 || ::stat(parent.c_str(), &above) != 0) {
            ec = std::error_code(errno, std::generic_category());
            return false;
        }
        return inside.st_dev != above.st_dev;
#endif
    } catch (...) {
        ec = std::make_error_code(std::errc::not_enough_memory);
        return false;
    }
}

FolderIdentity folderIdentityOf(const fs::path &folder) noexcept
{
    FolderIdentity identity;
#if defined(_WIN32)
    HANDLE handle = ::CreateFileW(infrastructure::longPathSafe(folder).c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                  nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (handle != INVALID_HANDLE_VALUE) {
        BY_HANDLE_FILE_INFORMATION info;
        if (::GetFileInformationByHandle(handle, &info)) {
            identity.device = info.dwVolumeSerialNumber;
            identity.node = (static_cast<std::uint64_t>(info.nFileIndexHigh) << 32) | info.nFileIndexLow;
            identity.known = true;
        }
        ::CloseHandle(handle);
    }
#else
    struct stat info;
    if (::stat(folder.c_str(), &info) == 0 && S_ISDIR(info.st_mode)) {
        identity.device = static_cast<std::uint64_t>(info.st_dev);
        identity.node = static_cast<std::uint64_t>(info.st_ino);
        identity.known = true;
    }
#endif
    return identity;
}

bool makeFolderOnStick(const fs::path &folder, const fs::path &stickRoot, std::error_code &ec,
                       const FolderIdentity *sameFolder) noexcept
{
    ec.clear();
    try {
        // A folder this Mac lists and cannot open, or keeps as one with
        // another, is not there to the calls below, which would make a
        // second one beside it (#487).
        for (fs::path at = folder; !at.empty() && at != at.root_path(); at = at.parent_path()) {
            std::error_code thereEc;
            if (fs::is_directory(infrastructure::longPathSafe(at), thereEc)) {
                break;
            }
            if (const std::error_code doubt = infrastructure::doubtAboutName(withoutLongPathPrefix(at))) {
                ec = doubt;
                return false;
            }
        }
        if (stickRoot.empty()) {
            fs::create_directories(infrastructure::longPathSafe(folder), ec);
            return !ec && fs::is_directory(infrastructure::longPathSafe(folder), ec);
        }
        if (sameFolder != nullptr && sameFolder->known) {
            // A root the user named: it is still that folder, or nothing is made in it.
            if (!(folderIdentityOf(stickRoot) == *sameFolder)) {
                ec = std::make_error_code(std::errc::no_such_device);
                return false;
            }
        } else {
            std::error_code rootEc;
            if (!isStickRoot(stickRoot, rootEc)) {
                ec = rootEc ? rootEc : std::make_error_code(std::errc::no_such_device);
                return false;
            }
        }
        // Level by level below the root, never the root itself: a stick that goes between the check above and
        // the first folder made cannot have its root made again at the mount point. Both spelled the same way
        // (no \\?\ prefix on either) before they are compared: the restore gives a long folder with the prefix
        // and its root without.
        // And absolute and normal (no "..", no ".", no trailing separator): a root named as ./stick or a folder
        // with a ".." in it is the same place, and must not look as if it were not below the root.
        const auto normal = [](const fs::path &path) {
            fs::path result = fs::absolute(withoutLongPathPrefix(path)).lexically_normal();
            if (result.filename().empty() && result.has_parent_path() && result != result.root_path()) {
                result = result.parent_path();
            }
            return result;
        };
        const fs::path rootNormal = normal(stickRoot);
        const fs::path relative = normal(folder).lexically_relative(rootNormal);
        if (relative.empty() || *relative.begin() == "..") {
            ec = std::make_error_code(std::errc::invalid_argument);  // not below the root
            return false;
        }
        fs::path at = rootNormal;
        for (const fs::path &part : relative) {
            if (part.empty() || part == ".") {
                continue;
            }
            at /= part;
            std::error_code madeEc;
            if (fs::create_directory(infrastructure::longPathSafe(at), madeEc) || !madeEc) {
                continue;  // made, or there already
            }
            if (fs::is_directory(infrastructure::longPathSafe(at), ec)) {
                continue;
            }
            ec = madeEc;
            return false;
        }
        return fs::is_directory(infrastructure::longPathSafe(folder), ec);
    } catch (...) {
        ec = std::make_error_code(std::errc::not_enough_memory);
        return false;
    }
}

fs::path stickDir(const fs::path &stickRoot)
{
    return stickRoot / StickDirName;
}

fs::path stickBackupsDir(const fs::path &stickRoot)
{
    return stickDir(stickRoot) / BackupsSubdir;
}

fs::path stickCachesDir(const fs::path &stickRoot)
{
    return stickDir(stickRoot) / CachesSubdir;
}

fs::path stickOrphanedDir(const fs::path &stickRoot)
{
    return stickDir(stickRoot) / OrphanedSubdir;
}

fs::path stickOperationLog(const fs::path &stickRoot)
{
    return stickDir(stickRoot) / "seabass.log";
}

fs::path stickPendingDeletions(const fs::path &stickRoot)
{
    return stickOrphanedDir(stickRoot) / "pending-deletions.jsonl";
}

fs::path stickMetadataCache(const fs::path &stickRoot)
{
    return stickCachesDir(stickRoot) / "metadata.jsonl";
}

fs::path stickRekordboxBaseline(const fs::path &stickRoot)
{
    return stickDir(stickRoot) / "rekordbox-baseline.tsv.gz";
}

fs::path stickRekordboxBaselineMore(const fs::path &stickRoot)
{
    return stickDir(stickRoot) / "rekordbox-baseline-more.tsv.gz";
}

fs::path stickBackupNote(const fs::path &stickRoot)
{
    return stickDir(stickRoot) / "backup-of.tsv.gz";
}

fs::path stickBeatGridLedger(const fs::path &stickRoot)
{
    return stickDir(stickRoot) / "beat-grids.tsv";
}

fs::path stickPlaylistTracksChildren(const fs::path &stickRoot)
{
    return stickDir(stickRoot) / "playlist-tracks-children.tsv";
}

fs::path stickAnalysisLedger(const fs::path &stickRoot)
{
    return stickDir(stickRoot) / "analysis.tsv.gz";
}

fs::path stickKeptEngineAnalysisDir(const fs::path &stickRoot)
{
    return stickDir(stickRoot) / "engine-analysis";
}

fs::path stickKeptRekordboxAnalysisDir(const fs::path &stickRoot)
{
    return stickDir(stickRoot) / "rekordbox-analysis";
}

fs::path stickEngineFolderMarksDir(const fs::path &stickRoot)
{
    return stickDir(stickRoot) / "engine-folders";
}

fs::path stickEngineMyTags(const fs::path &stickRoot)
{
    return stickDir(stickRoot) / "engine-my-tags.tsv";
}

fs::path stickCueOriginsDir(const fs::path &stickRoot)
{
    return stickDir(stickRoot) / "cue-origins";
}

bool isInCueOriginsDir(const fs::path &file)
{
    for (fs::path folder = file.parent_path(); folder.has_relative_path(); folder = folder.parent_path()) {
        if (folder == stickCueOriginsDir(folder.parent_path().parent_path())) {
            return true;
        }
    }
    return false;
}

fs::path stickDurationCache(const fs::path &stickRoot)
{
    return stickCachesDir(stickRoot) / "durations.jsonl";
}

fs::path stickSilenceCache(const fs::path &stickRoot)
{
    return stickCachesDir(stickRoot) / "silence.jsonl";
}

fs::path stickAlignmentCache(const fs::path &stickRoot)
{
    return stickCachesDir(stickRoot) / "alignment.jsonl";
}

fs::path stickMixCache(const fs::path &stickRoot)
{
    return stickCachesDir(stickRoot) / "mix.jsonl";
}

namespace
{
fs::path &localRootOverride()
{
    static fs::path value;
    return value;
}
}  // namespace

void setLocalRootOverride(const fs::path &root)
{
    localRootOverride() = root;
}

fs::path localRoot()
{
    if (!localRootOverride().empty()) {
        return localRootOverride();
    }
    // Read every call rather than cached: a test sets it after this
    // translation unit is already loaded.
    if (const fs::path fromEnv = envPath("SEABASS_HOME"); !fromEnv.empty()) {
        return fromEnv;
    }
    return homeDirectory() / "Seabass";
}

fs::path localBackupsDir()
{
    return localRoot() / BackupsSubdir;
}

fs::path localFullBackupsDir()
{
    return localBackupsDir() / FullSubdir;
}

fs::path localMetadataDir()
{
    return localRoot() / MetadataSubdir;
}

fs::path localBrowsedBackupsDir()
{
    return localMetadataDir() / "browsed-backups";
}

fs::path localEngineArtworkDir()
{
    return localMetadataDir() / "engine-artwork";
}

fs::path localExtractsDir()
{
    return localMetadataDir() / "extracts";
}

}  // namespace seabass::infrastructure::paths
