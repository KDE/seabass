// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/cleanup/audio_file_walk.hpp"

#include <algorithm>
#include <array>
#include <filesystem>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "application/path_key.hpp"
#include "domain/playlist_file.hpp"
#include "infrastructure/long_paths.hpp"
#include "infrastructure/paths/stored_name.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "application/use_cases/fill_file_sizes.hpp"

namespace seabass::infrastructure::cleanup
{

namespace
{

namespace fs = std::filesystem;

// rekordbox and Engine between them import these. Measured on RV2 the
// whole stick is .mp3 and .m4a, but a stick from a different DJ will
// carry WAV and AIFF sets, and Engine also takes FLAC and Ogg.
constexpr std::array<const char *, 11> AudioExtensions = {
    ".mp3", ".m4a", ".mp4", ".aac", ".wav", ".wave", ".aif", ".aiff", ".aifc", ".flac", ".ogg",
};

std::string lowerExtension(const std::string &path)
{
    const std::size_t dot = path.find_last_of('.');
    if (dot == std::string::npos) {
        return {};
    }
    // A dot in a directory name is not an extension.
    const std::size_t slash = path.find_last_of("/\\");
    if (slash != std::string::npos && dot < slash) {
        return {};
    }
    std::string ext = path.substr(dot);
    for (auto &c : ext) {
        if (c >= 'A' && c <= 'Z') {
            c = static_cast<char>(c - 'A' + 'a');
        }
    }
    return ext;
}

AudioFileWalkResult walkImpl(const std::string &root, const application::CancellationToken &cancel, LinkedRoot linkedRoot,
                             std::vector<application::AudioFileOnDisk> *playlists,
                             const std::vector<std::string> &alsoTaken, CloudEntries cloudEntries);

}  // namespace

bool isAudioExtension(const std::string &path)
{
    const std::string ext = lowerExtension(path);
    if (ext.empty()) {
        return false;
    }
    return std::find_if(AudioExtensions.begin(), AudioExtensions.end(),
                        [&ext](const char *known) { return ext == known; }) != AudioExtensions.end();
}

AudioFileWalkResult walkAudioFiles(const std::string &root, const application::CancellationToken &cancel,
                                   LinkedRoot linkedRoot)
{
    return walkImpl(root, cancel, linkedRoot, nullptr, {}, CloudEntries::LeaveOut);
}

ImportFileWalkResult walkImportFiles(const std::string &root, const application::CancellationToken &cancel, LinkedRoot linkedRoot,
                                     const std::vector<std::string> &alsoTaken, CloudEntries cloudEntries)
{
    ImportFileWalkResult out;
    out.tree = walkImpl(root, cancel, linkedRoot, &out.playlistFiles, alsoTaken, cloudEntries);
    return out;
}

namespace
{

// A folder still to read: the path it is opened by, as listed, and its path
// as the stick stores it where that is another one (paths/stored_name.hpp).
struct PendingFolder
{
    fs::path listed;
    std::string stored;  // empty: the same
};

// The accented names of one folder on a volume that lists them decomposed,
// each with where its path is to be corrected.
class AccentedNames
{
public:
    // Every accented name the folder lists, whether it can be looked at or not.
    void meet(const std::string &name) { ++m_alike[application::foldedText(name)]; }
    void add(fs::path listed, std::string name, std::vector<application::AudioFileOnDisk> *files, std::size_t at)
    {
        m_entries.push_back({std::move(listed), std::move(name), files, at});
    }

