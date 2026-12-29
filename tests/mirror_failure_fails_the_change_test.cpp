// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Every rekordbox change that writes the Device Library Plus mirror
// fails when that write fails, and leaves the stick as it was.
//
// export.pdb and exportLibrary.db are ONE library in two formats, so a
// change that reached one and not the other leaves the library
// disagreeing with itself while the page reports success. AddCueChange
// was fixed for that and states the rule. Four other changes kept the
// behaviour it was fixed FROM, under a stated convention -- "best-effort
// mirror, same convention as Clean Up's own survivor-cue mirror block".
// RemoveJunkCueChange was brought into line first (see
// junk_cue_mirror_failure_test); this covers the other three, and then
// the two sites in CleanupGroupChange -- including the survivor-cue
// mirror block the convention was named after, which went on writing
// half the library for as long as the changes quoting it did.
//
// Each runs twice over its own copy of the fixture: once with a writable
// mirror, which must SUCCEED and change the stick, and once with the
// mirror read-only, which must fail with every file back as it was.
// Without the first half, "nothing changed" in the second would hold
// just as well for a change that was never going to write anything.
//
// Driven through runSaveLoop rather than apply(), because the rollback
// is the save loop's job.

#include <QString>

#include <algorithm>
#include <cassert>
#include <cctype>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "application/ports/cancellation_token.hpp"
#include "application/ports/progress_reporter.hpp"
#include "domain/library_consistency.hpp"
#include "domain/local_restore.hpp"
#include "domain/metadata_restore.hpp"
#include "domain/track.hpp"
#include "domain/duplicate_cleanup.hpp"
#include "gui/edit/changes/change_helpers.hpp"
#include "gui/edit/changes/cleanup_group_change.hpp"
#include "gui/edit/changes/merge_cues_change.hpp"
#include "gui/edit/changes/repair_issue_change.hpp"
#include "gui/edit/changes/restore_metadata_change.hpp"
#include "gui/edit/save_context.hpp"
#include "gui/edit/save_loop.hpp"
#include "gui/qt_path.hpp"
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "infrastructure/onelibrary/onelibrary_key.hpp"
#include "infrastructure/onelibrary/onelibrary_reader.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"
#include "fixture_copy.hpp"
#include "scratch_path.hpp"

using namespace seabass::gui;
using namespace seabass::domain;
using seabass::application::CancellationToken;
namespace fs = std::filesystem;

