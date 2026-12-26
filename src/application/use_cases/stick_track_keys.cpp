// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "application/use_cases/stick_track_keys.hpp"

#include <algorithm>
#include <cstddef>
#include <exception>
#include <map>
#include <optional>
#include <unordered_set>
#include <utility>

#include "application/path_key.hpp"
#include "application/use_cases/collapse_catalog_rows.hpp"
#include "domain/track_matching.hpp"
#include "infrastructure/paths/presence.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"

namespace seabass::application
{

namespace
{

struct Spellings
{
    std::vector<std::string> library;
    std::vector<std::string> recordOnly;
    std::vector<std::string> recordedToo;  // those of the library's the record has
};

bool opens(const std::string &file)
{
    try {
        return infrastructure::lookAt(pathFromUtf8(file)).isFile();
    } catch (const std::exception &) {
        return false;
    }
}

struct RecordedTrack
{
    std::vector<std::string> paths;
    bool listed = false;  // a library has it
};

// The tracks the record has under one key, where the forms of an accent say
// they are several, each with the libraries' spellings of it. None where two
// of them open, which are then one file; nor where a library has a form that
// the record lacks.
std::vector<RecordedTrack> tracksOfRecord(const Spellings &spellings,
                                          const std::function<std::string(const std::string &)> &onStick)
{
    std::vector<RecordedTrack> tracks;
    const auto trackOf = [&tracks](const std::string &path) {
        return std::find_if(tracks.begin(), tracks.end(), [&path](const RecordedTrack &track) {
            return !domain::accentsWrittenOtherwise(track.paths.front(), path);
        });
    };
    for (const auto *recorded : {&spellings.recordedToo, &spellings.recordOnly}) {
        for (const std::string &path : *recorded) {
            if (const auto track = trackOf(path); track != tracks.end()) {
                track->paths.push_back(path);
            } else {
                tracks.push_back(RecordedTrack{{path}, false});
            }
        }
    }
    if (tracks.size() < 2) {
        return {};
    }
    const auto there = std::count_if(tracks.begin(), tracks.end(), [&onStick](const RecordedTrack &track) {
        return std::any_of(track.paths.begin(), track.paths.end(),
                           [&onStick](const std::string &path) { return opens(onStick(path)); });
    });
    if (there > 1) {
        return {};
    }
    for (const std::string &path : spellings.library) {
        const auto track = trackOf(path);
        if (track == tracks.end()) {
            return {};
        }
        track->paths.push_back(path);
        track->listed = true;
    }
    return tracks;
}

}  // namespace

StickTrackKeys::StickTrackKeys(const std::string &stickRoot, const std::vector<std::string> &library,
                               const std::vector<std::string> &recorded)
{
    std::map<std::string, Spellings> byKey;
    std::unordered_set<std::string> seen;
    for (const std::string &path : library) {
        if (!path.empty() && seen.insert(path).second) {
            byKey[normalizedPathKey(path)].library.push_back(path);
        }
    }
    std::unordered_set<std::string> seenRecorded;
    std::vector<std::string> inBoth;
    for (const std::string &path : recorded) {
        if (path.empty() || !seenRecorded.insert(path).second) {
            continue;
        }
        if (seen.count(path)) {
            inBoth.push_back(path);
        } else if (const auto it = byKey.find(normalizedPathKey(path)); it != byKey.end()) {
            it->second.recordOnly.push_back(path);
        }
    }
    std::erase_if(byKey, [](const auto &entry) {
        return entry.first.empty() || entry.second.library.size() + entry.second.recordOnly.size() < 2;
    });
    if (byKey.empty()) {
        return;
    }
    for (const std::string &path : inBoth) {
        if (const auto it = byKey.find(normalizedPathKey(path)); it != byKey.end()) {
            it->second.recordedToo.push_back(path);
        }
    }

    infrastructure::paths::FolderNames folders;
    const SameFile sameFile = [&folders](const std::string &a, const std::string &b) {
        return infrastructure::paths::sameFileOnStick(a, b, folders);
    };
    const SameFile rowOf = [&folders](const std::string &a, const std::string &b) {
        return infrastructure::paths::isRowOfFile(a, b, folders);
    };
    const auto onStick = [root = pathFromUtf8(stickRoot)](const std::string &path) {
        return pathToUtf8(root / pathFromUtf8(path));
    };

    for (const auto &[key, spellings] : byKey) {
        std::vector<std::string> files;
        for (const std::string &path : spellings.library) {
            files.push_back(onStick(path));
        }
        const std::vector<SpelledFile> told =
            files.size() > 1 ? tellFilesApart(files, sameFile, rowOf) : std::vector<SpelledFile>(1);
        const auto cannotTell = [&, &key = key] {
            m_unsure.insert(key);
            // Also in a folder that can be listed: else that is why.
            if (std::all_of(files.begin(), files.end(), [&folders](const std::string &file) {
                    return opens(file) && folders.of(pathFromUtf8(file).parent_path()).has_value();
                })) {
                m_allThere.insert(key);
            }
        };
        if (std::any_of(told.begin(), told.end(), [](const SpelledFile &s) { return s.unsure; })) {
            cannotTell();
            continue;
        }
        // Each file's spellings, and the one of them that opens it.
        std::map<std::size_t, std::vector<std::string>> byFile;
        std::map<std::size_t, std::string> openedBy;
        for (std::size_t i = 0; i < told.size(); ++i) {
            byFile[told[i].file].push_back(spellings.library[i]);
            if (!told[i].missing) {
                openedBy.emplace(told[i].file, files[i]);
            }
        }
        // A disk folding case opens a third spelling as one of two files
        // without saying which: one file only where the folder has no other.
        bool mayBeAnother = false;
        for (std::size_t i = 0; i < told.size(); ++i) {
            const std::string &opened = openedBy.at(told[i].file);
            mayBeAnother = mayBeAnother || (files[i] != opened && rowOf(files[i], opened) != std::optional<bool>(true));
        }
        if (mayBeAnother) {
            cannotTell();
            continue;
        }
        if (byFile.size() == 1) {
            const std::vector<RecordedTrack> tracks = tracksOfRecord(spellings, onStick);
            const auto listed = std::count_if(tracks.begin(), tracks.end(), [](const RecordedTrack &t) { return t.listed; });
            for (const RecordedTrack &track : tracks) {
                const std::string &own = *std::min_element(track.paths.begin(), track.paths.end());
                for (const std::string &path : track.paths) {
                    m_ownKeys[path] = own;
                }
                if (listed > 1 && track.listed) {
                    m_recordedApart.emplace(own, key);
                }
            }
            if (!tracks.empty()) {
                continue;
            }
        }
        const auto keyOfFile = [&byFile](std::size_t file) {
            const auto &paths = byFile.at(file);
            return *std::min_element(paths.begin(), paths.end());
        };
        bool apart = byFile.size() > 1;
        std::vector<std::string> recordedAlike;  // the record's spellings of the libraries' one file
        for (const std::string &path : spellings.recordOnly) {
            const std::string file = onStick(path);
            std::vector<std::size_t> isOf;
            bool notTold = false;
            for (const auto &[index, opened] : openedBy) {
                const std::optional<bool> same = rowOf(file, opened);
                notTold = notTold || !same;
                if (same == std::optional<bool>(true)) {
                    isOf.push_back(index);
                }
            }
            if (byFile.size() > 1) {
                // Its file's key, or one of its own: the record then has
                // nothing to say about the others.
                m_ownKeys[path] = !notTold && isOf.size() == 1 ? keyOfFile(isOf.front()) : path;
                continue;
            }
            if (!notTold && isOf.empty()) {
                m_ownKeys[path] = path;
                apart = true;
                continue;
            }
            // One track. But where the recorded file is gone and the one
            // there writes its accent otherwise, that may have been another.
            const std::string &there = openedBy.begin()->second;
            const bool maybeAnother =
                notTold || (domain::accentsWrittenOtherwise(file, there) && !opens(file) && opens(there));
            if (!maybeAnother) {
                recordedAlike.push_back(path);
            } else if (spellings.recordedToo.empty()) {
                m_recordUnsure.insert(key);
            } else {
                // The libraries' one has a record of its own.
                m_ownKeys[path] = path;
                apart = true;
            }
        }
        if (!apart) {
            continue;
        }
        for (const auto &[index, paths] : byFile) {
            for (const std::string &path : paths) {
                m_ownKeys[path] = keyOfFile(index);
            }
        }
        for (const std::string &path : recordedAlike) {
            m_ownKeys[path] = keyOfFile(byFile.begin()->first);
        }
    }
}

std::string StickTrackKeys::keyOf(const std::string &stickRelativePath) const
{
    if (stickRelativePath.empty()) {
        return {};
    }
    if (!m_ownKeys.empty()) {
        if (const auto it = m_ownKeys.find(stickRelativePath); it != m_ownKeys.end()) {
            return it->second;
        }
    }
    return normalizedPathKey(stickRelativePath);
}

bool StickTrackKeys::unsureAndAllThere(const std::string &path) const
{
    return !m_allThere.empty() && m_allThere.contains(normalizedPathKey(path));
}

bool StickTrackKeys::twoFiles(const std::string &a, const std::string &b) const
{
    return !m_ownKeys.empty() && keyOf(a) != keyOf(b) && normalizedPathKey(a) == normalizedPathKey(b);
}

std::set<std::string> keysOfTwoTracks(const std::string &stickRoot, const std::vector<std::vector<std::string>> &libraries,
                                      const StickTrackKeys &keys)
{
    // As a save asks it (#479): AskWhoseRow learns them, library by library.
    infrastructure::paths::AskWhoseRow ask;
    const auto root = pathFromUtf8(stickRoot);
    std::map<std::string, std::string> pathOf;  // the stick-relative path, by what ofTwoTracks holds
    for (const std::vector<std::string> &library : libraries) {
        std::vector<std::string> files;
        for (const std::string &path : library) {
            // Plain names first: only an accent makes two of one (N1).
            if (path.empty() || std::none_of(path.begin(), path.end(),
                                             [](char c) { return static_cast<unsigned char>(c) >= 0x80; })) {
                continue;
            }
            try {
                const std::filesystem::path file = (root / pathFromUtf8(path)).lexically_normal();
                files.push_back(pathToUtf8(file));
                pathOf.emplace(pathToGenericUtf8(file), path);
            } catch (const std::exception &) {
                // Not UTF-8: no accent to tell apart.
            }
        }
        infrastructure::paths::learnTwoTracks(files, ask);
    }
    std::set<std::string> out;
    for (const std::string &file : ask.ofTwoTracks) {
        if (const auto it = pathOf.find(file); it != pathOf.end()) {
            out.insert(keys.keyOf(it->second));
        }
    }
    return out;
}

std::function<std::string(const std::string &)> trackKeyFunction(std::shared_ptr<const StickTrackKeys> keys)
{
    return [keys = std::move(keys)](const std::string &stickRelativePath) {
        return keys ? keys->keyOf(stickRelativePath) : StickTrackKeys().keyOf(stickRelativePath);
    };
}

}  // namespace seabass::application
