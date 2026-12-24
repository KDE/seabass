// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <set>
#include <string>
#include <vector>

#include "application/ports/cancellation_token.hpp"
#include "application/path_key.hpp"
#include "application/ports/track_metadata_probe.hpp"
#include "application/use_cases/find_unreferenced_files.hpp"
#include "application/use_cases/unreferenced_tracks.hpp"
#include "domain/product_names.hpp"
#include "domain/track.hpp"
#include "infrastructure/cleanup/audio_file_walk.hpp"
#include "infrastructure/cleanup/pending_deletion_manifest.hpp"
#include "infrastructure/local/metadata_cache.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"

#ifdef SEABASS_HAVE_TAGLIB
#include "infrastructure/audio/taglib_metadata_probe.hpp"
#endif

namespace seabass::infrastructure::cleanup
{

// What a stray-file scan found, and -- just as important -- what it is
// entitled to claim. Every field here exists because the failure mode of
// this whole area is a partial answer that looks complete.
struct StrayFileScanResult
{
    // One per stray file the probe could read, ready to go through
    // DuplicateTrackFinder alongside the catalogued tracks.
    std::vector<domain::Track> tracks;

    std::vector<std::string> catalogsConsulted;
    std::size_t filesFound = 0;   // strays on disk, before probing
    std::uint64_t bytesFound = 0;
    std::size_t unreadable = 0;   // found, but no metadata could be read

    // Unreferenced files left out because this stick's pending-deletion
    // list already names them: a Clean Up has removed their rows and
    // scheduled them, and Free Up Space offers them. Not in
    // `filesFound` or `tracks`.
    std::size_t alreadyListedForDeletion = 0;

    // At least one directory could not be read, so there may be more
    // files than were seen. Not a safety problem (an unseen file is
    // never proposed) but the totals must not be presented as the whole
    // truth -- see AudioFileWalkResult::incomplete.
    bool walkIncomplete = false;
    // The stick's pending-deletion list is there but could not be read, so
    // files Clean Up already scheduled may be among `unreferenced`. Set
    // together with walkIncomplete; kept apart so the page can say which.
    bool pendingDeletionsUnreadable = false;

    // False when this build has no TagLib: every file then reads as
    // unreadable, and "632 files found, none reviewable" needs saying
    // rather than showing as an empty list.
    bool metadataProbeAvailable = false;