namespace
{

fs::path freshCopy(const std::string &name)
{
    const fs::path scratch = seabass::testing::scratchRoot() / seabass::pathFromUtf8(name);
    std::error_code ec;
    fs::remove_all(scratch, ec);
    fs::create_directories(scratch);
    const fs::path source = seabass::pathFromUtf8(SEABASS_SOURCE_DIR) / "tests" / "fixtures" / "anonymized_library" / "rekordbox";
    assert(fs::exists(source / "rekordbox" / "export.pdb"));
    assert(fs::exists(source / "rekordbox" / "exportLibrary.db"));
    const fs::path pioneerRoot = scratch / "PIONEER";
    seabass::testing::copyPioneerFixture(source, pioneerRoot, ec);
    assert(!ec);
    return pioneerRoot;
}

// Tracks Device Library Plus actually lists. A track it does not list is
// deliberately NOT a failure, so picking one would test the opposite of
// what this is for.
//
// A clean-up needs two: the copy it keeps and the copy it removes. Only
// the first is asked for a cue, because only the change acting on the
// kept copy writes one; a doomed copy is removed whether it has cues or
// not. Returns nothing at all unless it found the full number asked
// for, so a case can never quietly run on half its fixture.
std::vector<Track> mirroredTracks(const fs::path &pioneerRoot, std::size_t wanted, bool firstNeedsACue)
{
    std::vector<Track> picked;
    const std::string root = seabass::pathToUtf8(pioneerRoot);
    if (!seabass::infrastructure::onelibrary::OneLibraryCueWriter::existsFor(root)) {
        return picked;
    }
    seabass::infrastructure::onelibrary::OneLibraryCueWriter mirror(root);
    seabass::infrastructure::rekordbox::KaitaiRekordboxReader reader(root);
    for (const Track &track : reader.readAll()) {
        if (track.filePath.empty()) {
            continue;
        }
        if (picked.empty() && firstNeedsACue && track.cues.empty()) {
            continue;
        }
        if (!mirror.hasTrackAtPath(track.filePath)) {
            continue;
        }
        picked.push_back(track);
        if (picked.size() == wanted) {
            return picked;
        }
    }
    picked.clear();
    return picked;
}

// A rekordbox row whose file Device Library Plus does not list: the
// case the rules here call a non-event rather than a failure.
//
// Built rather than found. Every rekordbox track in the committed
// fixture is also in exportLibrary.db, while on a real stick 635 of
// 1118 are not -- and the mirror is keyed on the path, so a row whose
// path that catalog has never heard of is exactly what those 635 look
// like from here. The rekordbox row stays real, which is what the
// removal on that side needs.
Track withAPathTheMirrorDoesNotKnow(const Track &real, const std::string &name)
{
    Track track = real;
    track.filePath = "/Contents/UNLISTED/" + name + ".mp3";
    return track;
}

// A change on such a track: the save would leave it alone, as its row in
// export.pdb names another file than the made-up one (#626).
template <typename Change>
class OnMadeUpPaths : public Change
{
public:
    using Change::Change;
    std::vector<PendingChange::NumberedRow> rowsByNumber() const override { return {}; }
};

// What the stick says is waiting to be deleted. Kept beside the stick's
// own Seabass folder rather than inside PIONEER, so snapshot() above
// cannot see it -- and a clean-up writes a line here per copy it
// removes, which is exactly what a failed change has to take back.
std::string pendingDeletionBytes(const fs::path &pioneerRoot)
{
    const fs::path manifest = seabass::infrastructure::paths::stickPendingDeletions(pioneerRoot.parent_path());
    std::ifstream in(manifest, std::ios::binary);
    if (!in) {
        return {};
    }
    return std::string(std::istreambuf_iterator<char>(in), {});
}

// Whether that list names the file. It is JSON, where a Windows path has
// each backslash twice: searched for as it is, the path is never found, and
// a check that it is not there could not fail.
bool waitsForDeletion(const fs::path &pioneerRoot, const std::string &filePath)
{
    std::string asListed;
    for (const char c : filePath) {
        asListed += c == '\\' ? std::string(2, c) : std::string(1, c);
    }
    return pendingDeletionBytes(pioneerRoot).find("\"" + asListed + "\"") != std::string::npos;
}

// Whether that file waits and no other does. Asked where a file must NOT be
// listed: the one that must be shows, in the same list, that a listed file
// is found, and the count leaves no room for the other under any spelling.
bool onlyThisWaitsForDeletion(const fs::path &pioneerRoot, const std::string &filePath)
{
    const std::string list = pendingDeletionBytes(pioneerRoot);
    const auto lines = std::count(list.begin(), list.end(), '\n');
    if (lines == 1 && waitsForDeletion(pioneerRoot, filePath)) {
        return true;
    }
    std::cerr << "expected this file alone to wait for deletion: " << filePath << "\nthe list has " << lines
              << " line(s):\n" << list << std::endl;
    return false;
}

// One group to clean up, built by hand rather than through the planner:
// which two copies the fixture happens to offer is not the point here,
// only that both halves of the library list them. withAnExtraCue picks
// which of the two mirror sites the case exercises -- a merged set
// bigger than the survivor's own runs the cue mirror, an unchanged one
// leaves the row removal as the only mirror write in the change.
// A copy as Clean Up's scan hands it over: folded, its export.pdb row its
// one catalog row. An unfolded plan on a stick with OneLibrary is one its
// save leaves alone (unfoldedWithOneLibraryUnsure(), #424). A copy whose
// path the mirror does not know keeps it too: OneLibrary has no row of it.
Track folded(Track copy)
{
    if (!copy.catalogRows.empty() || copy.isUnreferenced) {
        return copy;
    }
    seabass::domain::CatalogRowRef row;
    row.format = copy.format;
    row.sourceId = copy.sourceId;
    row.cues = copy.cues;
    row.analysisFile = copy.analysisFile;
    row.bpm = copy.bpm;
    row.cueTimelineShiftMs = copy.cueTimelineShiftMs;
    row.cuesDamaged = copy.cuesDamaged;
    row.cueRateUnverified = copy.cueRateUnverified;
    row.annotation = {copy.rating, copy.comment};
    copy.catalogRows = {std::move(row)};
    return copy;
}

DuplicateCleanupPlan cleanupPlan(const Track &unfoldedSurvivor, const std::vector<Track> &unfoldedDoomed,
                                 bool withAnExtraCue)
{
    const Track survivor = folded(unfoldedSurvivor);
    std::vector<Track> doomed;
    for (const Track &copy : unfoldedDoomed) {
        doomed.push_back(folded(copy));
    }
    DuplicateCleanupPlan plan;
    plan.group.tracks = doomed;
    plan.group.tracks.insert(plan.group.tracks.begin(), survivor);
    plan.survivor = survivor;
    plan.toRemove = doomed;
    plan.mergedCuesForSurvivor = survivor.cues;
    if (withAnExtraCue) {
        CuePoint extra;
        extra.kind = CuePoint::Kind::Memory;
        extra.positionMs = 13579.0;
        plan.mergedCuesForSurvivor.push_back(extra);
    }
    return plan;
}

std::map<std::string, std::string> snapshot(const fs::path &root)
{
    std::map<std::string, std::string> files;
    for (const auto &entry : fs::recursive_directory_iterator(root)) {
        if (!entry.is_regular_file()) {
            continue;
        }
        const std::string name = seabass::pathToUtf8(entry.path().filename());
        // -shm is rebuilt from the -wal a rollback puts back, and an
        // EMPTY -wal is the same state as no -wal: SQLite makes a
        // zero-length one the moment a database is opened, which this
        // test does itself when it picks its track.
        if (name.size() >= 4 && name.compare(name.size() - 4, 4, "-shm") == 0) {
            continue;
        }
        std::error_code ec;
        if (name.size() >= 4 && name.compare(name.size() - 4, 4, "-wal") == 0
            && fs::file_size(entry.path(), ec) == 0 && !ec) {
            continue;
        }
        std::ifstream in(entry.path(), std::ios::binary);
        files[seabass::pathToGenericUtf8(fs::relative(entry.path(), root))] =
            std::string(std::istreambuf_iterator<char>(in), {});
    }
    return files;
}

void setMirrorReadOnly(const fs::path &pioneerRoot, bool readOnly)
{
    const fs::path db = pioneerRoot / "rekordbox" / "exportLibrary.db";
    for (const fs::path &file : {db, fs::path(db).concat("-wal"), fs::path(db).concat("-shm")}) {
        std::error_code ec;
        if (!fs::exists(file, ec)) {
            continue;
        }
        if (readOnly) {
            fs::permissions(file, fs::perms::owner_read | fs::perms::group_read | fs::perms::others_read,
                            fs::perm_options::replace, ec);
        } else {
            fs::permissions(file, fs::perms::owner_read | fs::perms::owner_write, fs::perm_options::add, ec);
        }
    }
}

SaveLoopResult runOne(const fs::path &pioneerRoot, const std::shared_ptr<PendingChange> &change)
{
    auto &noProgress = seabass::application::NullProgressReporter::instance();
    CancellationToken token;
    SaveContext ctx(token, noProgress, {}, seabass::gui::pathToQString(pioneerRoot), {});
    std::vector<std::shared_ptr<PendingChange>> changes = {change};
    return runSaveLoop(changes, ctx);
}

// Several changes in one save, in order.
SaveLoopResult runMany(const fs::path &pioneerRoot, std::vector<std::shared_ptr<PendingChange>> changes)
{
    auto &noProgress = seabass::application::NullProgressReporter::instance();
    CancellationToken token;
    SaveContext ctx(token, noProgress, {}, seabass::gui::pathToQString(pioneerRoot), {});
    return runSaveLoop(changes, ctx);
}

// export.pdb's rows by id, as the stick has them now.
std::map<std::string, Track> rekordboxRows(const fs::path &pioneerRoot)
{
    std::map<std::string, Track> rows;
    for (Track &track : seabass::infrastructure::rekordbox::KaitaiRekordboxReader(seabass::pathToUtf8(pioneerRoot))
                            .readAll()) {
        rows.emplace(track.sourceId, std::move(track));
    }
    return rows;
}

bool sameCueCount(const Track &now, const Track &before)
{
    return now.cues.size() == before.cues.size();
}

bool hasCueAt(const Track &track, double ms)
{
    return std::any_of(track.cues.begin(), track.cues.end(),
                       [ms](const CuePoint &cue) { return std::abs(cue.positionMs - ms) < 1.0; });
}

// tracks[0] is the track the change acts on; a clean-up also gets
// tracks[1], the copy it removes.
using MakeChange = std::function<std::shared_ptr<PendingChange>(const fs::path &, const std::vector<Track> &)>;

// A repair only runs when the file of the copy it keeps is on the stick
// (#449), and the committed fixtures hold no audio. Puts a small file at
// that path, inside the scratch copy and nowhere else.
void putKeptFileOnStick(const std::string &audioPath)
{
    const fs::path file = seabass::pathFromUtf8(audioPath);
    const auto rel = file.lexically_relative(seabass::testing::scratchRoot());
    if (rel.empty() || *rel.begin() == "..") {
        std::cerr << "FAIL: the kept copy's file does not lie inside the test scratch root: " << audioPath << "\n";
        std::exit(1);
    }
    std::error_code ec;
    fs::create_directories(file.parent_path(), ec);
    std::ofstream(file, std::ios::binary) << "fake audio data";
    if (!fs::is_regular_file(file)) {
        std::cerr << "FAIL: the kept copy's file could not be put on the stick: " << audioPath << "\n";
        std::exit(1);
    }
}

// A change left alone names itself, with the note that says why, rather
// than surfacing as "wrote nothing".
void assertNotLeftAlone(const std::string &what, const SaveLoopResult &result)
{
    if (!result.leftAloneIds.isEmpty() || !result.skippedIds.isEmpty()) {
        std::cerr << "FAIL: " << what << ": the change was left alone, not applied; notes: "
                  << result.notes.join(QStringLiteral(" | ")).toStdString() << "\n";
        std::exit(1);
    }
}

void bothWays(const std::string &what, std::size_t tracksNeeded, bool firstNeedsACue, const MakeChange &make,
              const std::function<void(const std::vector<Track> &)> &prepare = {})
{
    // ---- writable mirror: must go through AND change the stick --------
    {
        const fs::path root = freshCopy("seabass_mirror_ok_" + what);
        const std::vector<Track> tracks = mirroredTracks(root, tracksNeeded, firstNeedsACue);
        if (tracks.empty()) {
            std::cerr << what << ": the fixture offers no " << tracksNeeded
                      << " rekordbox track(s) that Device Library Plus lists"
                      << (firstNeedsACue ? ", the first carrying a cue" : "") << "\n";
            std::exit(1);
        }
        if (prepare) {
            prepare(tracks);
        }
        const auto before = snapshot(root);
        const SaveLoopResult result = runOne(root, make(root, tracks));
        assertNotLeftAlone(what + " baseline", result);
        if (!result.error.isEmpty()) {
            std::cerr << what << " baseline failed: " << result.error.toStdString() << "\n";
        }
        assert(result.error.isEmpty() && "with a writable mirror the change must go through");
        assert(result.appliedIds.size() == 1);
        if (snapshot(root) == before) {
            std::cerr << what << " baseline wrote nothing; notes: "
                      << result.notes.join(QStringLiteral(" | ")).toStdString() << "\n";
        }
        assert(snapshot(root) != before && "and must actually write, or case 2 proves nothing");
        std::error_code ec;
        fs::remove_all(root.parent_path(), ec);
    }

    // ---- read-only mirror: must fail, and put everything back ---------
    {
        const fs::path root = freshCopy("seabass_mirror_ro_" + what);
        const std::vector<Track> tracks = mirroredTracks(root, tracksNeeded, firstNeedsACue);
        assert(!tracks.empty() && "the same fixture must still offer the same tracks");
        if (prepare) {
            prepare(tracks);
        }
        setMirrorReadOnly(root, true);
        const auto before = snapshot(root);

        const SaveLoopResult result = runOne(root, make(root, tracks));
        setMirrorReadOnly(root, false);

        if (result.error.isEmpty()) {
            std::cerr << what << ": reported success although Device Library Plus could not be written\n";
        }
        assert(!result.error.isEmpty() && "a change that did not reach Device Library Plus is not a success");
        assert(result.appliedIds.isEmpty());
        const std::string error = result.error.toStdString();
        assert(error.find("Device Library Plus") != std::string::npos
               && "and says which half could not take it");
        // No "-- and putting back what it had already written failed".
        assert(error.find("putting back") == std::string::npos);

        const auto after = snapshot(root);
        for (const auto &[path, bytes] : before) {
            const auto found = after.find(path);
            if (found == after.end()) {
                std::cerr << what << ": removed by a failed save: " << path << "\n";
            } else if (found->second != bytes) {
                std::cerr << what << ": left changed after a failed save: " << path << "\n";
            }
        }
        for (const auto &[path, bytes] : after) {
            if (!before.count(path)) {
                std::cerr << what << ": created by a failed save: " << path << " (" << bytes.size() << " bytes)\n";
            }
        }
        assert(after == before && "a failed change must leave every file as it was");
        std::error_code ec;
        fs::remove_all(root.parent_path(), ec);
    }
    std::cout << "  " << what << ": succeeds and writes with a writable mirror; fails whole without one\n";
}

}  // namespace

