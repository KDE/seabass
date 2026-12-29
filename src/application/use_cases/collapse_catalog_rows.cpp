// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include "application/use_cases/collapse_catalog_rows.hpp"

#include <algorithm>
#include <limits>
#include <map>
#include <utility>

#include "application/path_key.hpp"
#include "domain/local_restore.hpp"
#include "infrastructure/paths/presence.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/pdb_lookup.hpp"

namespace seabass::application
{

namespace
{

void fillGapsFrom(domain::Track &into, const domain::Track &from)
{
    if (into.bitrate <= 0) {
        into.bitrate = from.bitrate;
    }
    if (into.durationSeconds <= 0.0) {
        into.durationSeconds = from.durationSeconds;
    }
    if (into.fileSizeBytes == 0) {
        into.fileSizeBytes = from.fileSizeBytes;
    }
    if (into.bpm <= 0.0) {
        into.bpm = from.bpm;
    }
    if (into.key.empty()) {
        into.key = from.key;
    }
    if (into.artworkPath.empty()) {
        into.artworkPath = from.artworkPath;
        into.artworkByNumber = from.artworkByNumber;
    }
    if (into.title.empty()) {
        into.title = from.title;
    }
    if (into.artist.empty()) {
        into.artist = from.artist;
    }
    if (into.album.empty()) {
        into.album = from.album;
    }
    if (into.albumArtist.empty()) {
        into.albumArtist = from.albumArtist;
    }
    if (into.genre.empty()) {
        into.genre = from.genre;
    }
    // One row's genre unread is the file's (#368): a genre another row
    // gives the folded track does not make it read.
    into.genreUnread = into.genreUnread || from.genreUnread;
    domain::foldMyTags(into.myTags, from.myTags);
    into.namesUnread = into.namesUnread || from.namesUnread;
    into.keyUnread = into.keyUnread || from.keyUnread;
    // So are a comment and a cover one row could not read (#508).
    into.commentUnread = into.commentUnread || from.commentUnread;
    into.artworkUnread = into.artworkUnread || from.artworkUnread;
    into.artworkElsewhere = into.artworkElsewhere || from.artworkElsewhere;
    if (!into.rating.has_value()) {
        into.rating = from.rating;
    }
    if (into.comment.empty()) {
        into.comment = from.comment;
    }
    if (!into.playCount.has_value()) {
        into.playCount = from.playCount;
    }
    if (!into.lastPlayedAt.has_value()) {
        into.lastPlayedAt = from.lastPlayedAt;
    }
    into.cues = domain::LocalRestorePlanner::mergeCues(into.cues, from.cues);
    // One row's unread cues are the file's: removing it loses them (#263).
    into.cuesDamaged = into.cuesDamaged || from.cuesDamaged;
    into.cueFileMissing = into.cueFileMissing || from.cueFileMissing;
    // A .DAT list only from a row naming the analysis file the folded
    // track names (the first row's): another file's list would compare
    // the wrong .DAT at a restore (#377).
    if (!into.datCues && from.datCues && samePath(from.datCuesFile, into.analysisFile)) {
        into.datCues = from.datCues;
        into.datCuesFile = from.datCuesFile;
    }

    // Playlist membership is the union by name, first position kept.
    // A file is in a playlist if any format says so: the formats are
    // meant to carry the same playlists, so a membership only one of
    // them records is one the others are missing, not one that only
    // half-counts. This is what lets a playlist-scoped cleanup see a
    // file whose membership happens to be recorded in the format it is
    // not currently reading. Where two formats disagree about the
    // position within a playlist, the first wins, like every other field
    // here -- and that disagreement is divergence for synchronization to
    // settle, not something to average.
    // A collapsed row's playlistId may come from any format and is not comparable across formats.
    // Two playlists that read the same stay two (#324).
    for (const auto &membership : from.playlists) {
        const auto known = std::find_if(into.playlists.begin(), into.playlists.end(),
                                        [&membership](const domain::PlaylistMembership &existing) {
                                            return existing.name == membership.name  // path-ok: with the titles, below
                                                && (existing.titles == membership.titles || existing.titles.empty()
                                                    || membership.titles.empty());
                                        });
        if (known == into.playlists.end()) {
            into.playlists.push_back(membership);
        } else if (known->titles.empty()) {
            known->titles = membership.titles;
        }
    }
}

SameFile orAskTheStick(const SameFile &same, infrastructure::paths::FolderNames &folders)
{
    if (same) {
        return same;
    }
    return [&folders](const std::string &a, const std::string &b) {
        return infrastructure::paths::sameFileOnStick(a, b, folders);
    };
}

std::size_t alikeAt(const std::vector<std::string> &spellings, const std::string &path)
{
    const auto found = std::find_if(spellings.begin(), spellings.end(), [&path](const std::string &spelling) {
        return infrastructure::paths::spelledAlike(spelling, path);
    });
    return static_cast<std::size_t>(found - spellings.begin());
}

}  // namespace

std::vector<SpelledFile> tellFilesApart(const std::vector<std::string> &spellings, const SameFile &sameFile, const SameFile &rowOf)
{
    std::vector<SpelledFile> told(spellings.size());
    std::vector<std::vector<std::size_t>> opening;  // the spellings of each file that opens
    std::vector<std::size_t> opensNothing;
    bool unlooked = false;
    std::size_t files = 0;
    for (std::size_t i = 0; i < spellings.size(); ++i) {
        infrastructure::Looked looked;
        try {
            looked = infrastructure::lookAt(pathFromUtf8(spellings[i]));
        } catch (const std::exception &) {
            looked.presence = infrastructure::Presence::CannotTell;
        }
        if (looked.notThere()) {
            opensNothing.push_back(i);
            continue;
        }
        if (looked.cannotTell()) {
            told[i] = {files++, true};
            unlooked = true;
            continue;
        }
        bool unsure = false;
        std::vector<std::vector<std::size_t> *> taken;  // the files a spelling of which is this one
        bool apart = false;  // and another spelling of such a file is not
        for (std::vector<std::size_t> &file : opening) {
            bool yes = false;
            bool no = false;
            for (const std::size_t other : file) {
                const auto answer = sameFile(spellings[other], spellings[i]);
                yes = yes || answer == std::optional<bool>(true);
                no = no || answer == std::optional<bool>(false);
                if (!answer && other == file.front()) {
                    unsure = true;
                    told[other].unsure = true;
                }
            }
            if (yes) {
                taken.push_back(&file);
                apart = apart || no;
            }
        }
        if (taken.size() == 1 && !apart) {
            told[i] = {told[taken.front()->front()].file, unsure};
            taken.front()->push_back(i);
        } else {
            for (const std::vector<std::size_t> *file : taken) {
                told[file->front()].unsure = true;
            }
            told[i] = {files++, unsure || !taken.empty()};
            opening.push_back({i});
        }
    }
    // A spelling that opens nothing is no second file to take a row from: it
    // goes with the only file there is, or with the others that open nothing.
    // Beside two files, which one it means is not known. A second file may
    // be there that no spelling names: `rowOf` looks for one.
    if (opensNothing.empty()) {
        return told;
    }
    const bool oneAtMost = opening.size() <= 1 && !unlooked;
    const std::size_t with = opening.empty() ? opensNothing.front() : opening.front().front();
    const std::size_t shared = opening.empty() ? files++ : told[with].file;
    for (const std::size_t i : opensNothing) {
        std::optional<bool> same;
        if (oneAtMost) {
            same = rowOf && i != with ? rowOf(spellings[i], spellings[with]) : std::optional<bool>(true);
        }
        if (same == std::optional<bool>(true)) {
            told[i] = {shared, false, !opening.empty()};
        } else {
            told[i] = {files++, !same.has_value()};
        }
    }
    return told;
}

std::optional<std::size_t> spellingNamed(const std::vector<std::string> &spellings, const std::string &path,
                                         const SameFile &same)
{
    if (spellings.size() == 1) {
        return 0;
    }
    if (const std::size_t alike = alikeAt(spellings, path); alike < spellings.size()) {
        return alike;
    }
    infrastructure::paths::FolderNames folders;
    const SameFile sameFile = orAskTheStick(same, folders);
    std::optional<std::size_t> named;
    for (std::size_t i = 0; i < spellings.size(); ++i) {
        if (sameFile(spellings[i], path) == std::optional<bool>(true)) {
            if (named) {
                return std::nullopt;
            }
            named = i;
        }
    }
    return named;
}

std::vector<domain::Track> withoutOneLibraryAnnotations(std::vector<domain::Track> rows)
{
    for (auto &row : rows) {
        if (row.format == "onelibrary") {
            row.rating.reset();
            row.comment.clear();
        }
    }
    return rows;
}

void restoreOneLibraryRowAnnotations(std::vector<domain::Track> &files,
                                     const std::vector<domain::Track> &rowsAsRead)
{
    std::map<std::string, domain::TrackAnnotation> asRead;
    for (const domain::Track &row : rowsAsRead) {
        if (row.format == "onelibrary") {
            asRead[row.sourceId] = {row.rating, row.comment};
        }
    }
    if (asRead.empty()) {
        return;
    }
    for (domain::Track &file : files) {
        for (domain::CatalogRowRef &ref : file.catalogRows) {
            if (ref.format != "onelibrary") {
                continue;
            }
            if (const auto found = asRead.find(ref.sourceId); found != asRead.end()) {
                ref.annotation = found->second;
            }
        }
    }
}

std::vector<domain::Track> collapseCatalogRows(const std::vector<domain::Track> &rows, const SameFile &same)
{
    // The rows of one path key, and where each of its files went.
    struct Keyed
    {
        std::vector<std::string> spellings;
        std::vector<SpelledFile> told;
        std::vector<std::size_t> at;  // index into files, per file of the key
    };
    constexpr std::size_t none = std::numeric_limits<std::size_t>::max();
    std::vector<Keyed> keyed;
    std::map<std::string, std::size_t> byPath;  // path key -> index into keyed
    std::vector<std::size_t> keyOf(rows.size(), none);
    for (std::size_t i = 0; i < rows.size(); ++i) {
        // No path, or a streaming row whose path names a cache on
        // another machine: nothing to establish sameness with, so it
        // stands alone rather than being folded into anything.
        if (!rows[i].streamingSource.empty()) {
            continue;
        }
        const std::string key = normalizedPathKey(rows[i].filePath);
        if (key.empty()) {
            continue;
        }
        const auto [it, inserted] = byPath.emplace(key, keyed.size());
        if (inserted) {
            keyed.emplace_back();
        }
        keyOf[i] = it->second;
        std::vector<std::string> &seen = keyed[it->second].spellings;
        if (alikeAt(seen, rows[i].filePath) == seen.size()) {
            seen.push_back(rows[i].filePath);
        }
    }
    // The stick is asked only where a key is spelled more than one way.
    infrastructure::paths::FolderNames folders;
    const SameFile sameFile = orAskTheStick(same, folders);
    for (Keyed &group : keyed) {
        if (group.spellings.size() > 1) {
            group.told = tellFilesApart(group.spellings, sameFile);
        }
    }

    std::vector<domain::Track> files;
    files.reserve(rows.size());

    for (std::size_t i = 0; i < rows.size(); ++i) {
        const domain::Track &row = rows[i];
        if (keyOf[i] == none) {
            files.push_back(row);
            continue;
        }

        Keyed &group = keyed[keyOf[i]];
        SpelledFile spelled;
        if (!group.told.empty()) {
            spelled = group.told[alikeAt(group.spellings, row.filePath)];
        }
        if (group.at.size() <= spelled.file) {
            group.at.resize(spelled.file + 1, none);
        }
        if (group.at[spelled.file] == none) {
            group.at[spelled.file] = files.size();
            files.push_back(row);
            files.back().catalogRows.push_back({row.format, row.sourceId, row.cues, row.analysisFile, row.bpm,
                                             row.cueTimelineShiftMs, row.cuesDamaged, row.cueRateUnverified,
                                             {row.rating, row.comment}, row.key, row.artworkPath, row.genre, row.myTags});
            files.back().spellingUnsure = spelled.unsure;
            files.back().spellingMissing = spelled.missing;
            continue;
        }
        domain::Track &existing = files[group.at[spelled.file]];
        existing.spellingUnsure = existing.spellingUnsure || spelled.unsure;
        existing.spellingMissing = existing.spellingMissing || spelled.missing;
        // Its own cues travel with it: Track::cues below becomes the
        // union, and a per-catalog write needs the difference between
        // the two.
        existing.catalogRows.push_back({row.format, row.sourceId, row.cues, row.analysisFile, row.bpm,
                                             row.cueTimelineShiftMs, row.cuesDamaged, row.cueRateUnverified,
                                             {row.rating, row.comment}, row.key, row.artworkPath, row.genre, row.myTags});
        fillGapsFrom(existing, row);
    }

    // Whether a file's export.pdb row and OneLibrary row name one analysis
    // file, keyed as the writers find the rows naming one (#466).
    for (domain::Track &file : files) {
        const auto first = [&](const std::string &format) {
            const auto it = std::find_if(file.catalogRows.begin(), file.catalogRows.end(),
                                         [&](const domain::CatalogRowRef &r) { return r.format == format; });
            return it == file.catalogRows.end() ? nullptr : &*it;
        };
        // The cover by a list of rekordbox's before Engine's, whatever the
        // order of the rows: those name the picture for the file, and a link
        // of Engine's may be to a number of an older export (#644).
        for (const domain::CatalogRowRef &row : file.catalogRows) {
            if (row.format != "engine" && !row.artworkPath.empty()) {
                file.artworkPath = row.artworkPath;
                file.artworkByNumber = false;
                break;
            }
        }
        file.artworkElsewhere = file.artworkElsewhere && file.artworkPath.empty();
        const domain::CatalogRowRef *pdb = first("rekordbox");
        const domain::CatalogRowRef *plus = first("onelibrary");
        if (pdb == nullptr || plus == nullptr) {
            continue;
        }
        const auto pdbKeys = infrastructure::rekordbox::analysisFileSetKeys(pdb->analysisFile);
        const auto plusKeys = infrastructure::rekordbox::analysisFileSetKeys(plus->analysisFile);
        if (!pdbKeys.empty() && !plusKeys.empty()) {
            file.pioneerRowsShareAnalysisFile = pdbKeys.front() == plusKeys.front();
        }
    }

    return files;
}

CleanupScanRows collapseForCleanupScan(const CatalogTracks &catalogs,
                                        const std::vector<std::string> &unreadableCatalogs,
                                        std::vector<domain::Track> singleCatalogRows)
{
    auto withoutStreaming = [](std::vector<domain::Track> tracks) {
        tracks.erase(std::remove_if(tracks.begin(), tracks.end(),
                                     [](const domain::Track &t) { return !t.streamingSource.empty(); }),
                     tracks.end());
        return tracks;
    };
    // The single-catalog fallbacks below hand Clean Up the browsed
    // format's rows; OneLibrary's carry the rating and comment #105 reads,
    // which Clean Up must decide without (withoutOneLibraryAnnotations())
    // on every path, not only the cross-catalog one.
    auto fallback = [&withoutStreaming](std::vector<domain::Track> tracks) {
        return withoutStreaming(withoutOneLibraryAnnotations(std::move(tracks)));
    };

    if (!unreadableCatalogs.empty()) {
        return {fallback(std::move(singleCatalogRows)), false};
    }

    std::vector<domain::Track> rows;
    // Fixed order, because collapseCatalogRows() keeps the first row for
    // a file as the base and callers are entitled to a stable result.
    for (const auto *catalog : {&catalogs.rekordbox, &catalogs.engine, &catalogs.oneLibrary}) {
        if (catalog->has_value()) {
            rows.insert(rows.end(), (*catalog)->begin(), (*catalog)->end());
        }
    }
    // OneLibrary's rating and comment left out of the fold, as before
    // #105: see withoutOneLibraryAnnotations(). Its row refs get them back
    // afterwards, for the save's look at the stick (#424).
    rows = withoutStreaming(std::move(rows));
    if (rows.empty()) {
        // No catalog supplied anything. Falling through to an empty
        // collapse would report a cross-catalog scan that saw nothing,
        // which reads as "this stick has no duplicates" rather than "this
        // scan was handed nothing".
        return {fallback(std::move(singleCatalogRows)), false};
    }
    std::vector<domain::Track> files = collapseCatalogRows(withoutOneLibraryAnnotations(rows));
    restoreOneLibraryRowAnnotations(files, rows);
    return {std::move(files), true};
}

}  // namespace seabass::application