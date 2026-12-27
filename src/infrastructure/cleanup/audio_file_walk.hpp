// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <string>
#include <vector>

#include "application/ports/cancellation_token.hpp"
#include "application/use_cases/find_unreferenced_files.hpp"

namespace seabass::infrastructure::cleanup
{

// True for the file extensions this project is willing to treat as audio.
// Case-insensitive.
//
// Deliberately a closed list rather than "anything that is not obviously
// something else". Everything this list admits becomes a candidate for
// deletion, so a wrong "yes" is dangerous while a wrong "no" only means
// a stray file goes unnoticed and stays on the stick. When in doubt, say
// no.
bool isAudioExtension(const std::string &path);

// Every audio file at or under `root`, walked with DirectoryReader
// rather than fs::recursive_directory_iterator.
//
// That is not a style preference. On Windows, directory_iterator handed
// a \\?\ path does not fail -- it silently enumerates the process's
// working directory and reports success, so a walk built on it can miss
// whole subtrees while looking like it worked. This walk feeds a
// deletion decision, and a subtree silently missing from it means files
// that ARE referenced never appear in the referenced set. See
// infrastructure/long_paths.hpp for the full account.
//
// Symlinks are neither followed nor reported: a link's target can sit
// outside the tree, and nothing here should ever offer to delete
// something it reached by leaving the stick. That holds for `root`
// itself too unless the caller passes LinkedRoot::Follow: a root that
// is a link (or on Windows a junction) is not walked, and the result
// says so in `rootIsLink` (#179).
//
// Files are named as the stick stores them, folders below `root` too: a Mac
// lists an accented name on FAT32 and exFAT decomposed while the stick holds
// it composed (#489, paths/stored_name.hpp), and callers write these names
// into libraries. Two names in one folder that a Mac lists alike keep the
// listed name (#477).
//
// Unreadable entries are skipped rather than aborting the walk -- one
// bad directory on a real stick should not lose the other 2000 files --
// but see `incomplete` on the result, which callers must respect.
struct AudioFileWalkResult
{
    std::vector<application::AudioFileOnDisk> files;

    // True when at least one directory could not be read, so the file
    // list is a subset of what is actually on the stick.
    //
    // This is a reporting problem, not a safety one, and it is worth
    // being precise about which: a file the walk never saw simply never
    // becomes a deletion candidate, so an incomplete walk can only ever
    // propose *fewer* deletions than a complete one. What it must not do
    // is present its total as the whole truth -- "632 files, 8.66 GB
    // reclaimable" is a claim about the stick, and a caller that shows
    // it without saying part of the stick was unreadable is lying by
    // omission. Surface it; do not refuse to act on it.
    bool incomplete = false;

    // The root is a link to a folder somewhere else and was not walked
    // (LinkedRoot::Refuse). Set together with `incomplete`, kept apart
    // so a caller can say why.
    bool rootIsLink = false;

    std::size_t directoriesVisited = 0;

    // Links below the root that were passed over, and with
    // CloudEntries::LeaveOut on Windows what a cloud service marks as its
    // own: for a caller that says what its list lacks.
    std::size_t linksLeftOut = 0;

    // Folders this user may not read. On Linux and macOS DirectoryReader
    // lists such a folder as an empty one, and `incomplete` stays off for
    // it, as it always has; Windows refuses it and sets `incomplete`.
    std::size_t foldersDenied = 0;
};

// Refuse for anything whose results may be deleted. Follow only for a
// walk that reads, such as the folders a user offers for import: a link
// there is the user's own choice of where the music is.
enum class LinkedRoot
{
    Refuse,
    Follow,
};

// What OneDrive and the like keep, which Windows marks as it marks a link
// (FolderKind). List only for a walk that reads: the files are named, not
// opened, so nothing is downloaded. Links stay left out either way.
enum class CloudEntries
{
    LeaveOut,
    List,
};

AudioFileWalkResult walkAudioFiles(const std::string &root, const application::CancellationToken &cancel,
                                   LinkedRoot linkedRoot = LinkedRoot::Refuse);

// The import's walk: the same walk (same link rules, same incomplete flag),
// with a second list of the playlist files (m3u, m3u8, pls, xspf by
// extension) it met. Nothing is read from them here.
struct ImportFileWalkResult
{
    AudioFileWalkResult tree;  // the audio files and the walk's flags
    std::vector<application::AudioFileOnDisk> playlistFiles;
};

// `alsoTaken` are further extensions (lower case, with the dot) this one
// caller lists as audio. For a list that is only read, never one whose
// files may be deleted: isAudioExtension() stays closed.
ImportFileWalkResult walkImportFiles(const std::string &root, const application::CancellationToken &cancel,
                                     LinkedRoot linkedRoot = LinkedRoot::Refuse,
                                     const std::vector<std::string> &alsoTaken = {},
                                     CloudEntries cloudEntries = CloudEntries::LeaveOut);

}  // namespace seabass::infrastructure::cleanup