    // False means offer nothing at all, and show `refusal` instead of a
    // count. A stray-file answer is only as good as the set of catalogs
    // it was subtracted from.
    bool usable = false;
    std::string refusal;
};

// Finds the audio files on `stickRoot` that none of `catalogs`
// references, and turns them into Tracks.
//
// `failedCatalogs` names catalogs whose database is present on the stick
// but could not be read (gui::StickCatalogRead::failed). Any entry there
// refuses the whole scan: a file the unreadable catalog protects would
// otherwise be presented as unreferenced, and the review it then enters
// ends in deleting it. Absent is fine, unreadable is not -- the two are
// deliberately not the same thing.
//
// Header-only and #ifdef'd for the same reason as
// infrastructure/audio/duration_fill.hpp: which TrackMetadataProbe a
// composition root gets is precisely the choice seabass_core must not
// make, and doing it in one place is what keeps the GUI and the CLI from
// drifting apart on it (they did once already, see that header).
inline StrayFileScanResult scanStrayFiles(const std::string &stickRoot, const application::CatalogTracks &catalogs,
                                            const std::vector<std::string> &failedCatalogs,
                                            const application::CancellationToken &cancel)
{
    StrayFileScanResult result;
#ifdef SEABASS_HAVE_TAGLIB
    result.metadataProbeAvailable = true;
#endif

    if (!failedCatalogs.empty()) {
        // By the names the page gives the libraries, not their formats.
        std::vector<std::string> names;
        for (const auto &format : failedCatalogs) {
            names.push_back(format == "engine"   ? std::string(domain::product_names::kEngineDj)
                            : format == "onelibrary" ? std::string("OneLibrary")
                            : format == "rekordbox"  ? std::string("DeviceLibrary")
                                                     : format);
        }
        std::string listed = names.front();
        for (std::size_t i = 1; i < names.size(); ++i) {
            listed += (i + 1 == names.size() ? " and " : ", ") + names[i];
        }
        const bool one = names.size() == 1;
        result.refusal = "The " + listed + (one ? " library" : " libraries")
                         + " on this stick could not be read, so which files " + (one ? "it still needs" : "they still need")
                         + " is unknown. Files no library lists are not looked for.";
        return result;
    }

    const std::filesystem::path root = pathFromUtf8(stickRoot);
    auto walk = walkAudioFiles(pathToUtf8(root / "Contents"), cancel);
    // A library on an NTFS, ext4, APFS or HFS+ drive can have Contents as
    // a link to the music folder on the computer. Its files are then the
    // user's originals, and a "stray copy" deleted from there is gone
    // from the computer (#179). Refused rather than reported as an empty
    // or incomplete walk: the page shows a refusal in place of a count,
    // and a stick with nothing found would otherwise read as clean.
    if (walk.rootIsLink) {
        result.refusal = "The Contents folder on this stick is a link to a folder somewhere else, so the music in it "
                         "may not be on the stick at all, and deleting a file there would delete the original. "
                         "Files no catalog references are not listed.";
        return result;
    }
    if (const auto unread = catalogs.unreadPaths(); !unread.empty()) {
        std::string problem = application::unreadPathProblem(unread);
        problem.front() = 'T';
        result.refusal = problem + ", so which files are still needed is unknown. Files no catalog references are "
                                   "not listed. " + application::unreadPathRemedy(unread) + ", then scan again.";
        return result;
    }
    auto scan = application::findUnreferencedFiles(walk.files, catalogs);
    if (!scan.usable) {
        result.refusal = "No catalog on this stick could be read, so nothing can be called unreferenced.";
        return result;
    }

    // Files a Clean Up already dealt with. Clean Up removes a duplicate's
    // row from every catalog that lists it and schedules the FILE on the
    // stick's pending-deletion list, so afterwards that file is exactly
    // what this scan looks for: audio no catalog references. Offered here
    // it came straight back as a duplicate of the copy that was kept --
    // the group just cleaned up reappeared, and the page never counted it
    // gone (shakedown round 8, W5: "groups 9 -> 9" on Linux and macOS).
    // Matched the way resolvePendingDeletions() matches the same entries:
    // absolute paths, through normalizedPathKey().
    {
        std::set<std::string> listed;
        std::vector<PendingDeletion> pending;
        // readAll(), not list(): list() answers an empty vector for a
        // manifest that is there but cannot be read, and an empty answer
        // here would re-offer every file Clean Up already scheduled, with
        // a confident count. A manifest that cannot be read makes this
        // scan incomplete, and the page says so.
        if (!PendingDeletionManifest(pathToUtf8(paths::stickPendingDeletions(root)), pathToUtf8(root)).readAll(pending)) {
            result.walkIncomplete = true;
            result.pendingDeletionsUnreadable = true;
        }
        for (const auto &entry : pending) {
            if (!entry.filePath.empty()) {
                listed.insert(application::normalizedPathKey(entry.filePath));
            }
        }
        const auto before = scan.unreferenced.size();
        scan.unreferenced.erase(std::remove_if(scan.unreferenced.begin(), scan.unreferenced.end(),
                                               [&](const application::AudioFileOnDisk &f) {
                                                   return listed.count(application::normalizedPathKey(f.filePath)) > 0;
                                               }),
                                scan.unreferenced.end());
        result.alreadyListedForDeletion = before - scan.unreferenced.size();
    }

    result.usable = true;
    // Or-ed: the pending-deletion list above may already have marked it.
    result.walkIncomplete = result.walkIncomplete || walk.incomplete;
    result.catalogsConsulted = scan.catalogsConsulted;
    result.filesFound = scan.unreferenced.size();
    for (const auto &f : scan.unreferenced) {
        result.bytesFound += f.fileSizeBytes;
    }

    local::MetadataCache cache(stickRoot);
#ifdef SEABASS_HAVE_TAGLIB
    audio::TagLibMetadataProbe probe;
#else
    application::NullTrackMetadataProbe probe;
#endif
    result.tracks = application::unreferencedFilesAsTracks(scan.unreferenced, probe, &cache, cancel);
    // A read-only or full stick costs a re-read next time, never the scan.
    cache.save();
    result.unreadable = result.filesFound - result.tracks.size();
    return result;
}

}  // namespace seabass::infrastructure::cleanup
