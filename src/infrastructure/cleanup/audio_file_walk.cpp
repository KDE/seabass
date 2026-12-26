// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "infrastructure/cleanup/audio_file_walk.hpp"

#include <algorithm>
#include <array>
#include <filesystem>
#include <vector>

#include "domain/playlist_file.hpp"
#include "infrastructure/long_paths.hpp"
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
                             std::vector<application::AudioFileOnDisk> *playlists);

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
    return walkImpl(root, cancel, linkedRoot, nullptr);
}

ImportFileWalkResult walkImportFiles(const std::string &root, const application::CancellationToken &cancel, LinkedRoot linkedRoot)
{
    ImportFileWalkResult out;
    out.tree = walkImpl(root, cancel, linkedRoot, &out.playlistFiles);
    return out;
}

namespace
{

AudioFileWalkResult walkImpl(const std::string &root, const application::CancellationToken &cancel, LinkedRoot linkedRoot,
                             std::vector<application::AudioFileOnDisk> *playlists)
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
    std::vector<fs::path> pending{rootPath};
    while (!pending.empty()) {
        cancel.throwIfCancelled();

        const fs::path directory = pending.back();
        pending.pop_back();

        std::error_code openEc;
        DirectoryReader reader(directory, openEc);
        if (openEc) {
            result.incomplete = true;
            continue;
        }
        ++result.directoriesVisited;

        fs::path child;
        std::error_code nextEc;
        while (reader.next(child, nextEc)) {
            cancel.throwIfCancelled();

            std::error_code statEc;
            // symlink_status, not status: a symlink must be identified as
            // one rather than followed to whatever it points at.
            const fs::file_status status = fs::symlink_status(child, statEc);
            if (statEc) {
                result.incomplete = true;
                continue;
            }
            if (fs::is_symlink(status)) {
                continue;  // never followed, never reported
            }
            if (fs::is_directory(status)) {
                // Asked again of folderKind(): on Windows a junction or a
                // cloud placeholder is a directory to some standard
                // libraries and not a symlink to any of them.
                std::error_code kindEc;
                const FolderKind kind = folderKind(child, kindEc);
                if (kindEc) {
                    result.incomplete = true;
                } else if (kind == FolderKind::RealFolder) {
                    pending.push_back(child);
                }
                continue;  // a link: never followed, never reported
            }
            if (!fs::is_regular_file(status)) {
                continue;
            }
            // Asked again of the system: MinGW's library calls a file
            // symlink on Windows a regular file, and a file reached through
            // a link is not the stick's to offer.
            std::error_code linkEc;
            if (isLink(child, linkEc) || linkEc) {
                if (linkEc) {
                    result.incomplete = true;
                }
                continue;
            }

            const std::string path = pathToGenericUtf8(child);
            if (playlists && domain::playlistFormatOf(path)) {
                application::AudioFileOnDisk list;
                list.filePath = path;
                list.fileSizeBytes = application::fileSizeOnDisk(path).value_or(0);
                playlists->push_back(std::move(list));
                continue;
            }
            if (!isAudioExtension(path)) {
                continue;
            }

            application::AudioFileOnDisk file;
            file.filePath = path;
            // fs::file_size reports failure as (uintmax_t)-1, so a caller
            // adding it up without checking turns one bad file into a
            // nonsense total: fileSizeOnDisk() says nothing instead, and
            // that is 0 here.
            file.fileSizeBytes = application::fileSizeOnDisk(path).value_or(0);
            result.files.push_back(std::move(file));
        }
        if (nextEc) {
            result.incomplete = true;
        }
    }

    return result;
}

}  // namespace

}  // namespace seabass::infrastructure::cleanup
