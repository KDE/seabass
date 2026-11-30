// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/cleanup/stick_containment.hpp"

#include <filesystem>
#include <system_error>
#include <vector>

#include "application/path_key.hpp"
#include "application/stick_path_match.hpp"
#include "infrastructure/long_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"

namespace seabass::infrastructure::cleanup
{

namespace
{

// The root's key as isUnderStickRoot compares it: no trailing separator,
// except for a root that is only one.
std::string rootKey(const std::string &path)
{
    std::string key = application::normalizedPathKey(path);
    while (key.size() > 1 && key.back() == '/') {
        key.pop_back();
    }
    return key;
}

}  // namespace

bool isUnderStickRoot(const std::string &filePath, const std::string &stickRoot)
{
    if (filePath.empty() || stickRoot.empty()) {
        return false;
    }
    // normalizedPathKey folds separators and case, so the one separator
    // rule left is pathIsUnder's: the root itself is not under the root.
    const std::string file = application::normalizedPathKey(filePath);
    const std::string root = rootKey(stickRoot);
    return file != root && application::pathIsUnder(file, root);
}

FoldersOnTheWay foldersOnTheWay(const std::string &filePath, const std::string &stickRoot)
{
    namespace fs = std::filesystem;
    try {
        if (!isUnderStickRoot(filePath, stickRoot)) {
            return FoldersOnTheWay::NotTheStick;
        }
        // Counted, not found by key. Every element of the file's path is
        // a name the system steps through when it resolves the path,
        // split where the system splits it ('/' on POSIX, '/' and '\\' on
        // Windows). The first ones must spell the root, and every one
        // after them but the file's own name is a folder on the way, so
        // each of those is checked and none can be skipped. Walking up
        // until a folder's key matched the root's could stop early: the
        // key trims trailing spaces, so a top-level folder named " "
        // keyed as the root itself and was never looked at.
        const fs::path file = pathFromUtf8(filePath);
        const std::vector<fs::path> parts(file.begin(), file.end());
        std::vector<fs::path> rootParts;
        for (const fs::path &part : pathFromUtf8(stickRoot)) {
            rootParts.push_back(part);
        }
        // A root given with a trailing separator ends in an empty element.
        while (!rootParts.empty() && rootParts.back().empty()) {
            rootParts.pop_back();
        }
        if (rootParts.empty() || parts.size() <= rootParts.size()) {
            return FoldersOnTheWay::NotTheStick;
        }
        fs::path rootSpelled;
        for (const fs::path &part : rootParts) {
            rootSpelled /= part;
        }
        fs::path at;
        for (std::size_t i = 0; i < rootParts.size(); ++i) {
            at /= parts[i];
        }
        // The file's first elements are the root in another spelling
        // (case, separators), or the count is off and nothing is known.
        // Compared with a name after both, so no trimming at the end of
        // the key can make two different folders one.
        if (application::normalizedPathKey(pathToUtf8(at / "x"))
            != application::normalizedPathKey(pathToUtf8(rootSpelled / "x"))) {
            return FoldersOnTheWay::NotTheStick;
        }
        // The key folds case and composes accents, which is right for
        // FAT and exFAT and wrong on a case-sensitive filesystem, where
        // "STICK" next to "Stick" is another folder that nothing below
        // would ever look at. So the file's leading names, as it spells
        // them, must be the root's own folder.
        {
            std::error_code sameEc;
            const bool same = fs::equivalent(longPathSafe(at), longPathSafe(rootSpelled), sameEc);
            if (sameEc) {
                return FoldersOnTheWay::CannotTell;
            }
            if (!same) {
                return FoldersOnTheWay::NotTheStick;
            }
        }
        for (std::size_t i = rootParts.size(); i < parts.size(); ++i) {
            const std::string name = pathToUtf8(parts[i]);
            // An empty element is a trailing separator: the "file" is
            // then a folder. The system resolves "x/.." after following
            // x, so a link named before ".." leads wherever its target's
            // parent is. Nothing Seabass writes has either.
            if (name.empty() || name == "." || name == "..") {
                return FoldersOnTheWay::CannotTell;
            }
#if defined(_WIN32)
            // Windows drops a trailing dot or space from each name of a
            // path without the \\?\ prefix, and longPathSafe() adds that
            // prefix by length: the check and the removal could then reach
            // two different folders. A colon names a stream, not a folder.
            if (i + 1 < parts.size()
                && (name.back() == '.' || name.back() == ' ' || name.find(':') != std::string::npos)) {
                return FoldersOnTheWay::NameWindowsAlters;
            }
#endif
        }
        // From the top down, each folder spelled as the removal will
        // spell it, so the answer names the first way off the stick.
        for (std::size_t i = rootParts.size(); i + 1 < parts.size(); ++i) {
            at /= parts[i];
            std::error_code ec;
            const FolderKind kind = folderKind(at, ec);
            if (ec) {
                return FoldersOnTheWay::CannotTell;
            }
            if (kind == FolderKind::Link) {
                return FoldersOnTheWay::ThroughLink;
            }
            if (kind != FolderKind::RealFolder) {
                return FoldersOnTheWay::CannotTell;
            }
        }
        return FoldersOnTheWay::SticksOwn;
    } catch (...) {
        return FoldersOnTheWay::CannotTell;
    }
}

std::string whyNotTheSticksOwn(FoldersOnTheWay way)
{
    switch (way) {
        case FoldersOnTheWay::SticksOwn:
            return {};
        case FoldersOnTheWay::ThroughLink:
            return "it is reached through a link to a folder elsewhere, so it may not be on the stick at all";
        case FoldersOnTheWay::NotTheStick:
            return "its path leads to another folder than this stick's, though it is spelled like it";
        case FoldersOnTheWay::NameWindowsAlters:
            return "a folder on the way to it has a name Windows cannot open as written (it ends in a dot or a "
                   "space, or holds a colon)";
        case FoldersOnTheWay::CannotTell:
            break;
    }
    return "not every folder on the way to it could be checked";
}

}  // namespace seabass::infrastructure::cleanup
