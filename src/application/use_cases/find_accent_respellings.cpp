// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "application/use_cases/find_accent_respellings.hpp"

#include <algorithm>
#include <filesystem>
#include <map>
#include <set>
#include <system_error>

#include "application/path_key.hpp"
#include "application/track_file_presence.hpp"
#include "domain/track_matching.hpp"
#include "infrastructure/long_paths.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"

namespace seabass::application
{

namespace
{

using Confidence = domain::MovedFileCandidate::Confidence;

// How many rows each library has under a path's key.
using RowsByKey = std::map<std::string, std::map<std::string, std::size_t>>;

void countRows(RowsByKey &counts, const std::string &format, const std::optional<std::vector<domain::Track>> &rows,
               const std::set<std::string> &keys)
{
    if (!rows) {
        return;
    }
    for (const domain::Track &row : *rows) {
        if (row.filePath.empty() || !row.streamingSource.empty()) {
            continue;
        }
        const std::string key = normalizedPathKey(row.filePath);
        if (keys.contains(key)) {
            ++counts[key][format];
        }
    }
}

constexpr const char *CheckTheStick = "Check the stick for errors on a computer, then check the library again.";

// Letter case and how an accent is stored aside.
bool sameWords(const std::string &a, const std::string &b)
{
    return normalizedPathKey(a) == normalizedPathKey(b);
}

// The size agrees. It would too where the track's own file is gone and the one
// there is another song of that name, so the file's own tags are asked.
void compareTags(domain::MovedFileCandidate &candidate, const std::vector<domain::Track> &rows)
{
    const domain::Track &file = candidate.file;
    if (file.title.empty()) {
        candidate.reason = "the same name and size, but the file has no title of its own to compare";
        return;
    }
    for (const domain::Track &row : rows) {
        if (row.title.empty()) {
            candidate.reason = "the same name and size, but the library has no title to compare";
            return;
        }
        if (!sameWords(row.title, file.title)
            || (!row.artist.empty() && !file.artist.empty() && !sameWords(row.artist, file.artist))) {
            candidate.reason = "the same name and size, but the file has another title or artist";
            return;
        }
    }
    candidate.confidence = Confidence::High;
    candidate.reason = "the same name, size and title";
}

void judge(AccentRespelling &one, const std::vector<std::string> &files, const std::map<std::string, std::size_t> &rowsInAll,
           const std::set<std::string> &rightNames, const TagsOf &tagsOf)
{
    if (files.size() > 1) {
        one.whyNot = "more than one file on the stick has this name, each with an accented letter written another way";
        one.whatNext = "Find out on a computer which one is this track, and give the other another name. Then check the "
                       "library again.";
        return;
    }
    if (one.finding.rows.empty()) {
        one.onlyDeviceLibrary = true;
        one.whyNot = "DeviceLibrary can't store another path for a track that is in it";
        one.whatNext = std::string(rightNames.contains(files.front())
                                       ? "Another library on the stick has the right name, and a player that uses that one finds "
                                         "the file. "
                                       : "")
            + "A player that only reads DeviceLibrary may not find it. Load the track there once to see: if it plays, "
              "there is nothing to do.";
        return;
    }
    if (one.finding.severalFiles()) {
        one.whyNot = "a library has two tracks here whose names differ only in how an accent is stored";
        one.whatNext = "A player may find neither. Load both once to see which one plays, and use that one in your playlists.";
        return;
    }
    std::map<std::string, std::size_t> ours;
    for (const domain::Track &row : one.finding.rows) {
        ++ours[row.format];
    }
    for (const auto &[format, count] : ours) {
        const auto all = rowsInAll.find(format);
        if (all == rowsInAll.end() || all->second != count) {
            one.whyNot = "a library has another entry for this file";
            one.whatNext = "The other entry has the right name. Use that one in your playlists.";
            return;
        }
    }
    const std::filesystem::path path = pathFromUtf8(files.front());
    std::error_code ec;
    std::uintmax_t size = std::filesystem::file_size(infrastructure::longPathSafe(path), ec);
    if (ec) {
        // The row's own name opens it where the stored one is only another
        // spelling of it (storedAccentForm()).
        std::error_code own;
        const auto its = std::filesystem::file_size(infrastructure::longPathSafe(pathFromUtf8(one.finding.expectedPath)), own);
        if (!own) {
            size = its;
            ec.clear();
        }
    }
    if (ec) {
        one.whyNot = "the file could not be looked at: " + ec.message();
        one.whatNext = CheckTheStick;
        return;
    }
    domain::MovedFileCandidate candidate;
    candidate.file.format = "disk";
    candidate.file.isUnreferenced = true;
    candidate.file.sourceId = files.front();
    candidate.file.filePath = files.front();
    candidate.file.filename = pathToUtf8(path.filename());
    candidate.file.fileSizeBytes = size;
    if (const auto tags = tagsOf(files.front())) {
        candidate.file.title = tags->title;
        candidate.file.artist = tags->artist;
    }
    const auto &rows = one.finding.rows;
    if (std::all_of(rows.begin(), rows.end(), [&](const domain::Track &row) { return row.catalogFileBytes == size; })) {
        compareTags(candidate, rows);
    } else if (std::any_of(rows.begin(), rows.end(), [&](const domain::Track &row) {
                   return row.catalogFileBytes > 0 && row.catalogFileBytes != size;
               })) {
        candidate.reason = "the same name, but the library stores another size";
    } else {
        candidate.reason = "the same name, but the library stores no size to compare";
    }
    one.finding.candidates.push_back(std::move(candidate));
}

// Accents stored as a sign after their letter: U+0300 to U+036F.
std::size_t separateAccents(const std::string &text)
{
    std::size_t count = 0;
    for (std::size_t i = 0; i + 1 < text.size(); ++i) {
        const auto c = static_cast<unsigned char>(text[i]);
        const auto next = static_cast<unsigned char>(text[i + 1]);
        count += c == 0xCC || (c == 0xCD && next < 0xB0) ? 1 : 0;
    }
    return count;
}

}  // namespace

std::string howNamesDiffer(const std::string &inLibrary, const std::string &onStick)
{
    std::string said;
    if (domain::accentsWrittenOtherwise(inLibrary, onStick)) {
        const std::size_t library = separateAccents(inLibrary);
        const std::size_t stick = separateAccents(onStick);
        said = library > stick ? "The library stores a letter and its accent as two signs, the stick as one."
            : library < stick  ? "The library stores a letter and its accent as one sign, the stick as two."
                               : "The library and the stick store a letter and its accent in different ways.";
    }
    if (composedPathSpelling(inLibrary) != composedPathSpelling(onStick)) {
        said += std::string(said.empty() ? "" : " ") + "A letter is a capital in one name and not in the other.";
    }
    return said;
}

std::vector<AccentRespelling> findAccentRespellings(const std::vector<domain::Track> &rows,
                                                    const CatalogTracks &catalogs, const std::string &stickRoot,
                                                    const TagsOf &tagsOf)
{
    std::vector<AccentRespelling> found;
    std::vector<std::vector<std::string>> files;  // of each of `found`
    std::map<std::string, std::size_t> byKey;
    std::set<std::string> keys;
    std::set<std::string> untold;  // a folder of it could not be read
    infrastructure::paths::FolderNames folders;
    for (const domain::Track &row : rows) {
        if (row.filePath.empty() || !row.streamingSource.empty()) {
            continue;
        }
        const std::string key = normalizedPathKey(row.filePath);
        const infrastructure::Presence presence = trackFilePresence(row);
        if (presence != infrastructure::Presence::NotThere && presence != infrastructure::Presence::There) {
            continue;
        }
        // There: a Mac opens a file by either form, and other computers and
        // players only by the stored one.
        auto others = presence == infrastructure::Presence::There
            ? infrastructure::paths::storedAccentForm(row.filePath, stickRoot, folders)
            : infrastructure::paths::otherAccentForms(row.filePath, stickRoot, folders);
        if (presence == infrastructure::Presence::NotThere) {
            for (std::string &file : others.files) {
                // Named as its folder lists it, which on a Mac may not be how
                // it is stored.
                const auto stored = infrastructure::paths::storedAccentForm(file, stickRoot, folders);
                others.cannotTell = others.cannotTell || stored.cannotTell;
                if (!stored.files.empty()) {
                    file = stored.files.front();
                }
            }
        }
        if (others.files.empty()) {
            continue;
        }
        if (others.cannotTell) {
            untold.insert(key);
        }
        const auto [at, isNew] = byKey.try_emplace(key, found.size());
        if (isNew) {
            found.emplace_back();
            found.back().finding.expectedPath = row.filePath;
            files.emplace_back();
            keys.insert(key);
        }
        AccentRespelling &one = found[at->second];
        (row.format == "rekordbox" ? one.staying : one.finding.rows).push_back(row);
        for (std::string &file : others.files) {
            std::vector<std::string> &known = files[at->second];
            if (std::find(known.begin(), known.end(), file) == known.end()) {
                known.push_back(std::move(file));
            }
        }
    }
    if (found.empty()) {
        return found;
    }

    RowsByKey counts;
    countRows(counts, "rekordbox", catalogs.rekordbox, keys);
    countRows(counts, "engine", catalogs.engine, keys);
    countRows(counts, "onelibrary", catalogs.oneLibrary, keys);
    std::set<std::string> rightNames;  // as OneLibrary or Engine has them
    for (const auto *catalog : {&catalogs.oneLibrary, &catalogs.engine}) {
        if (*catalog) {
            for (const domain::Track &row : **catalog) {
                rightNames.insert(row.filePath);
            }
        }
    }
    const auto unread = catalogs.unreadPaths();
    for (std::size_t i = 0; i < found.size(); ++i) {
        if (!unread.empty()) {
            // A row whose path could not be read may be another one of it.
            found[i].whyNot = unreadPathProblem(unread) + ", so it can't be told whether the library has another entry "
                                                          "for this file";
            found[i].whatNext = CheckTheStick;
            continue;
        }
        const std::string key = normalizedPathKey(found[i].finding.expectedPath);
        if (untold.contains(key)) {
            found[i].whyNot = "a folder on the way could not be read, so there may be another file of this name";
            found[i].whatNext = CheckTheStick;
            continue;
        }
        judge(found[i], files[i], counts[key], rightNames, tagsOf);
    }
    return found;
}

}  // namespace seabass::application