    // Two names that differ only in how an accent is stored, or in case as
    // well, are listed alike and may open one entry (#477, #487): which of
    // them is meant cannot be told, and both keep the listed name.
    void correct(const std::string &folder, std::vector<PendingFolder> &folders) const
    {
        for (const Entry &entry : m_entries) {
            if (m_alike.at(application::foldedText(entry.name)) > 1) {
                continue;
            }
            const std::string stored = storedName(entry.listed, entry.name, true);
            if (stored == entry.name) {
                continue;
            }
            (entry.files ? (*entry.files)[entry.at].filePath : folders[entry.at].stored) = folder + "/" + stored;
        }
    }

private:
    struct Entry
    {
        fs::path listed;
        std::string name;
        std::vector<application::AudioFileOnDisk> *files;  // null: a folder
        std::size_t at;
    };
    std::map<std::string, int> m_alike;
    std::vector<Entry> m_entries;
};

// Whether a folder that listed nothing is one this user may not read. Not
// asked of the folder a file system keeps for its own repairs, nor on
// Windows, where the reader has said so already.
bool listsNothingBecauseDenied(const fs::path &directory)
{
#if defined(_WIN32)
    (void)directory;
    return false;
#else
    std::error_code ec;
    const fs::directory_iterator asked(directory, ec);
    return ec == std::errc::permission_denied && directory.filename() != "lost+found";
#endif
}

AudioFileWalkResult walkImpl(const std::string &root, const application::CancellationToken &cancel, LinkedRoot linkedRoot,
                             std::vector<application::AudioFileOnDisk> *playlists,
                             const std::vector<std::string> &alsoTaken, CloudEntries cloudEntries)
{
    AudioFileWalkResult result;
    if (root.empty()) {
        return result;
    }

    const fs::path rootPath = pathFromUtf8(root);
    std::error_code ec;
    if (linkedRoot == LinkedRoot::Refuse) {
        // DirectoryReader opens whatever it is handed, and a link as the
        // root is opened as the folder it points at: every file behind
        // it would be named as if it were on the stick (#179).
        const FolderKind kind = folderKind(rootPath, ec);
        if (ec || kind != FolderKind::RealFolder) {
            result.incomplete = true;
            result.rootIsLink = !ec && kind == FolderKind::Link;
            return result;
        }
    } else if (!fs::exists(rootPath, ec) || ec) {
        result.incomplete = true;
        return result;
    }

    // Explicit stack rather than recursion: a deep tree on a real stick
    // should cost heap, not call frames.
    std::vector<PendingFolder> pending;
    pending.push_back({rootPath, {}});
    const bool listedDecomposed = listsNamesDecomposed(rootPath);
    while (!pending.empty()) {
        cancel.throwIfCancelled();

        const PendingFolder folder = std::move(pending.back());
        const fs::path &directory = folder.listed;
        pending.pop_back();

        std::error_code openEc;
        DirectoryReader reader(directory, openEc);
        if (openEc) {
            result.incomplete = true;
            continue;
        }
        ++result.directoriesVisited;

        AccentedNames accented;
        fs::path child;
        std::error_code nextEc;
        bool listedNothing = true;
        while (reader.next(child, nextEc)) {
            listedNothing = false;
            cancel.throwIfCancelled();

            // The name, where the stick may store it otherwise.
            std::string accentedName;
            if (listedDecomposed) {
                accentedName = pathToUtf8(child.filename());
                if (hasAccent(accentedName)) {
                    accented.meet(accentedName);
                } else {
                    accentedName.clear();
                }
            }

            std::error_code statEc;
            // symlink_status, not status: a symlink must be identified as
            // one rather than followed to whatever it points at.
            const fs::file_status status = fs::symlink_status(child, statEc);
            if (statEc) {
                result.incomplete = true;
                continue;
            }
            if (fs::is_symlink(status)) {
                ++result.linksLeftOut;
                continue;  // never followed, only counted
            }
            if (fs::is_directory(status)) {
                // Asked again of folderKind(): on Windows a junction or a
                // cloud placeholder is a directory to some standard
                // libraries and not a symlink to any of them.
                std::error_code kindEc;
                FolderKind kind = folderKind(child, kindEc);
                if (kind == FolderKind::Link && cloudEntries == CloudEntries::List && !isSymlinkOrJunction(child, kindEc)
                    && !kindEc) {
                    kind = FolderKind::RealFolder;
                }
                if (kindEc) {
                    result.incomplete = true;
                } else if (kind == FolderKind::RealFolder) {
                    pending.push_back({child, folder.stored.empty() ? std::string()
                                                                    : folder.stored + "/" + pathToUtf8(child.filename())});
                    if (!accentedName.empty()) {
                        accented.add(child, accentedName, nullptr, pending.size() - 1);
                    }
                } else {
                    ++result.linksLeftOut;
                }
                continue;  // a link: never followed, only counted
            }
            if (!fs::is_regular_file(status)) {
                // Where MSVC's library puts a junction or an online folder.
                std::error_code otherEc;
                if (isLink(child, otherEc) && !otherEc) {
                    ++result.linksLeftOut;
                }
                continue;
            }
            // Asked again of the system: MinGW's library calls a file
            // symlink on Windows a regular file, and a file reached through
            // a link is not the stick's to offer.
            std::error_code linkEc;
            if ((cloudEntries == CloudEntries::List ? isSymlinkOrJunction(child, linkEc) : isLink(child, linkEc)) || linkEc) {
                if (linkEc) {
                    result.incomplete = true;
                } else {
                    ++result.linksLeftOut;
                }
                continue;
            }

            const std::string listedPath = pathToGenericUtf8(child);
            const std::string path =
                folder.stored.empty() ? listedPath : folder.stored + "/" + pathToUtf8(child.filename());
            const auto note = [&](std::vector<application::AudioFileOnDisk> &files) {
                if (!accentedName.empty()) {
                    accented.add(child, accentedName, &files, files.size() - 1);
                }
            };
            if (playlists && domain::playlistFormatOf(path)) {
                application::AudioFileOnDisk list;
                list.filePath = path;
                list.fileSizeBytes = application::fileSizeOnDisk(listedPath).value_or(0);
                playlists->push_back(std::move(list));
                note(*playlists);
                continue;
            }
            if (!isAudioExtension(path)
                && std::find(alsoTaken.begin(), alsoTaken.end(), lowerExtension(path)) == alsoTaken.end()) {
                continue;
            }

            application::AudioFileOnDisk file;
            file.filePath = path;
            // fs::file_size reports failure as (uintmax_t)-1, so a caller
            // adding it up without checking turns one bad file into a
            // nonsense total: fileSizeOnDisk() says nothing instead, and
            // that is 0 here.
            file.fileSizeBytes = application::fileSizeOnDisk(listedPath).value_or(0);
            result.files.push_back(std::move(file));
            note(result.files);
        }
        if (nextEc) {
            result.incomplete = true;
        } else if (listedNothing && listsNothingBecauseDenied(directory)) {
            ++result.foldersDenied;
        }
        if (listedDecomposed) {
            std::string stored = folder.stored.empty() ? pathToGenericUtf8(directory) : folder.stored;
            while (!stored.empty() && stored.back() == '/') {
                stored.pop_back();
            }
            accented.correct(stored, pending);
        }
    }

    return result;
}

}  // namespace

}  // namespace seabass::infrastructure::cleanup
