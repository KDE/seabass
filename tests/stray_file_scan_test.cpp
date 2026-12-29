// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// The unreferenced-file half of a Clean Up scan, end to end and without
// Qt: real audio files in a temp stick, real catalog Tracks to subtract
// them from, the real walk, probe and metadata cache, then the same
// DuplicateTrackFinder + DuplicateCleanupPlanner the page runs.
//
// The property worth proving here is not any one of those steps -- each
// has its own test -- but that the composition still ends where it must:
// a file no catalog references is offered for deletion only when a
// catalogued copy of the same recording survives it, and the answer is
// refused outright when the catalogs it was subtracted from are not
// fully known. Every past mistake in this area has been a partial answer
// presented as a complete one.
#include <cassert>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>
#include <vector>

#include <taglib/fileref.h>
#include <taglib/tag.h>

#include "domain/duplicate_cleanup.hpp"
#include "domain/duplicate_cue_consolidation.hpp"
#include "infrastructure/cleanup/pending_deletion_manifest.hpp"
#include "infrastructure/cleanup/stray_file_scan.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "mp3_fixture.hpp"

#include "infrastructure/cleanup/pending_deletion_applier.hpp"
#include "infrastructure/long_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "scratch_path.hpp"
// Last: on Windows it brings in windows.h's macros, which the headers
// above need not meet.
#include "folder_link.hpp"

using namespace seabass;
using namespace seabass::test_fixture::mp3;
namespace fs = std::filesystem;