int main()
{
    // MergeCuesChange -- Local Cue Backup's merge onto a stick track.
    bothWays("merge-cues", 1, true, [](const fs::path &root, const std::vector<Track> &tracks) {
        const Track &track = tracks.front();
        RestoreCandidate candidate;
        candidate.stickTrack = track;
        candidate.mergedCues = track.cues;
        CuePoint extra;
        extra.kind = CuePoint::Kind::Memory;
        extra.positionMs = 4321.0;
        candidate.mergedCues.push_back(extra);
        return std::make_shared<MergeCuesChange>(QStringLiteral("rekordbox"),
                                                 seabass::gui::pathToQString(root), candidate);
    });

    // RepairIssueChange -- Library Health's repair, writing the
    // survivor's merged cues. No brokenGroup, so this exercises the cue
    // mirror rather than the row removal.
    bothWays("repair-issue", 1, true, [](const fs::path &root, const std::vector<Track> &tracks) {
        const Track &track = tracks.front();
        LibraryConsistencyIssue issue;
        issue.kind = LibraryConsistencyIssue::Kind::Repairable;
        issue.survivor = track;
        issue.survivorCues = track.cues;
        CuePoint extra;
        extra.kind = CuePoint::Kind::Memory;
        extra.positionMs = 8765.0;
        issue.survivorCues.push_back(extra);
        return std::make_shared<RepairIssueChange>(seabass::gui::pathToQString(root), issue, 1);
    }, [](const std::vector<Track> &tracks) { putKeptFileOnStick(tracks.front().filePath); });

    // RestoreMetadataChange -- Restore Metadata's cue write.
    bothWays("restore-metadata", 1, false, [](const fs::path &root, const std::vector<Track> &tracks) {
        const Track &track = tracks.front();
        MetadataRestoreProposal proposal;
        proposal.stickTrack = track;
        proposal.cues = track.cues;
        CuePoint extra;
        extra.kind = CuePoint::Kind::Memory;
        extra.positionMs = 2468.0;
        proposal.cues.push_back(extra);
        proposal.cuesOffered = true;
        return std::make_shared<RestoreMetadataChange>(QStringLiteral("rekordbox"),
                                                       seabass::gui::pathToQString(root),
                                                       QString::fromStdString(track.sourceId), proposal, 1);
    });

    // CleanupGroupChange, site one -- the merged cues onto the copy it
    // keeps. This is the block the retired convention named itself
    // after, and it kept the behaviour it was quoted for: the cues the
    // removed copies held reached DeviceLibrary while a player reading
    // Device Library Plus went on showing the survivor without them,
    // with the copies that had them gone.
    bothWays("cleanup-merged-cues", 2, true, [](const fs::path &root, const std::vector<Track> &tracks) {
        return std::make_shared<CleanupGroupChange>(QStringLiteral("rekordbox"),
                                                    seabass::gui::pathToQString(root),
                                                    cleanupPlan(tracks[0], {tracks[1]}, true), 1);
    });

    // CleanupGroupChange, site two -- removing the copy's row. Nothing
    // is added to the merged set, so the cue mirror above is skipped
    // and the removal is the only mirror write left in the change: a
    // failure here means the copy is gone from DeviceLibrary, still
    // offered by Device Library Plus, and pointing at a file the same
    // save schedules for deletion.
    bothWays("cleanup-row-removal", 2, true, [](const fs::path &root, const std::vector<Track> &tracks) {
        return std::make_shared<CleanupGroupChange>(QStringLiteral("rekordbox"),
                                                    seabass::gui::pathToQString(root),
                                                    cleanupPlan(tracks[0], {tracks[1]}, false), 1);
    });

    // ---- what is NOT a failure, and what still is ------------------
    //
    // The rule the cases above enforce has an edge on either side, and
    // both used to be decided by one exception type doing two jobs.
    auto cleanupChange = [](const fs::path &root, const Track &survivor, const std::vector<Track> &doomed,
                            bool withAnExtraCue) {
        return std::make_shared<OnMadeUpPaths<CleanupGroupChange>>(QStringLiteral("rekordbox"),
                                                    seabass::gui::pathToQString(root),
                                                    cleanupPlan(survivor, doomed, withAnExtraCue), 1);
    };

    // A copy Device Library Plus does not list has no second row to
    // remove, so the clean-up goes through with that half unwritable.
    // Treated as a failure this would refuse the commonest case there
    // is: 635 of 1118 tracks on a real stick are not listed there.
    {
        const fs::path root = freshCopy("seabass_cleanup_unlisted_doomed");
        const std::vector<Track> kept = mirroredTracks(root, 1, true);
        assert(!kept.empty());
        const std::vector<Track> second = mirroredTracks(root, 2, true);
        assert(second.size() == 2);
        const Track stray = withAPathTheMirrorDoesNotKnow(second[1], "doomed");
        const auto before = snapshot(root);
        setMirrorReadOnly(root, true);
        const SaveLoopResult result = runOne(root, cleanupChange(root, kept[0], {stray}, false));
        setMirrorReadOnly(root, false);

        if (!result.error.isEmpty()) {
            std::cerr << "cleanup-unlisted-doomed: refused a copy Device Library Plus never listed: "
                      << result.error.toStdString() << "\n";
        }
        assert(result.error.isEmpty() && "a copy the mirror does not list is nothing to mirror, not a refusal");
        assert(result.appliedIds.size() == 1);
        assert(snapshot(root) != before && "and the clean-up must really have run");
        assert(waitsForDeletion(root, stray.filePath)
               && "the removed copy is recorded as waiting for deletion");
        std::error_code ec;
        fs::remove_all(root.parent_path(), ec);
        std::cout << "  cleanup-unlisted-doomed: a copy Device Library Plus does not list is not a refusal\n";
    }

    // The other side of that one exception type: Device Library Plus
    // lists the copy being REMOVED and not the copy being kept. Nothing
    // can be written there, the doomed row would stay, and this save
    // would schedule its file for deletion. The group is left alone,
    // before anything of it is written, and the save says why (#444).
    {
        const fs::path root = freshCopy("seabass_cleanup_unlisted_survivor");
        const std::vector<Track> listed = mirroredTracks(root, 1, false);
        assert(!listed.empty());
        const std::vector<Track> pair = mirroredTracks(root, 2, false);
        assert(pair.size() == 2);
        const Track keptButUnlisted = withAPathTheMirrorDoesNotKnow(pair[1], "kept");
        const auto before = snapshot(root);
        const std::string pendingBefore = pendingDeletionBytes(root);
        const SaveLoopResult result = runOne(root, cleanupChange(root, keptButUnlisted, {listed[0]}, false));

        if (!result.error.isEmpty() || result.leftAloneIds.size() != 1) {
            std::cerr << "cleanup-unlisted-survivor: not left alone: " << result.error.toStdString() << "\n";
        }
        assert(result.error.isEmpty() && result.leftAloneIds.size() == 1 && "the group is left alone");
        assert(snapshot(root) == before && "and nothing of it is written");
        assert(pendingDeletionBytes(root) == pendingBefore && "including the list of files waiting to be deleted");
        std::error_code ec;
        fs::remove_all(root.parent_path(), ec);
        std::cout << "  cleanup-unlisted-survivor: the kept copy missing from the mirror leaves the group alone\n";
    }

    // #444: a group held for OneLibrary's kept row leaves every file it
    // would write as it was, compared file by file: the analysis files
    // (.DAT, .EXT) it would merge a cue into, export.pdb, exportLibrary.db
    // and its -wal (OneLibrary's rows and cue table), and the list of files
    // waiting to be deleted. Leaving a change alone puts nothing back, so
    // the question has to come before the first of these writes.
    {
        // The copy removed gives the kept one cues: a plan read from the
        // stick merges each library's row's cues (mergedCuesFor()), so the
        // kept copy has none of its own and the removed copy has some. The
        // extra cue of cleanupPlan() reaches only an unfolded plan.
        const fs::path root = freshCopy("seabass_cleanup_444_held_writes_nothing");
        std::optional<Track> keptCopy;
        std::optional<Track> removedCopy;
        {
            seabass::infrastructure::onelibrary::OneLibraryCueWriter mirror(seabass::pathToUtf8(root));
            for (const Track &track :
                 seabass::infrastructure::rekordbox::KaitaiRekordboxReader(seabass::pathToUtf8(root)).readAll()) {
                if (track.filePath.empty() || !mirror.hasTrackAtPath(track.filePath)) {
                    continue;
                }
                if (!keptCopy && track.cues.empty()) {
                    keptCopy = track;
                } else if (!removedCopy && !track.cues.empty()) {
                    removedCopy = track;
                }
            }
        }
        assert(keptCopy && removedCopy);
        const Track keptButUnlisted = withAPathTheMirrorDoesNotKnow(*keptCopy, "kept-444");
        const DuplicateCleanupPlan plan = cleanupPlan(keptButUnlisted, {*removedCopy}, false);
        assert(catalogNeedsMergedCues(plan, "rekordbox") && "the group would write cues onto the copy it keeps");
        const auto before = snapshot(root);
        const std::string pendingBefore = pendingDeletionBytes(root);
        const auto held = std::make_shared<OnMadeUpPaths<CleanupGroupChange>>(QStringLiteral("rekordbox"),
                                                               seabass::gui::pathToQString(root), plan, 1);
        const SaveLoopResult result = runOne(root, held);

        if (!result.error.isEmpty() || result.leftAloneIds != QStringList{held->id()}) {
            std::cerr << "cleanup-444-held-writes-nothing: not left alone: " << result.error.toStdString() << "\n";
        }
        assert(result.error.isEmpty() && result.leftAloneIds == QStringList{held->id()} && "the group is left alone");
        const auto after = snapshot(root);
        std::vector<std::string> changed;
        for (const auto &[file, bytes] : after) {
            const auto was = before.find(file);
            if (was == before.end() || was->second != bytes) {
                changed.push_back(file);
            }
        }
        for (const auto &[file, bytes] : before) {
            if (after.count(file) == 0) {
                changed.push_back(file);
            }
        }
        for (const std::string &file : changed) {
            std::cerr << "cleanup-444-held-writes-nothing: written: " << file << "\n";
        }
        const auto changedLike = [&](const std::string &suffix) {
            return std::any_of(changed.begin(), changed.end(), [&](const std::string &file) {
                return file.size() >= suffix.size() && file.compare(file.size() - suffix.size(), suffix.size(), suffix) == 0;
            });
        };
        assert(!changedLike(".DAT") && !changedLike(".EXT") && "no analysis file is written");
        assert(!changedLike("export.pdb") && "nor export.pdb");
        assert(!changedLike("exportLibrary.db") && !changedLike("exportLibrary.db-wal") && "nor OneLibrary");
        assert(changed.empty() && "nor any other file");
        assert(pendingDeletionBytes(root) == pendingBefore && "nor the list of files waiting to be deleted");
        std::error_code ec;
        fs::remove_all(root.parent_path(), ec);
        std::cout << "  cleanup-444-held-writes-nothing: the held group writes nothing, file by file\n";
    }

    // #444: OneLibrary's own page, where a clean-up removes rows by id. Two
    // groups in one save, the first removing the copy the second keeps: by
    // the second, the kept copy's row is gone. That group is left alone with
    // a note, and the rest of the save goes on.
    {
        const fs::path root = freshCopy("seabass_cleanup_444_kept_row_gone");
        std::vector<Track> picked;
        for (const Track &track : seabass::infrastructure::onelibrary::OneLibraryReader(seabass::pathToUtf8(root))
                                      .readAll()) {
            if (!track.filePath.empty() && track.cues.empty()) {
                picked.push_back(track);
            }
            if (picked.size() == 3) {
                break;
            }
        }
        assert(picked.size() == 3);
        const auto plusChange = [&](const Track &survivor, const Track &doomed) {
            return std::make_shared<CleanupGroupChange>(QStringLiteral("onelibrary"), seabass::gui::pathToQString(root),
                                                        cleanupPlan(survivor, {doomed}, false), 2);
        };
        const auto first = plusChange(picked[0], picked[1]);
        const auto second = plusChange(picked[1], picked[2]);
        const SaveLoopResult result = runMany(root, {first, second});

        const std::string notes = result.notes.join(QStringLiteral(" | ")).toStdString();
        if (!result.error.isEmpty() || result.leftAloneIds != QStringList{second->id()}) {
            std::cerr << "cleanup-444-kept-row-gone: " << result.error.toStdString() << " notes: " << notes << "\n";
        }
        assert(result.error.isEmpty() && "a kept row an earlier group removed does not stop the save");
        assert(result.leftAloneIds == QStringList{second->id()} && result.appliedIds.contains(first->id())
               && "the group that keeps it is left alone, the other saved");
        const std::string title = picked[1].title.empty() ? picked[1].filename : picked[1].title;
        assert(notes.find("Left \"" + title + "\" as it is: OneLibrary does not list the copy to keep") != std::string::npos
               && "with a note that says why");
        seabass::infrastructure::onelibrary::OneLibraryCueWriter plus(seabass::pathToUtf8(root));
        assert(!plus.hasContentRow(std::stoll(picked[1].sourceId)) && "the first group's copy is gone");
        assert(plus.hasContentRow(std::stoll(picked[2].sourceId)) && "the second group's copy stays");
        std::error_code ec;
        fs::remove_all(root.parent_path(), ec);
        std::cout << "  cleanup-444-kept-row-gone: a group whose kept row went earlier in the save is left alone\n";
    }

    // #444: the question Clean Up's scan and its save both ask of a plan.
    {
        using Kept = seabass::infrastructure::onelibrary::OneLibraryCueWriter::KeptRowInPlus;
        const fs::path root = freshCopy("seabass_cleanup_444_question");
        const std::vector<Track> three = mirroredTracks(root, 3, false);
        assert(three.size() == 3);
        std::optional<seabass::infrastructure::onelibrary::OneLibraryCueWriter> plus;
        const std::function<seabass::infrastructure::onelibrary::OneLibraryCueWriter &(const std::string &)> open =
            [&](const std::string &pioneer) -> seabass::infrastructure::onelibrary::OneLibraryCueWriter & {
            if (!plus) {
                plus.emplace(pioneer);
            }
            return *plus;
        };
        const auto ask = [&](const DuplicateCleanupPlan &plan, const std::string &format) {
            return keptRowInPlusFor(plan, format, seabass::pathToUtf8(root), open);
        };
        const Track keptButUnlisted = withAPathTheMirrorDoesNotKnow(three[2], "kept-444");
        assert(ask(cleanupPlan(three[0], {three[1]}, false), "rekordbox") == Kept::Fine);
        assert(ask(cleanupPlan(keptButUnlisted, {three[1]}, false), "rekordbox") == Kept::NotListed);
        assert(ask(cleanupPlan(keptButUnlisted, {three[1]}, false), "engine") == Kept::NoWork
               && "only a rekordbox clean-up takes rows out of OneLibrary by path");
        assert(ask(cleanupPlan(three[0], {withAPathTheMirrorDoesNotKnow(three[1], "unlisted")}, false), "rekordbox")
                   == Kept::Fine
               && "a copy OneLibrary does not list holds nothing back");

        // Listed twice, in two spellings, neither of them the kept copy's:
        // the writer picks neither, and the answer says so in its own words.
        // The writer adds no row a second spelling of a listed one, so the
        // second row is renamed into it.
        Track keptTwice = three[2];
        keptTwice.filePath = seabass::pathToUtf8(root.parent_path() / "Contents" / "TWICE" / "kept-444.mp3");
        {
            seabass::infrastructure::onelibrary::OneLibraryCueWriter writer(seabass::pathToUtf8(root));
            std::vector<int64_t> added;
            for (const char *name : {"KEPT-444.mp3", "other-444.mp3"}) {
                // There while its row is added, gone after.
                const fs::path file = root.parent_path() / "Contents" / "TWICE" / name;
                fs::create_directories(file.parent_path());
                std::ofstream(file, std::ios::binary) << "not audio";
                seabass::infrastructure::onelibrary::OneLibraryCueWriter::NewTrack row;
                row.filePath = seabass::pathToUtf8(file);
                row.title = "Twice";
                row.date = "2026-12-24";
                added.push_back(writer.addTrack(row));
                fs::remove(file);
            }
            const std::string db = writer.dbPath();
            const seabass::infrastructure::onelibrary::SqlCipherLibrary lib;
            seabass::infrastructure::onelibrary::SqlCipherDb raw(lib, db, /*readOnly=*/false);
            raw.exec(seabass::infrastructure::onelibrary::oneLibraryKeyPragma(db));
            raw.exec("UPDATE content SET path = '/Contents/TWICE/Kept-444.mp3' WHERE content_id = "
                     + std::to_string(added.back()) + ";");
        }
        plus.reset();
        assert(ask(cleanupPlan(keptTwice, {three[1]}, false), "rekordbox") == Kept::TwoSpellings
               && "a kept copy listed in two spellings");
        assert(keptRowInPlusProblem(Kept::TwoSpellings)
                   == QStringLiteral("OneLibrary lists the copy to keep twice, spelled differently")
               && keptRowInPlusRemedy(Kept::TwoSpellings, true).contains(QStringLiteral("Export it from rekordbox"))
               && "is said in words of its own, not as a read that failed");

        // A removed row that is there with an empty path is still a row the
        // writer removes, so the kept copy is asked about.
        {
            seabass::infrastructure::onelibrary::OneLibraryCueWriter writer(seabass::pathToUtf8(root));
            const auto ids = writer.contentIdsForFile(three[1].filePath);
            assert(!ids.empty());
            const std::string db = writer.dbPath();
            {
                const seabass::infrastructure::onelibrary::SqlCipherLibrary lib;
                seabass::infrastructure::onelibrary::SqlCipherDb raw(lib, db, /*readOnly=*/false);
                raw.exec(seabass::infrastructure::onelibrary::oneLibraryKeyPragma(db));
                raw.exec("UPDATE content SET path = '' WHERE content_id = " + std::to_string(ids.front()) + ";");
            }
            seabass::infrastructure::onelibrary::OneLibraryCueWriter after(seabass::pathToUtf8(root));
            assert(after.keptRowForId(ids.front(), seabass::pathToUtf8(root.parent_path() / "Contents" / "UNLISTED" / "kept-444.mp3")) == Kept::NotListed
                   && "a removed row with an empty path asks about the kept copy");
        }
        std::error_code ec;
        fs::remove_all(root.parent_path(), ec);
        std::cout << "  cleanup-444-question: OneLibrary's answer for a plan\n";
    }

    // #444: two groups in one save, and Device Library Plus does not list
    // the copy one of them keeps. That group is left alone, before any of
    // it is written, with a note in words; the other is cleaned up. The
    // extra cue of the held group reaches no file: its plan is folded, so
    // its cues are its rows' (cleanup-444-held-writes-nothing asks about the
    // writes).
    {
        const fs::path root = freshCopy("seabass_cleanup_444_two_groups");
        const std::vector<Track> four = mirroredTracks(root, 4, true);
        assert(four.size() == 4);
        const Track keptButUnlisted = withAPathTheMirrorDoesNotKnow(four[3], "kept-444");
        const auto ordinary = cleanupChange(root, four[0], {four[1]}, false);
        const auto held = cleanupChange(root, keptButUnlisted, {four[2]}, true);
        const SaveLoopResult result = runMany(root, {ordinary, held});

        const std::string notes = result.notes.join(QStringLiteral(" | ")).toStdString();
        if (!result.error.isEmpty() || result.leftAloneIds != QStringList{held->id()}) {
            std::cerr << "cleanup-444-two-groups: " << result.error.toStdString() << " notes: " << notes << "\n";
        }
        assert(result.error.isEmpty() && "one group OneLibrary would refuse does not stop the save");
        assert(result.leftAloneIds == QStringList{held->id()} && "that group is left alone");
        assert(held->notesWhyLeftAlone() && !ordinary->notesWhyLeftAlone()
               && "and the summary points at its note, not at cue points");
        assert(result.appliedIds.contains(ordinary->id()) && !result.skippedIds.contains(ordinary->id())
               && "and the other is cleaned up");
        const std::string title = keptButUnlisted.title.empty() ? keptButUnlisted.filename : keptButUnlisted.title;
        assert(notes.find("Left \"" + title + "\" as it is: OneLibrary does not list the copy to keep, so removing "
                          "the others could lose the track there. The rest of the save goes on. Scan again to see how "
                          "the stick lists it now.")
                   != std::string::npos
               && "the note names it and says why");
        assert(notes.find("onelibrary:") == std::string::npos && notes.find("not listed there") == std::string::npos
               && "in words, not the database's");

        const auto rows = rekordboxRows(root);
        assert(rows.count(four[1].sourceId) == 0 && "the ordinary group's copy is gone");
        assert(rows.count(four[2].sourceId) == 1 && "the held group's copy stays");
        assert(sameCueCount(rows.at(four[3].sourceId), four[3]) && !hasCueAt(rows.at(four[3].sourceId), 13579.0)
               && "and no cue reached the copy it keeps");
        assert(waitsForDeletion(root, four[1].filePath) && !waitsForDeletion(root, four[2].filePath)
               && "only the ordinary group's copy waits for deletion");
        assert(seabass::infrastructure::onelibrary::OneLibraryCueWriter(seabass::pathToUtf8(root))
                   .hasTrackAtPath(four[2].filePath)
               && "and OneLibrary still lists the held group's copy");
        std::error_code ec;
        fs::remove_all(root.parent_path(), ec);
        std::cout << "  cleanup-444-two-groups: the group OneLibrary would refuse is left alone, the other saved\n";
    }

    // A group with two copies to remove, failing on the second: the
    // first has already had its line written into the stick's list of
    // files waiting to be deleted, and that line has to come back out
    // with the rest of the change. The manifest lives outside PIONEER,
    // where snapshot() cannot see it, which is why it is read directly.
    {
        const fs::path root = freshCopy("seabass_cleanup_two_doomed");
        const std::vector<Track> listed = mirroredTracks(root, 2, true);
        assert(listed.size() == 2);
        const std::vector<Track> three = mirroredTracks(root, 3, true);
        assert(three.size() == 3);
        const Track stray = withAPathTheMirrorDoesNotKnow(three[2], "first-doomed");
        setMirrorReadOnly(root, true);
        const auto before = snapshot(root);
        const std::string pendingBefore = pendingDeletionBytes(root);
        // The unlisted copy first, so it is fully applied (its manifest
        // line written) before the listed one reaches the mirror and
        // fails.
        const SaveLoopResult result = runOne(root, cleanupChange(root, listed[0], {stray, listed[1]}, false));
        setMirrorReadOnly(root, false);

        assert(!result.error.isEmpty() && "the second copy's mirror write failed, so the change did");
        assert(result.appliedIds.isEmpty());
        assert(snapshot(root) == before && "every file back as it was");
        const std::string pendingAfter = pendingDeletionBytes(root);
        if (pendingAfter != pendingBefore) {
            std::cerr << "cleanup-two-doomed: a rolled-back change left a file listed for deletion:\n"
                      << pendingAfter << "\n";
        }
        assert(pendingAfter == pendingBefore
               && "the first copy's pending-deletion line must come back out with the change");
        std::error_code ec;
        fs::remove_all(root.parent_path(), ec);
        std::cout << "  cleanup-two-doomed: a failure mid-group takes back the lines already written\n";
    }

    // Two rekordbox rows for one audio file: a duplicate group like any
    // other on that side, and one content row on the other, because
    // Device Library Plus is keyed on the path. The removal there would
    // be the survivor's own row replacing itself, which the writer
    // refuses -- rightly, and this must not turn into a failed save, or
    // that pair could never be cleaned up at all.
    {
        const fs::path root = freshCopy("seabass_cleanup_same_row");
        const std::vector<Track> pair = mirroredTracks(root, 3, false);
        assert(pair.size() == 3);
        Track doomed = pair[1];
        doomed.filePath = pair[0].filePath;  // a second row for the kept copy's file
        const Track &other = pair[2];         // a copy with a file of its own
        const auto before = snapshot(root);

        const SaveLoopResult result = runOne(root, cleanupChange(root, pair[0], {doomed, other}, false));
        if (!result.error.isEmpty()) {
            std::cerr << "cleanup-same-row: refused a group whose two rows are one row in the mirror: "
                      << result.error.toStdString() << "\n";
        }
        assert(result.error.isEmpty() && "one content row standing for both copies is nothing to remove");
        assert(result.appliedIds.size() == 1);
        assert(snapshot(root) != before && "and the rekordbox side really was cleaned up");
        // The removed row named the file the kept row names. Scheduling
        // it would put the track the DJ kept on the Delete Orphaned
        // Files page, where it would sit for good: the resolver will not
        // delete a file the library still references, and never clears
        // an entry it will not act on.
        assert(onlyThisWaitsForDeletion(root, other.filePath) && "the copy with its own file waits, alone");
        assert(!waitsForDeletion(root, pair[0].filePath)
               && "the file being kept is not scheduled for deletion");
        std::error_code ec;
        fs::remove_all(root.parent_path(), ec);
        std::cout << "  cleanup-same-row: two rows sharing one mirror row is not a refusal\n";
    }

    // The same file under a different spelling. Everything else in this
    // project that decides whether two paths name one file goes through
    // normalizedPathKey() -- a byte comparison here would miss a case
    // difference on Windows, or the decomposed spelling macOS hands back
    // from a directory read (which pending_deletion_applier.cpp
    // documents), and put the kept track on the deletion list.
    {
        const fs::path root = freshCopy("seabass_cleanup_same_file_spelling");
        const std::vector<Track> pair = mirroredTracks(root, 3, false);
        assert(pair.size() == 3);
        Track doomed = pair[1];
        doomed.filePath = pair[0].filePath;
        std::transform(doomed.filePath.begin(), doomed.filePath.end(), doomed.filePath.begin(),
                       [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
        assert(doomed.filePath != pair[0].filePath && "the fixture path must have letters to re-spell");
        const Track &other = pair[2];  // a copy with a file of its own

        const SaveLoopResult result = runOne(root, cleanupChange(root, pair[0], {doomed, other}, false));
        assert(result.error.isEmpty());
        assert(result.appliedIds.size() == 1);
        assert(onlyThisWaitsForDeletion(root, other.filePath) && "the copy with its own file waits, alone");
        assert(!waitsForDeletion(root, pair[0].filePath)
               && "the kept file is not scheduled under its own spelling");
        assert(!waitsForDeletion(root, doomed.filePath)
               && "nor under the other spelling of the same file");
        std::error_code ec;
        fs::remove_all(root.parent_path(), ec);
        std::cout << "  cleanup-same-file-spelling: one file spelled two ways is still one file\n";
    }

    // The same not-listed question on Library Health's side. Its broken
    // rows are rows in DeviceLibrary; whether Device Library Plus has
    // ever heard of the file is a separate matter, and on a real stick
    // usually it has not. That removal caught std::exception and failed
    // the change over it, so a repair on such a stick refused outright.
    {
        const fs::path root = freshCopy("seabass_repair_unlisted_broken");
        const std::vector<Track> pair = mirroredTracks(root, 2, false);
        assert(pair.size() == 2);
        putKeptFileOnStick(pair[0].filePath);
        const auto before = snapshot(root);

        LibraryConsistencyIssue issue;
        issue.kind = LibraryConsistencyIssue::Kind::Repairable;
        issue.survivor = pair[0];
        issue.brokenGroup = {withAPathTheMirrorDoesNotKnow(pair[1], "broken")};
        const SaveLoopResult result =
            runOne(root, std::make_shared<OnMadeUpPaths<RepairIssueChange>>(seabass::gui::pathToQString(root), issue, 1));
        assertNotLeftAlone("repair-unlisted-broken", result);

        if (!result.error.isEmpty()) {
            std::cerr << "repair-unlisted-broken: refused a broken row Device Library Plus never listed: "
                      << result.error.toStdString() << "\n";
        }
        assert(result.error.isEmpty() && "a broken row the mirror does not list is nothing to mirror");
        assert(result.appliedIds.size() == 1);
        assert(snapshot(root) != before && "and the repair really ran");
        std::error_code ec;
        fs::remove_all(root.parent_path(), ec);
        std::cout << "  repair-unlisted-broken: a broken row the mirror never listed is not a refusal\n";
    }

    // #444 on Library Health's side: Repair All with one repair whose kept
    // copy Device Library Plus does not list, beside an ordinary one. The
    // held repair merges a cue onto the copy it keeps, so a check that came
    // after that write would leave the cue behind.
    {
        const fs::path root = freshCopy("seabass_repair_444_mixed");
        const std::vector<Track> four = mirroredTracks(root, 4, true);
        assert(four.size() == 4);
        putKeptFileOnStick(four[0].filePath);
        LibraryConsistencyIssue ordinaryIssue;
        ordinaryIssue.kind = LibraryConsistencyIssue::Kind::Repairable;
        ordinaryIssue.survivor = four[0];
        ordinaryIssue.brokenGroup = {four[1]};
        LibraryConsistencyIssue heldIssue;
        heldIssue.kind = LibraryConsistencyIssue::Kind::Repairable;
        Track keptButUnlisted = withAPathTheMirrorDoesNotKnow(four[3], "kept-444");
        // The file check comes first, so this copy's file has to be on the
        // stick for the hold to be what stops the repair: an unlisted path
        // inside the scratch copy, which the mirror still does not know.
        keptButUnlisted.filePath = seabass::pathToUtf8(root.parent_path() / "Contents" / "UNLISTED" / "kept-444.mp3");
        putKeptFileOnStick(keptButUnlisted.filePath);
        heldIssue.survivor = keptButUnlisted;
        heldIssue.brokenGroup = {four[2]};
        heldIssue.survivorCues = four[3].cues;
        CuePoint extra;
        extra.kind = CuePoint::Kind::Memory;
        extra.positionMs = 24680.0;
        heldIssue.survivorCues.push_back(extra);
        const auto ordinary = std::make_shared<RepairIssueChange>(seabass::gui::pathToQString(root), ordinaryIssue, 2);
        const auto held = std::make_shared<OnMadeUpPaths<RepairIssueChange>>(seabass::gui::pathToQString(root), heldIssue, 2);
        const SaveLoopResult result = runMany(root, {held, ordinary});

        const std::string notes = result.notes.join(QStringLiteral(" | ")).toStdString();
        if (!result.appliedIds.contains(ordinary->id())) {
            std::cerr << "FAIL: repair-444-mixed: the ordinary repair was left alone, not applied; notes: " << notes << "\n";
            std::exit(1);
        }
        if (!result.error.isEmpty() || result.leftAloneIds != QStringList{held->id()}) {
            std::cerr << "repair-444-mixed: " << result.error.toStdString() << " notes: " << notes << "\n";
        }
        assert(result.error.isEmpty() && "one repair OneLibrary would refuse does not stop the save");
        assert(result.leftAloneIds == QStringList{held->id()} && "that repair is left alone");
        assert(held->notesWhyLeftAlone() && !ordinary->notesWhyLeftAlone()
               && "and the summary points at its note, not at cue points");
        assert(result.appliedIds.contains(ordinary->id()) && !result.skippedIds.contains(ordinary->id())
               && "and the ordinary one is done");
        assert(notes.find("Left \"" + keptButUnlisted.title + "\" as it is: OneLibrary does not list the copy to "
                          "keep, so removing the broken rows could lose the track there. The rest of the save goes on.")
                   != std::string::npos
               && "the note names it and says why");
        assert(notes.find("onelibrary:") == std::string::npos && notes.find("content row") == std::string::npos
               && "in words, not the database's");

        const auto rows = rekordboxRows(root);
        assert(rows.count(four[1].sourceId) == 0 && "the ordinary broken row is gone");
        assert(rows.count(four[2].sourceId) == 1 && "the held one stays");
        assert(sameCueCount(rows.at(four[3].sourceId), four[3]) && !hasCueAt(rows.at(four[3].sourceId), 24680.0)
               && "and no cue reached the copy it keeps");
        assert(seabass::infrastructure::onelibrary::OneLibraryCueWriter(seabass::pathToUtf8(root))
                   .hasTrackAtPath(four[2].filePath)
               && "and OneLibrary still lists the held broken row");
        std::error_code ec;
        fs::remove_all(root.parent_path(), ec);
        std::cout << "  repair-444-mixed: the repair OneLibrary would refuse is left alone, the other done\n";
    }

    std::cout << "mirror_failure_fails_the_change_test passed\n";
    return 0;
}