namespace
{

// An MP3 under Contents/ carrying the given tags. Without a Xing header
// its length can only be estimated, which is what `exactLength` picks.
fs::path writeTrackFile(const fs::path &stickRoot, const std::string &name, const std::string &title,
                         const std::string &artist, int frames, bool exactLength)
{
    fs::path path = stickRoot / "Contents" / seabass::pathFromUtf8(name);
    writeMp3(path, frames, exactLength);
    TagLib::FileRef file(path.c_str());  // TagLib::FileName takes wchar_t on Windows, char elsewhere
    assert(!file.isNull());
    file.tag()->setTitle(TagLib::String(title, TagLib::String::UTF8));
    file.tag()->setArtist(TagLib::String(artist, TagLib::String::UTF8));
    assert(file.save());
    return path;
}

// A catalog row for a file that is really there, as a reader would
// produce it.
domain::Track catalogRow(const std::string &format, const std::string &sourceId, const fs::path &path,
                          const std::string &title, const std::string &artist, double duration, int bitrate)
{
    domain::Track t;
    t.sourceId = sourceId;
    t.format = format;
    t.title = title;
    t.artist = artist;
    t.filename = seabass::pathToUtf8(path.filename());
    t.filePath = seabass::pathToUtf8(path);
    t.durationSeconds = duration;
    t.bitrate = bitrate;
    t.fileSizeBytes = fs::file_size(path);
    return t;
}

const domain::Track *findStray(const std::vector<domain::Track> &tracks, const std::string &filename)
{
    for (const auto &t : tracks) {
        if (t.filename == filename) {
            return &t;
        }
    }
    return nullptr;
}

std::string bytesOf(const fs::path &file)
{
    std::ifstream in(file, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

}  // namespace

int main()
{
    seabass::testing::everyScratchFolderIsAStick();
    fs::path root = seabass::testing::scratchRoot() / "seabass_stray_file_scan_test";
    fs::remove_all(root);
    fs::create_directories(root);
    fs::create_directories(root / "PIONEER");  // a stick: it holds a library (paths::isStickRoot)

    // 40 frames is ~1.04 s; the grouping tolerance is 2 s, so two files
    // of the same frame count are the same length as far as the finder
    // is concerned.
    const int Frames = 40;
    const double Seconds = expectedSeconds(Frames);

    fs::path kept = writeTrackFile(root, "01_kept.mp3", "Flaschenpost", "Kollektiv Turmstrasse", Frames, true);
    fs::path stray = writeTrackFile(root, "33_stray.mp3", "Flaschenpost", "Kollektiv Turmstrasse", Frames, true);
    fs::path lonely = writeTrackFile(root, "lonely.mp3", "No Goodbye", "Paul Kalkbrenner", Frames, true);
    fs::path guessed = writeTrackFile(root, "guessed.mp3", "Sky and Sand", "Fritz Kalkbrenner", Frames, false);
    fs::path guessedTwin = writeTrackFile(root, "guessed_twin.mp3", "Sky and Sand", "Fritz Kalkbrenner", Frames, true);

    application::CatalogTracks catalogs;
    catalogs.rekordbox = std::vector<domain::Track>{
        catalogRow("rekordbox", "1", kept, "Flaschenpost", "Kollektiv Turmstrasse", Seconds, 128)};
    catalogs.engine = std::vector<domain::Track>{
        catalogRow("engine", "2", guessedTwin, "Sky and Sand", "Fritz Kalkbrenner", Seconds, 128)};

    // A catalog on the stick that could not be read refuses the whole
    // answer. Absent is fine, unreadable is not: a file that catalog
    // still needs would otherwise be presented as unreferenced, and the
    // review it enters ends in deleting it.
    {
        auto refused = infrastructure::cleanup::scanStrayFiles(seabass::pathToUtf8(root), catalogs, {"engine"},
                                                                application::CancellationToken::none());
        assert(!refused.usable);
        assert(refused.tracks.empty());
        assert(refused.filesFound == 0);
        assert(refused.refusal.find("The Engine DJ library on this stick could not be read") == 0);
        std::cout << "case 1 (an unreadable catalog refuses the whole scan) OK\n";
    }

    // The same for a library read only in part: the row whose path could not
    // be read may name any of these files.
    {
        application::CatalogTracks partly = catalogs;
        partly.engine->front().filePath.clear();
        partly.engine->front().pathUnread = true;
        auto refused = infrastructure::cleanup::scanStrayFiles(seabass::pathToUtf8(root), partly, {},
                                                                application::CancellationToken::none());
        assert(!refused.usable);
        assert(refused.tracks.empty());
        assert(refused.filesFound == 0);
        assert(refused.refusal.find("\"Sky and Sand\" by Fritz Kalkbrenner") != std::string::npos);
        assert(refused.refusal.find("Engine DJ") != std::string::npos);
        std::cout << "case 1b (an unread path refuses the scan and names the track) OK\n";
    }

    // No catalog at all is the same refusal, not "everything on this
    // stick is unreferenced".
    {
        auto refused = infrastructure::cleanup::scanStrayFiles(seabass::pathToUtf8(root), application::CatalogTracks{}, {},
                                                                application::CancellationToken::none());
        assert(!refused.usable);
        assert(refused.tracks.empty());
        std::cout << "case 2 (no catalog at all -> refused, never 'all unreferenced') OK\n";
    }

    // Libraries that are there and empty, as Create Libraries leaves them on
    // a stick with music (#367): each file is seen, and only the two songs
    // that are there twice make a group, each keeping one.
    {
        application::CatalogTracks empty;
        empty.rekordbox = empty.engine = empty.oneLibrary = std::vector<domain::Track>{};
        auto all = infrastructure::cleanup::scanStrayFiles(seabass::pathToUtf8(root), empty, {},
                                                            application::CancellationToken::none());
        assert(all.usable && all.filesFound == 5 && all.tracks.size() == 5);
        const auto groups = domain::DuplicateTrackFinder::find(all.tracks);
        assert(groups.size() == 2);
        for (const auto &group : groups) {
            assert(group.tracks.size() == 2);
            assert(findStray(group.tracks, "lonely.mp3") == nullptr);
            assert(domain::DuplicateCleanupPlanner::plan(group).unreferencedFilesToDelete.size() <= 1);
        }
        std::cout << "case 2b (empty libraries: a song that is there once is never offered) OK\n";
    }

    auto scan = infrastructure::cleanup::scanStrayFiles(seabass::pathToUtf8(root), catalogs, {},
                                                         application::CancellationToken::none());
    assert(scan.usable);
    assert(scan.metadataProbeAvailable);

    // Three of the five files are referenced by nothing; both catalogs
    // are named in the answer, because which ones were consulted is what
    // the answer is worth.
    {
        assert(scan.filesFound == 3);
        assert(scan.unreadable == 0);
        assert(scan.tracks.size() == 3);
        assert(scan.catalogsConsulted.size() == 2);
        assert(!scan.walkIncomplete);
        assert(findStray(scan.tracks, "33_stray.mp3") != nullptr);
        assert(findStray(scan.tracks, "lonely.mp3") != nullptr);
        assert(findStray(scan.tracks, "guessed.mp3") != nullptr);
        assert(findStray(scan.tracks, "01_kept.mp3") == nullptr);      // rekordbox has it
        assert(findStray(scan.tracks, "guessed_twin.mp3") == nullptr);  // Engine has it
        for (const auto &t : scan.tracks) {
            assert(t.isUnreferenced);
            assert(t.format == "disk");
            assert(t.sourceId == t.filePath);  // no row, so the path is the identity
        }
        std::cout << "case 3 (only the files no catalog references, with the catalogs named) OK\n";
    }

    // The file whose length had to be estimated says so, and the ones
    // read from a Xing header do not.
    {
        assert(findStray(scan.tracks, "guessed.mp3")->durationIsEstimated);
        assert(!findStray(scan.tracks, "33_stray.mp3")->durationIsEstimated);
        std::cout << "case 4 (an estimated length survives the trip out of the probe) OK\n";
    }

    // Now the part the page actually runs: strays alongside catalogued
    // rows, through the same finder and planner.
    std::vector<domain::Track> all;
    if (catalogs.rekordbox) {
        all.insert(all.end(), catalogs.rekordbox->begin(), catalogs.rekordbox->end());
    }
    if (catalogs.engine) {
        all.insert(all.end(), catalogs.engine->begin(), catalogs.engine->end());
    }
    all.insert(all.end(), scan.tracks.begin(), scan.tracks.end());

    bool sawFlaschenpost = false;
    bool sawSkyAndSand = false;
    for (const auto &group : domain::DuplicateTrackFinder::find(all)) {
        auto plan = domain::DuplicateCleanupPlanner::plan(group);
        if (plan.survivor.title == "Flaschenpost") {
            sawFlaschenpost = true;
            // The catalogued copy survives even though the stray is
            // identical: keeping the stray would leave rekordbox
            // pointing at a file we then delete.
            assert(!plan.survivor.isUnreferenced);
            assert(plan.survivor.sourceId == "1");
            assert(plan.unreferencedFilesToDelete.size() == 1);
            // walkAudioFiles() stores generic_string() (forward slashes)
            // for a stray file's path, deliberately -- not native
            // separators. Identical to .string() on Linux (where this
            // test was first written), so compare against it explicitly
            // rather than the platform-dependent one.
            assert(plan.unreferencedFilesToDelete[0].filePath == seabass::pathToGenericUtf8(stray));
            assert(plan.unreferencedFilesHeldBack.empty());
        } else if (plan.survivor.title == "Sky and Sand") {
            sawSkyAndSand = true;
            // One copy's length was guessed, so this group might not be
            // one recording at all: nothing here is deleted.
            assert(plan.unreferencedFilesToDelete.empty());
            assert(plan.unreferencedFilesHeldBack.size() == 1);
            // See the same fix on unreferencedFilesToDelete above.
            assert(plan.unreferencedFilesHeldBack[0].filePath == seabass::pathToGenericUtf8(guessed));
        } else {
            assert(false && "no other group should exist");
        }
    }
    assert(sawFlaschenpost && sawSkyAndSand);
    // "lonely.mp3" matches nothing, so it is in no group at all: never
    // touched, only counted. That is the honest answer for real music
    // that fell out of the database -- a re-import candidate, not a
    // deletion candidate.
    std::cout << "case 5 (a stray is proposed only behind a surviving catalogued copy) OK\n";

    // The cache is on the stick, so a second scan needs no file reads --
    // and must not change a single answer.
    {
        assert(fs::exists(root / "Seabass" / "caches" / "metadata.jsonl"));
        auto again = infrastructure::cleanup::scanStrayFiles(seabass::pathToUtf8(root), catalogs, {},
                                                              application::CancellationToken::none());
        assert(again.filesFound == scan.filesFound);
        assert(again.tracks.size() == scan.tracks.size());
        assert(findStray(again.tracks, "guessed.mp3")->durationIsEstimated);
        std::cout << "case 6 (a second scan, served from the on-stick cache, answers identically) OK\n";
    }

    // A file a Clean Up has already scheduled is not a stray to offer.
    // Clean Up removes a duplicate's rows from every catalog and puts its
    // FILE on the stick's pending-deletion list, which makes that file
    // exactly what this scan finds: audio no catalog references. Offered,
    // it came back as a duplicate of the copy that was kept, and the group
    // just cleaned up reappeared (shakedown round 8, W5, Linux and macOS).
    {
        infrastructure::cleanup::PendingDeletionManifest manifest(
            seabass::pathToUtf8(infrastructure::paths::stickPendingDeletions(root)));
        infrastructure::cleanup::PendingDeletion pending;
        pending.format = "rekordbox";
        pending.filePath = seabass::pathToUtf8(stray);
        pending.title = "Flaschenpost";
        manifest.append(pending);

        auto after = infrastructure::cleanup::scanStrayFiles(seabass::pathToUtf8(root), catalogs, {},
                                                              application::CancellationToken::none());
        assert(after.usable);
        assert(findStray(after.tracks, "33_stray.mp3") == nullptr && "already waiting for deletion: not offered again");
        assert(after.alreadyListedForDeletion == 1);
        assert(after.filesFound == scan.filesFound - 1 && "and not counted as a new stray either");
        assert(findStray(after.tracks, "lonely.mp3") != nullptr && "every other stray is still offered");
        assert(findStray(after.tracks, "guessed.mp3") != nullptr);
        std::cout << "case 7 (a file already waiting for deletion is not offered as a stray again) OK\n";
    }

    // The pending-deletion list there but unreadable is not an empty list.
    // An empty answer would re-offer every file Clean Up already scheduled,
    // with a confident count; instead the scan says it is incomplete, and
    // says which part. A directory where the file should be cannot be
    // read on any platform.
    {
        const fs::path manifestPath = infrastructure::paths::stickPendingDeletions(root);
        fs::remove(manifestPath);
        fs::create_directories(manifestPath);
        auto unreadable = infrastructure::cleanup::scanStrayFiles(seabass::pathToUtf8(root), catalogs, {},
                                                                   application::CancellationToken::none());
        assert(unreadable.usable);
        assert(unreadable.walkIncomplete && "an unreadable list makes the scan incomplete");
        assert(unreadable.pendingDeletionsUnreadable && "and says which part could not be read");
        assert(unreadable.alreadyListedForDeletion == 0);
        fs::remove_all(manifestPath);
        std::cout << "case 8 (an unreadable pending-deletion list is reported, not taken as empty) OK\n";
    }

    // A stick whose Contents folder is a link to the music folder on the
    // computer (#179): a library on an NTFS, ext4, APFS or HFS+ drive can
    // have one. Behind it the user keeps a song twice, once named by a
    // library row and once named by none. Followed, the walk named the
    // second as a stray copy on the stick, Clean Up offered it, and
    // deleting it deleted the original. The scan refuses instead, says
    // why, and offers nothing; and a deletion scheduled through that
    // spelling anyway (a walk that regressed) is refused by the applier.
    // Both files behind the link keep every byte.
    if (seabass::testing::diskHoldsNoLinks(seabass::testing::scratchRoot())) {
        std::cout << "case 9 (a Contents folder linked elsewhere) NOT CHECKED here: this disk holds no links\n";
    } else {
        const fs::path stick = seabass::testing::scratchRoot() / "seabass_stray_file_scan_test_linked";
        const fs::path music = seabass::testing::scratchRoot() / "seabass_stray_file_scan_test_music";
        fs::create_directories(stick);
        fs::create_directories(music);
        // writeTrackFile writes under <root>/Contents: here the music
        // folder's own, which the stick's Contents then links to.
        const fs::path keptOutside = writeTrackFile(music, "named.mp3", "Aurora", "Monolink", Frames, true);
        const fs::path copyOutside = writeTrackFile(music, "named_copy.mp3", "Aurora", "Monolink", Frames, true);
        const std::string keptBytes = bytesOf(keptOutside);
        const std::string copyBytes = bytesOf(copyOutside);
        assert(!keptBytes.empty() && !copyBytes.empty());

        const std::string notLinked = seabass::testing::linkFolder(music / "Contents", stick / "Contents");
        if (!notLinked.empty()) {
            std::cerr << notLinked << "\n";
        }
        assert(notLinked.empty() && "a check that cannot make its link has checked nothing");

        const fs::path keptOnStick = stick / "Contents" / "named.mp3";
        const fs::path copyOnStick = stick / "Contents" / "named_copy.mp3";
        application::CatalogTracks linked;
        linked.rekordbox = std::vector<domain::Track>{
            catalogRow("rekordbox", "1", keptOnStick, "Aurora", "Monolink", Seconds, 128)};

        auto refused = infrastructure::cleanup::scanStrayFiles(seabass::pathToUtf8(stick), linked, {},
                                                                application::CancellationToken::none());
        assert(!refused.usable && "a linked Contents is not reported as a stick with nothing stray on it");
        assert(refused.refusal.find("link") != std::string::npos && "the page says why");
        assert(refused.tracks.empty() && refused.filesFound == 0 && "nothing from behind the link is offered");

        // What the page would run, with whatever the scan offered.
        std::vector<domain::Track> all = *linked.rekordbox;
        all.insert(all.end(), refused.tracks.begin(), refused.tracks.end());
        for (const auto &group : domain::DuplicateTrackFinder::find(all)) {
            assert(domain::DuplicateCleanupPlanner::plan(group).unreferencedFilesToDelete.empty());
        }

        // And the copy scheduled by its spelling on the stick regardless.
        const fs::path manifestPath = infrastructure::paths::stickPendingDeletions(stick);
        infrastructure::cleanup::PendingDeletionManifest manifest(seabass::pathToUtf8(manifestPath));
        infrastructure::cleanup::PendingDeletion scheduled;
        scheduled.format = "rekordbox";
        scheduled.filePath = seabass::pathToUtf8(copyOnStick);
        scheduled.title = "Aurora";
        manifest.append(scheduled);
        const auto outcomes =
            infrastructure::cleanup::applyPendingDeletions(manifest.list(), seabass::pathToUtf8(stick), manifest);
        assert(outcomes.size() == 1);
        assert(outcomes[0].status == infrastructure::cleanup::PendingDeletionOutcome::Status::Failed);

        assert(bytesOf(keptOutside) == keptBytes);
        assert(bytesOf(copyOutside) == copyBytes);
        const std::string notUnlinked = seabass::testing::unlinkFolder(stick / "Contents");
        assert(notUnlinked.empty());
        assert(bytesOf(keptOutside) == keptBytes);
        assert(bytesOf(copyOutside) == copyBytes);
        infrastructure::removeTreeBestEffort(stick);
        infrastructure::removeTreeBestEffort(music);
        std::cout << "case 9 (a Contents folder linked elsewhere is refused, nothing behind it offered or deleted) OK\n";
    }

    fs::remove_all(root);
    std::cout << "all stray_file_scan_test cases passed\n";
    return 0;
}
