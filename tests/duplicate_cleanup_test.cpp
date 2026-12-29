// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include <algorithm>
#include <cassert>
#include <chrono>
#include <iostream>

#include "domain/duplicate_cleanup.hpp"
#include "domain/local_restore.hpp"

using namespace seabass::domain;

namespace
{

Track makeTrack(std::string id, double duration, int bitrate, std::uint64_t sizeBytes, std::vector<CuePoint> cues = {})
{
    Track t;
    t.sourceId = std::move(id);
    t.filename = "song.mp3";
    t.durationSeconds = duration;
    t.bitrate = bitrate;
    t.fileSizeBytes = sizeBytes;
    t.cues = std::move(cues);
    return t;
}

// An audio file on the stick that no catalog references: no row, so no
// rating/comment/cues, and its title/artist/duration/bitrate come off
// the file itself.
Track makeStray(std::string id, double duration, int bitrate, std::uint64_t sizeBytes)
{
    Track t;
    t.sourceId = std::move(id);
    t.format = "disk";
    t.isUnreferenced = true;
    t.filename = "song.mp3";
    t.filePath = "/stick/Contents/song.mp3";
    t.durationSeconds = duration;
    t.bitrate = bitrate;
    t.fileSizeBytes = sizeBytes;
    return t;
}

bool hasTrack(const std::vector<Track> &tracks, const std::string &id)
{
    for (const auto &t : tracks) {
        if (t.sourceId == id) {
            return true;
        }
    }
    return false;
}

// The copies in these cases are taken as sample-aligned: measured, every
// one at 0 ms from the first. Lining copies up is duplicate_cue_shift_test's.
DuplicateGroup linedUp(DuplicateGroup group)
{
    group.cueShiftsMeasured = true;
    group.cueShifts.assign(group.tracks.size(), DuplicateGroup::CueShift{0, 0.0});
    return group;
}

}  // namespace

int main()
{
    // Higher bitrate, same duration -> that copy survives, no disagreement.
    {
        DuplicateGroup group{{makeTrack("a", 200.0, 128, 3'200'000), makeTrack("b", 200.0, 320, 8'000'000)}};
        auto plan = DuplicateCleanupPlanner::plan(linedUp(group));
        assert(plan.survivor.sourceId == "b");
        assert(plan.toRemove.size() == 1 && plan.toRemove[0].sourceId == "a");
        assert(!plan.differs);
        std::cout << "case 1 (higher bitrate survives, agree) OK\n";
    }

    // Higher-bitrate copy is meaningfully shorter -- quality and length
    // disagree on which is "best". Survivor is still the higher-bitrate
    // copy, but flagged for review rather than silently auto-applied.
    {
        DuplicateGroup group{{makeTrack("a", 200.0, 320, 8'000'000), makeTrack("b", 260.0, 128, 4'000'000)}};
        auto plan = DuplicateCleanupPlanner::plan(linedUp(group));
        assert(plan.survivor.sourceId == "a");
        assert(plan.differs);
        std::cout << "case 2 (quality vs length disagree -> differs=true) OK\n";
    }

    // Bitrate unknown on both -- falls back to duration, never flagged
    // as "differs" since there's no real quality signal to disagree with.
    {
        DuplicateGroup group{{makeTrack("a", 200.0, 0, 3'000'000), makeTrack("b", 260.0, 0, 3'500'000)}};
        auto plan = DuplicateCleanupPlanner::plan(linedUp(group));
        assert(plan.survivor.sourceId == "b");
        assert(!plan.differs);
        std::cout << "case 3 (bitrate unknown -> falls back to duration, never differs) OK\n";
    }

    // Cue merging: the survivor's own cues are kept as-is; a hot cue in
    // a different slot and a memory cue far from any existing one are
    // added from the removed copy; a colliding hot cue slot and a
    // near-duplicate memory cue are NOT duplicated.
    {
        std::vector<CuePoint> survivorCues = {
            CuePoint{CuePoint::Kind::Hot, 1, 1000.0, "#FF0000", "drop"},
            CuePoint{CuePoint::Kind::Memory, 0, 5000.0, "", ""},
        };
        std::vector<CuePoint> removedCues = {
            CuePoint{CuePoint::Kind::Hot, 1, 1500.0, "#00FF00", "different position, same slot"},  // slot taken, dropped
            CuePoint{CuePoint::Kind::Hot, 2, 2000.0, "#0000FF", "new slot"},                        // added
            CuePoint{CuePoint::Kind::Memory, 0, 5100.0, "", ""},                                    // near-duplicate, dropped
            CuePoint{CuePoint::Kind::Memory, 0, 40000.0, "", ""},                                   // far away, added
        };
        DuplicateGroup group{{makeTrack("a", 200.0, 320, 8'000'000, survivorCues),
                               makeTrack("b", 200.0, 128, 3'000'000, removedCues)}};
        auto plan = DuplicateCleanupPlanner::plan(linedUp(group));
        assert(plan.survivor.sourceId == "a");
        assert(plan.mergedCuesForSurvivor.size() == 4);  // 2 original + hot slot 2 + far memory cue
        std::cout << "case 4 (cue merge: adds gaps, never duplicates) OK\n";
    }

    // Degenerate single-track group -- survivor is that track, nothing
    // to remove.
    {
        DuplicateGroup group{{makeTrack("solo", 200.0, 320, 8'000'000)}};
        auto plan = DuplicateCleanupPlanner::plan(linedUp(group));
        assert(plan.survivor.sourceId == "solo");
        assert(plan.toRemove.empty());
        assert(!plan.differs);
        std::cout << "case 5 (single-track group: nothing to remove) OK\n";
    }

    // Tie on bitrate -- longer duration wins the tie-break.
    {
        DuplicateGroup group{{makeTrack("a", 200.0, 320, 8'000'000), makeTrack("b", 210.0, 320, 8'100'000)}};
        auto plan = DuplicateCleanupPlanner::plan(linedUp(group));
        assert(plan.survivor.sourceId == "b");
        assert(hasTrack(plan.toRemove, "a"));
        std::cout << "case 6 (tied bitrate -> longer duration wins tie-break) OK\n";
    }

    // Propagation is a per-field "fill a gap", not a merge: survivor
    // ("a", higher bitrate) is missing bpm/key/artwork entirely; the
    // removed copy ("b") has all three. Each should carry forward, with
    // "b" recorded as the donor for each.
    {
        Track a = makeTrack("a", 200.0, 320, 8'000'000);
        Track b = makeTrack("b", 200.0, 128, 3'000'000);
        b.bpm = 128.0;
        b.key = "Fm";
        b.artworkPath = "/stick/art/b.jpg";
        DuplicateGroup group{{a, b}};
        auto plan = DuplicateCleanupPlanner::plan(linedUp(group));
        assert(plan.survivor.sourceId == "a");
        assert(plan.bpmForSurvivor.has_value() && *plan.bpmForSurvivor == 128.0);
        assert(plan.bpmDonorSourceId == "b");
        assert(plan.keyForSurvivor.has_value() && *plan.keyForSurvivor == "Fm");
        assert(plan.keyDonorSourceId == "b");
        assert(plan.artworkPathForSurvivor.has_value() && *plan.artworkPathForSurvivor == "/stick/art/b.jpg");
        assert(plan.artworkDonorSourceId == "b");
        std::cout << "case 7 (bpm/key/artwork propagate from donor when survivor lacks them) OK\n";
    }

    // Survivor already has bpm/key/artwork -- nothing propagates, even
    // though another copy also has values (there's no gap to fill).
    {
        Track a = makeTrack("a", 200.0, 320, 8'000'000);
        a.bpm = 174.0;
        a.key = "Am";
        a.artworkPath = "/stick/art/a.jpg";
        Track b = makeTrack("b", 200.0, 128, 3'000'000);
        b.bpm = 128.0;
        b.key = "Fm";
        b.artworkPath = "/stick/art/b.jpg";
        DuplicateGroup group{{a, b}};
        auto plan = DuplicateCleanupPlanner::plan(linedUp(group));
        assert(plan.survivor.sourceId == "a");
        assert(!plan.bpmForSurvivor.has_value());
        assert(!plan.keyForSurvivor.has_value());
        assert(!plan.artworkPathForSurvivor.has_value());
        std::cout << "case 8 (survivor already has bpm/key/artwork: nothing propagates) OK\n";
    }

    // #506: a survivor whose key reads empty because export.pdb could not
    // read it has a key; the save's fill writes only over none, so none is
    // planned. The other gaps still fill. The removed copy holds the only
    // key that reads, so the plan says so (the page starts it unticked).
    {
        Track a = makeTrack("a", 200.0, 320, 8'000'000);
        a.namesUnread = true;
        a.keyUnread = true;
        Track b = makeTrack("b", 200.0, 128, 3'000'000);
        b.bpm = 128.0;
        b.key = "Fm";
        DuplicateGroup group{{a, b}};
        auto plan = DuplicateCleanupPlanner::plan(linedUp(group));
        assert(plan.survivor.sourceId == "a");
        assert(!plan.keyForSurvivor.has_value() && plan.keyDonorSourceId.empty());
        assert(plan.bpmForSurvivor.has_value());
        assert(plan.keyUnreadOnSurvivor);
        std::cout << "case 8b (a key that could not be read is not a gap to fill) OK\n";
    }

    // #506: only the survivor's artist is unread; it truly has no key, so
    // the removed copy's key fills it as before, and nothing is held back.
    {
        Track a = makeTrack("a", 200.0, 320, 8'000'000);
        a.namesUnread = true;
        Track b = makeTrack("b", 200.0, 128, 3'000'000);
        b.key = "Fm";
        DuplicateGroup group{{a, b}};
        auto plan = DuplicateCleanupPlanner::plan(linedUp(group));
        assert(plan.survivor.sourceId == "a");
        assert(plan.keyForSurvivor.has_value() && *plan.keyForSurvivor == "Fm" && plan.keyDonorSourceId == "b");
        assert(!plan.keyUnreadOnSurvivor);
        std::cout << "case 8c (an unread artist leaves the key a gap to fill) OK\n";
    }

    // #508: the survivor's cover could not be read from export.pdb. Its
    // row names one, so the save writes no other over it: a takeover
    // planned here would be counted as done and never happen.
    {
        Track a = makeTrack("a", 200.0, 320, 8'000'000);
        a.artworkUnread = true;
        Track b = makeTrack("b", 200.0, 128, 3'000'000);
        b.artworkPath = "/stick/PIONEER/Artwork/00001/b1.jpg";
        DuplicateGroup group{{a, b}};
        auto plan = DuplicateCleanupPlanner::plan(linedUp(group));
        assert(plan.survivor.sourceId == "a");
        assert(!plan.artworkPathForSurvivor.has_value() && plan.artworkDonorSourceId.empty());
        std::cout << "case 8d (a cover that could not be read is not a gap to fill) OK\n";
    }

    // #508, the review's S5: a copy to remove whose comment could not be
    // read from export.pdb reads as having none, so nothing seemed at risk.
    // Its comment is not known: removing it may lose one.
    {
        Track a = makeTrack("a", 200.0, 320, 8'000'000);
        Track b = makeTrack("b", 200.0, 128, 3'000'000);
        b.commentUnread = true;
        DuplicateGroup group{{a, b}};
        auto plan = DuplicateCleanupPlanner::plan(linedUp(group));
        assert(plan.survivor.sourceId == "a");
        assert(plan.hasUnpreservableDataAtRisk && "a comment that did not read is not \"no comment\"");
        std::cout << "case 8e (an unread comment on a copy to remove is at risk) OK\n";
    }

    // Neither copy has bpm/key/artwork -- nothing to propagate, no crash.
    {
        DuplicateGroup group{{makeTrack("a", 200.0, 320, 8'000'000), makeTrack("b", 200.0, 128, 3'000'000)}};
        auto plan = DuplicateCleanupPlanner::plan(linedUp(group));
        assert(!plan.bpmForSurvivor.has_value());
        assert(!plan.keyForSurvivor.has_value());
        assert(!plan.artworkPathForSurvivor.has_value());
        std::cout << "case 9 (neither copy has bpm/key/artwork: nothing propagates) OK\n";
    }

    // An Engine survivor gets no cover propagated: nothing in the Engine
    // apply writes one, and planning it made the save count a propagation
    // that never happened. Bpm and key still go.
    {
        Track a = makeTrack("a", 200.0, 320, 8'000'000);
        Track b = makeTrack("b", 200.0, 128, 3'000'000);
        a.format = "engine";
        b.format = "engine";
        b.bpm = 128.0;
        b.artworkPath = "/home/user/Seabass/metadata/engine-artwork/u/at-x/cover.jpg";
        DuplicateGroup group{{a, b}};
        auto plan = DuplicateCleanupPlanner::plan(linedUp(group));
        assert(plan.survivor.sourceId == "a");
        assert(plan.bpmForSurvivor.has_value());
        assert(!plan.artworkPathForSurvivor.has_value());
        assert(plan.artworkDonorSourceId.empty());
        std::cout << "case 9b (an Engine survivor gets no cover planned) OK\n";
    }

    // Play counts are added up onto the survivor: each copy was played in
    // its own right. A difference is merged, never a warning.
    {
        Track a = makeTrack("a", 200.0, 320, 8'000'000);
        a.playCount = 7;
        Track b = makeTrack("b", 200.0, 128, 3'000'000);
        b.playCount = 5;
        Track c = makeTrack("c", 200.0, 128, 3'000'000);
        DuplicateGroup group{{a, b, c}};
        auto plan = DuplicateCleanupPlanner::plan(linedUp(group));
        assert(plan.survivor.sourceId == "a");
        assert(plan.playCountForSurvivor.has_value() && *plan.playCountForSurvivor == 12);
        assert(!plan.hasUnpreservableDataAtRisk);
        std::cout << "case 9b (play counts are added up onto the survivor, with no warning) OK\n";
    }

    // Only the survivor was played: nothing to add, nothing to write.
    {
        Track a = makeTrack("a", 200.0, 320, 8'000'000);
        a.playCount = 7;
        Track b = makeTrack("b", 200.0, 128, 3'000'000);
        DuplicateGroup group{{a, b}};
        auto plan = DuplicateCleanupPlanner::plan(linedUp(group));
        assert(plan.survivor.sourceId == "a");
        assert(!plan.playCountForSurvivor.has_value());
        std::cout << "case 9c (nothing to add when only the survivor was played) OK\n";
    }

    // Last played: the latest of any copy, and only when later than the
    // survivor's own.
    {
        using namespace std::chrono;
        const auto t0 = system_clock::time_point(seconds(1'700'000'000));
        Track a = makeTrack("a", 200.0, 320, 8'000'000);
        a.lastPlayedAt = t0;
        Track b = makeTrack("b", 200.0, 128, 3'000'000);
        b.lastPlayedAt = t0 + hours(48);
        Track c = makeTrack("c", 200.0, 128, 3'000'000);
        c.lastPlayedAt = t0 + hours(24);
        auto plan = DuplicateCleanupPlanner::plan(linedUp(DuplicateGroup{{a, b, c}}));
        assert(plan.survivor.sourceId == "a");
        assert(plan.lastPlayedAtForSurvivor.has_value() && *plan.lastPlayedAtForSurvivor == t0 + hours(48));
        Track d = makeTrack("d", 200.0, 128, 3'000'000);
        d.lastPlayedAt = t0 - hours(1);
        auto older = DuplicateCleanupPlanner::plan(linedUp(DuplicateGroup{{a, d}}));
        assert(!older.lastPlayedAtForSurvivor.has_value());
        std::cout << "case 9d (last played is the latest of any copy) OK\n";
    }

    // hasUnpreservableDataAtRisk: two copies with genuinely different
    // ratings -- real data that would be silently lost, distinct from
    // (and independent of) `differs`.
    {
        Track a = makeTrack("a", 200.0, 320, 8'000'000);
        a.rating = 5;
        Track b = makeTrack("b", 200.0, 128, 3'000'000);
        b.rating = 2;
        DuplicateGroup group{{a, b}};
        auto plan = DuplicateCleanupPlanner::plan(linedUp(group));
        assert(plan.hasUnpreservableDataAtRisk);
        assert(!plan.differs);
        std::cout << "case 10 (differing ratings -> hasUnpreservableDataAtRisk, not differs) OK\n";
    }

    // Only one copy has a rating (the other has none set) -- nothing to
    // lose, since there's only ever one real value in the group.
    {
        Track a = makeTrack("a", 200.0, 320, 8'000'000);
        a.rating = 5;
        Track b = makeTrack("b", 200.0, 128, 3'000'000);
        DuplicateGroup group{{a, b}};
        auto plan = DuplicateCleanupPlanner::plan(linedUp(group));
        assert(!plan.hasUnpreservableDataAtRisk);
        std::cout << "case 11 (only one copy has a rating: not at risk) OK\n";
    }

    // Both copies agree on rating/comment -- not at risk either.
    {
        Track a = makeTrack("a", 200.0, 320, 8'000'000);
        a.rating = 4;
        a.comment = "banger";
        Track b = makeTrack("b", 200.0, 128, 3'000'000);
        b.rating = 4;
        b.comment = "banger";
        DuplicateGroup group{{a, b}};
        auto plan = DuplicateCleanupPlanner::plan(linedUp(group));
        assert(!plan.hasUnpreservableDataAtRisk);
        std::cout << "case 12 (agreeing rating/comment: not at risk) OK\n";
    }

    // A differing comment trips the flag too, not just rating.
    {
        Track a = makeTrack("a", 200.0, 320, 8'000'000);
        a.comment = "keeper";
        Track b = makeTrack("b", 200.0, 128, 3'000'000);
        b.comment = "meh";
        DuplicateGroup group{{a, b}};
        auto plan = DuplicateCleanupPlanner::plan(linedUp(group));
        assert(plan.hasUnpreservableDataAtRisk);
        std::cout << "case 13 (differing comment -> hasUnpreservableDataAtRisk) OK\n";
    }
    // Play counts and last-played timestamps do NOT trip it, on purpose.
    // They are per-application counters: rekordbox keeps a running count,
    // Engine keeps only the timestamp of the last play, and the same
    // track routinely carries both. Comparing them across library types
    // asks a question with no answer, and treating the non-answer as
    // "data at risk" held back 57 audio files on a real stick where 2 was
    // the honest number. See duplicate_cleanup.cpp's own comment.
    {
        Track a = makeTrack("a", 200.0, 320, 8'000'000);
        a.playCount = 10;
        Track b = makeTrack("b", 200.0, 128, 3'000'000);
        b.playCount = 3;
        DuplicateGroup group{{a, b}};
        auto plan = DuplicateCleanupPlanner::plan(linedUp(group));
        assert(!plan.hasUnpreservableDataAtRisk);
        std::cout << "case 14 (differing playCount alone does NOT flag) OK\n";
    }
    {
        Track a = makeTrack("a", 200.0, 320, 8'000'000);
        a.lastPlayedAt = std::chrono::system_clock::time_point{std::chrono::seconds{1000}};
        Track b = makeTrack("b", 200.0, 128, 3'000'000);
        b.lastPlayedAt = std::chrono::system_clock::time_point{std::chrono::seconds{2000}};
        DuplicateGroup group{{a, b}};
        auto plan = DuplicateCleanupPlanner::plan(linedUp(group));
        assert(!plan.hasUnpreservableDataAtRisk);
        std::cout << "case 15 (differing lastPlayedAt alone does NOT flag) OK\n";
    }
    // ...but a rating still does, even alongside differing play counts:
    // dropping the counters must not have dropped the real signal too.
    {
        Track a = makeTrack("a", 200.0, 320, 8'000'000);
        a.rating = 5;
        a.playCount = 10;
        Track b = makeTrack("b", 200.0, 128, 3'000'000);
        b.rating = 2;
        b.playCount = 3;
        DuplicateGroup group{{a, b}};
        auto plan = DuplicateCleanupPlanner::plan(linedUp(group));
        assert(plan.hasUnpreservableDataAtRisk);
        std::cout << "case 15b (rating still flags alongside play counts) OK\n";
    }

    // `differs` (quality/length disagreement) and
    // `hasUnpreservableDataAtRisk` (per-copy DJ data disagreement) are
    // genuinely independent flags: this group differs on quality/length
    // but agrees on every DJ-data field, so only `differs` should be set.
    {
        Track a = makeTrack("a", 200.0, 320, 8'000'000);  // higher bitrate, shorter
        a.rating = 4;
        Track b = makeTrack("b", 260.0, 128, 4'000'000);  // lower bitrate, longer
        b.rating = 4;
        DuplicateGroup group{{a, b}};
        auto plan = DuplicateCleanupPlanner::plan(linedUp(group));
        assert(plan.differs);
        assert(!plan.hasUnpreservableDataAtRisk);
        std::cout << "case 16 (differs without hasUnpreservableDataAtRisk: flags are independent) OK\n";
    }

    // Regression test for a real bug found in review: case 11 above
    // ("only one copy has a rating -- not at risk") happens to put the
    // rated track on the higher-bitrate copy, which is also the
    // survivor -- so it can't tell "only the survivor has it" (safe)
    // apart from "only a copy about to be REMOVED has it" (a real,
    // silent loss). Here the LOWER-bitrate (doomed) copy is the one
    // with the rating; the higher-bitrate (survivor) copy has none.
    // Must be flagged: cleanup would keep the unrated survivor and
    // discard the only rating that ever existed for this track.
    {
        Track a = makeTrack("a", 200.0, 320, 8'000'000);  // higher bitrate -> survivor, no rating
        Track b = makeTrack("b", 200.0, 128, 3'000'000);  // lower bitrate -> doomed, has a rating
        b.rating = 5;
        DuplicateGroup group{{a, b}};
        auto plan = DuplicateCleanupPlanner::plan(linedUp(group));
        assert(plan.survivor.sourceId == "a");
        assert(plan.hasUnpreservableDataAtRisk);
        std::cout << "case 17 (only a DOOMED copy has a rating: flagged as at risk, not silently kept) OK\n";
    }

    // --- unreferenced files ------------------------------------------
    //
    // A stray file may not be the survivor while any catalogued copy is
    // in the group, even when it is the better copy by every normal
    // rule. Keeping it would leave the catalog pointing at the file we
    // then delete; repointing the row at the survivor is a different and
    // much larger feature.
    {
        Track catalogued = makeTrack("row", 200.0, 128, 3'000'000);
        Track stray = makeStray("/stick/Contents/song.mp3", 200.0, 320, 8'000'000);
        DuplicateGroup group{{catalogued, stray}};
        auto plan = DuplicateCleanupPlanner::plan(linedUp(group));
        assert(plan.survivor.sourceId == "row");
        assert(plan.unreferencedFilesToDelete.size() == 1);
        assert(plan.unreferencedFilesToDelete[0].sourceId == "/stick/Contents/song.mp3");
        assert(plan.unreferencedFilesHeldBack.empty());
        // The commonest shape on a real stick, and the reason applying
        // it needs no write session at all: the only removal is a file,
        // and a stray carries nothing to propagate onto the survivor.
        // cleanup_controller's writesToCatalog() reads exactly these
        // three facts, so if the planner ever starts propagating from a
        // stray, this is what says so.
        assert(plan.mergedCuesForSurvivor.size() == plan.survivor.cues.size());
        assert(!plan.bpmForSurvivor && !plan.keyForSurvivor && !plan.artworkPathForSurvivor);
        assert(std::none_of(plan.toRemove.begin(), plan.toRemove.end(),
                             [](const Track &t) { return !t.isUnreferenced; }));
        std::cout << "case 18 (a catalogued copy outranks a better stray file; nothing to write) OK\n";
    }

    // ...but a group of only stray files is a real case -- several
    // copies of a track that fell out of every catalog. Collapse it to
    // the best one; what survives is a re-import candidate, not a
    // deletion candidate, and is not listed for deletion.
    {
        DuplicateGroup group{{makeStray("/stick/Contents/a.mp3", 200.0, 128, 3'000'000),
                               makeStray("/stick/Contents/b.mp3", 200.0, 320, 8'000'000)}};
        auto plan = DuplicateCleanupPlanner::plan(linedUp(group));
        assert(plan.survivor.sourceId == "/stick/Contents/b.mp3");
        assert(plan.unreferencedFilesToDelete.size() == 1);
        assert(plan.unreferencedFilesToDelete[0].sourceId == "/stick/Contents/a.mp3");
        std::cout << "case 19 (an all-stray group collapses to its best copy) OK\n";
    }

    // A catalogued copy that is not the survivor loses a database row,
    // not a file -- it must never appear in either stray list.
    {
        DuplicateGroup group{{makeTrack("a", 200.0, 320, 8'000'000), makeTrack("b", 200.0, 128, 3'000'000)}};
        auto plan = DuplicateCleanupPlanner::plan(linedUp(group));
        assert(plan.toRemove.size() == 1);
        assert(plan.unreferencedFilesToDelete.empty());
        assert(plan.unreferencedFilesHeldBack.empty());
        std::cout << "case 20 (catalogued removals are rows, never file deletions) OK\n";
    }

    // An estimated duration holds back every stray in the group, not
    // just the file whose length was guessed: the group was formed on
    // that guess, so it is the grouping that is in doubt. Here the
    // estimate is on the CATALOGUED copy and the stray is exact --
    // still held back, because the two may not be the same track.
    {
        Track catalogued = makeTrack("row", 200.0, 128, 3'000'000);
        catalogued.durationIsEstimated = true;
        Track stray = makeStray("/stick/Contents/song.mp3", 201.0, 128, 3'000'000);
        DuplicateGroup group{{catalogued, stray}};
        auto plan = DuplicateCleanupPlanner::plan(linedUp(group));
        assert(plan.survivor.sourceId == "row");
        assert(plan.unreferencedFilesToDelete.empty());
        assert(plan.unreferencedFilesHeldBack.size() == 1);
        std::cout << "case 21 (an estimated duration anywhere in the group holds every stray back) OK\n";
    }

    // `differs` -- quality and length disagree, which is how a
    // deliberately different edit shows up -- holds strays back too:
    // the file may not be a copy of this track at all.
    {
        Track catalogued = makeTrack("row", 200.0, 320, 8'000'000);
        Track stray = makeStray("/stick/Contents/song.mp3", 260.0, 128, 4'000'000);
        DuplicateGroup group{{catalogued, stray}};
        auto plan = DuplicateCleanupPlanner::plan(linedUp(group));
        assert(plan.differs);
        assert(plan.unreferencedFilesToDelete.empty());
        assert(plan.unreferencedFilesHeldBack.size() == 1);
        std::cout << "case 22 (a `differs` group holds its strays back) OK\n";
    }

    // The decision this feature turned on: hasUnpreservableDataAtRisk
    // does NOT hold a stray file back. Two catalogued rows disagree on a
    // rating, which is real and holds the row-level cleanup back -- but
    // the stray has no row and carries no rating, so deleting the file
    // loses nothing the flag protects. On a real stick this coupling
    // held back 2 of 632 stray files over a disagreement neither was
    // party to (57 of them before play counts stopped counting).
    {
        Track a = makeTrack("a", 200.0, 320, 8'000'000);
        a.rating = 5;
        Track b = makeTrack("b", 200.0, 128, 3'000'000);
        b.rating = 2;
        Track stray = makeStray("/stick/Contents/song.mp3", 200.0, 192, 4'000'000);
        DuplicateGroup group{{a, b, stray}};
        auto plan = DuplicateCleanupPlanner::plan(linedUp(group));
        assert(plan.hasUnpreservableDataAtRisk);
        assert(plan.survivor.sourceId == "a");
        assert(plan.unreferencedFilesToDelete.size() == 1);
        assert(plan.unreferencedFilesToDelete[0].sourceId == "/stick/Contents/song.mp3");
        assert(plan.unreferencedFilesHeldBack.empty());
        std::cout << "case 23 (data at risk on catalog rows does not hold a stray file back) OK\n";
    }

    // A stray can never be the reason for that flag: it has nowhere to
    // have stored a rating or a comment.
    {
        Track catalogued = makeTrack("row", 200.0, 320, 8'000'000);
        Track stray = makeStray("/stick/Contents/song.mp3", 200.0, 128, 3'000'000);
        DuplicateGroup group{{catalogued, stray}};
        auto plan = DuplicateCleanupPlanner::plan(linedUp(group));
        assert(!plan.hasUnpreservableDataAtRisk);
        std::cout << "case 24 (a stray file never trips hasUnpreservableDataAtRisk) OK\n";
    }

    // --- one file, written in several formats -------------------------
    //
    // Removing a copy drops its row from every format that carries it,
    // and each of those removals repoints that format's playlists at the
    // surviving file -- which needs the survivor to be carried there
    // too. When it is, the group is ordinary.
    {
        Track keep = makeTrack("rb-1", 200.0, 320, 8'000'000);
        keep.filePath = "/stick/Contents/a.mp3";
        keep.catalogRows = {{"rekordbox", "rb-1"}, {"engine", "en-1"}, {"onelibrary", "ol-1"}};
        Track drop = makeTrack("rb-2", 200.0, 128, 3'000'000);
        drop.filePath = "/stick/Contents/a-1.mp3";
        drop.catalogRows = {{"rekordbox", "rb-2"}, {"engine", "en-2"}};
        DuplicateGroup group{{keep, drop}};
        auto plan = DuplicateCleanupPlanner::plan(linedUp(group));
        assert(plan.survivor.sourceId == "rb-1");
        assert(!plan.wouldStrandAFormat);
        assert(plan.toRemove.size() == 1 && plan.toRemove[0].catalogRows.size() == 2);
        std::cout << "case 25 (a copy carries every format's row that must go with it) OK\n";
    }

    // But when the doomed copy is written somewhere the survivor is not,
    // the formats have already diverged, and dropping that row would
    // take the recording out of that format altogether -- leaving them
    // further apart. Nothing here can repoint it, so the group is held,
    // not merely unchecked.
    {
        Track keep = makeTrack("rb-1", 200.0, 320, 8'000'000);
        keep.filePath = "/stick/Contents/a.mp3";
        keep.catalogRows = {{"rekordbox", "rb-1"}};
        Track drop = makeTrack("en-2", 200.0, 128, 3'000'000);
        drop.filePath = "/stick/Contents/a-1.mp3";
        drop.catalogRows = {{"engine", "en-2"}};
        DuplicateGroup group{{keep, drop}};
        auto plan = DuplicateCleanupPlanner::plan(linedUp(group));
        assert(plan.survivor.sourceId == "rb-1");
        assert(plan.wouldStrandAFormat);
        std::cout << "case 26 (a removal that would strand a format is held) OK\n";
    }

    // A caller working one format at a time sets no catalogRows at all,
    // and must see exactly the behaviour it always did.
    {
        DuplicateGroup group{{makeTrack("a", 200.0, 320, 8'000'000), makeTrack("b", 200.0, 128, 3'000'000)}};
        auto plan = DuplicateCleanupPlanner::plan(linedUp(group));
        assert(!plan.wouldStrandAFormat);
        std::cout << "case 27 (no catalogRows: the rule cannot fire) OK\n";
    }

    // catalogsWrittenBy(): which catalogs a plan's removals actually
    // live in. This is what lets a writer refuse a plan it can only
    // partly apply, so it has to be exact about the two edge shapes --
    // a stray file (no catalog at all) and a collapsed file (several).
    {
        // Uncollapsed: each row is its own track, one catalog.
        DuplicateGroup group{{makeTrack("a", 200.0, 320, 3'000'000), makeTrack("b", 200.0, 256, 2'500'000)}};
        group.tracks[0].format = "engine";
        group.tracks[1].format = "engine";
        auto plan = DuplicateCleanupPlanner::plan(linedUp(group));
        auto catalogs = catalogsWrittenBy(plan);
        assert(catalogs.size() == 1);
        assert(catalogs[0] == "engine");
        std::cout << "case 20 (uncollapsed plan writes one catalog) OK\n";
    }
    {
        // Collapsed: the doomed copy is one file with rows in three
        // catalogs, and removing it means removing all three.
        DuplicateGroup group{{makeTrack("keep", 200.0, 320, 3'000'000), makeTrack("drop", 200.0, 256, 2'500'000)}};
        group.tracks[0].format = "rekordbox";
        group.tracks[1].format = "rekordbox";
        group.tracks[1].catalogRows = {{"rekordbox", "drop"}, {"engine", "e7"}, {"onelibrary", "o9"}};
        auto plan = DuplicateCleanupPlanner::plan(linedUp(group));
        auto catalogs = catalogsWrittenBy(plan);
        assert(catalogs.size() == 3);
        assert(catalogs[0] == "rekordbox");
        assert(std::find(catalogs.begin(), catalogs.end(), "engine") != catalogs.end());
        assert(std::find(catalogs.begin(), catalogs.end(), "onelibrary") != catalogs.end());
        std::cout << "case 21 (a collapsed file names every catalog it is in) OK\n";
    }
    {
        // A stray file is in no catalog, so removing it writes to none.
        DuplicateGroup group{{makeTrack("keep", 200.0, 320, 3'000'000), makeTrack("stray", 200.0, 256, 2'500'000)}};
        group.tracks[0].format = "engine";
        group.tracks[1].format = "engine";
        group.tracks[1].isUnreferenced = true;
        auto plan = DuplicateCleanupPlanner::plan(linedUp(group));
        assert(catalogsWrittenBy(plan).empty());
        std::cout << "case 22 (a stray file writes to no catalog) OK\n";
    }

    // --- writeTargetsFor: the per-format ids a multi-catalog save needs ---

    // The ordinary uncollapsed case. Every row is its own track, so the
    // one format in play answers with its own ids and every other format
    // answers with nothing at all -- not with the ids it does not own.
    {
        DuplicateGroup group{{makeTrack("a", 200.0, 320, 8'000'000), makeTrack("b", 200.0, 128, 3'000'000)}};
        group.tracks[0].format = "rekordbox";
        group.tracks[1].format = "rekordbox";
        auto plan = DuplicateCleanupPlanner::plan(linedUp(group));

        auto rekordbox = writeTargetsFor(plan, "rekordbox");
        assert(rekordbox.survivorSourceId == plan.survivor.sourceId);
        assert(rekordbox.doomedSourceIds.size() == 1);
        assert(rekordbox.doomedSourceIds[0] == plan.toRemove[0].sourceId);
        assert(canWriteWholeCatalog(rekordbox));
        assert(!hasNoWork(rekordbox));

        auto engine = writeTargetsFor(plan, "engine");
        assert(engine.survivorSourceId.empty());
        assert(engine.doomedSourceIds.empty());
        assert(hasNoWork(engine));
        // Nothing to do is not the same as unsafe: a catalog with no rows
        // in this plan is simply not this plan's business.
        assert(canWriteWholeCatalog(engine));
        std::cout << "case 23 (an uncollapsed plan answers for its own format only) OK\n";
    }

    // A collapsed file: one file, a row in each catalog, different ids.
    // Handing rekordbox's id to Engine's writer is the bug this exists to
    // prevent, so each format must answer with its own.
    {
        DuplicateGroup group{{makeTrack("a", 200.0, 320, 8'000'000), makeTrack("b", 200.0, 128, 3'000'000)}};
        group.tracks[0].format = "rekordbox";
        group.tracks[0].catalogRows = {{"rekordbox", "rb-keep"}, {"engine", "en-keep"}};
        group.tracks[1].format = "rekordbox";
        group.tracks[1].catalogRows = {{"rekordbox", "rb-drop"}, {"engine", "en-drop"}};
        auto plan = DuplicateCleanupPlanner::plan(linedUp(group));

        auto rekordbox = writeTargetsFor(plan, "rekordbox");
        assert(rekordbox.survivorSourceId == "rb-keep");
        assert(rekordbox.doomedSourceIds == std::vector<std::string>{"rb-drop"});

        auto engine = writeTargetsFor(plan, "engine");
        assert(engine.survivorSourceId == "en-keep");
        assert(engine.doomedSourceIds == std::vector<std::string>{"en-drop"});

        // The ids must actually differ per format, or this test would
        // pass just as well against a writer that used one id everywhere.
        assert(rekordbox.survivorSourceId != engine.survivorSourceId);
        assert(rekordbox.doomedSourceIds[0] != engine.doomedSourceIds[0]);
        assert(canWriteWholeCatalog(rekordbox) && canWriteWholeCatalog(engine));
        std::cout << "case 24 (a collapsed file answers with each catalog's own ids) OK\n";
    }

    // One catalog listing the doomed file twice, as exportLibrary.db
    // does. Both rows are the file's, so both go; removing only the first
    // left the file listed in Device Library Plus.
    {
        DuplicateGroup group{{makeTrack("a", 200.0, 320, 8'000'000), makeTrack("b", 200.0, 128, 3'000'000)}};
        group.tracks[0].format = "rekordbox";
        group.tracks[0].catalogRows = {{"rekordbox", "rb-keep"}, {"onelibrary", "ol-keep"}, {"onelibrary", "ol-keep-2"}};
        group.tracks[1].format = "rekordbox";
        group.tracks[1].catalogRows = {{"rekordbox", "rb-drop"}, {"onelibrary", "ol-drop"}, {"onelibrary", "ol-drop-2"}};
        auto plan = DuplicateCleanupPlanner::plan(linedUp(group));

        auto onelibrary = writeTargetsFor(plan, "onelibrary");
        assert(onelibrary.survivorSourceId == "ol-keep");
        assert((onelibrary.doomedSourceIds == std::vector<std::string>{"ol-drop", "ol-drop-2"}));
        assert((rowIdsIn(plan.toRemove[0], "onelibrary") == std::vector<std::string>{"ol-drop", "ol-drop-2"}));
        assert(rowIdsIn(plan.toRemove[0], "engine").empty());
        std::cout << "case 24b (a file listed twice in one catalog has both rows removed) OK\n";
    }

    // The unsafe shape: the doomed copy has an Engine row, the survivor
    // does not. Engine cannot be written -- there is no id to repoint its
    // playlists at -- and the planner must already have refused the whole
    // plan. Asserting both together is the point: the per-format check
    // and the plan-level flag are two views of one condition, and this is
    // what stops them drifting apart.
    {
        DuplicateGroup group{{makeTrack("a", 200.0, 320, 8'000'000), makeTrack("b", 200.0, 128, 3'000'000)}};
        group.tracks[0].format = "rekordbox";
        group.tracks[0].catalogRows = {{"rekordbox", "rb-keep"}};
        group.tracks[1].format = "rekordbox";
        group.tracks[1].catalogRows = {{"rekordbox", "rb-drop"}, {"engine", "en-drop"}};
        auto plan = DuplicateCleanupPlanner::plan(linedUp(group));

        auto engine = writeTargetsFor(plan, "engine");
        assert(engine.survivorSourceId.empty());
        assert(engine.doomedSourceIds == std::vector<std::string>{"en-drop"});
        assert(!canWriteWholeCatalog(engine));
        assert(!hasNoWork(engine));  // there IS work; it just cannot be done

        assert(plan.wouldStrandAFormat);
        // rekordbox itself is perfectly writable -- which is exactly why
        // the refusal has to be per-plan and not per-catalog: writing the
        // half that works is what splits the library.
        assert(canWriteWholeCatalog(writeTargetsFor(plan, "rekordbox")));
        std::cout << "case 25 (a catalog the survivor is missing from cannot be written, and the plan says so) OK\n";
    }

    // The two views agree in the safe direction too, not only the unsafe
    // one -- otherwise case 25 would pass against a flag that was simply
    // always true.
    {
        DuplicateGroup group{{makeTrack("a", 200.0, 320, 8'000'000), makeTrack("b", 200.0, 128, 3'000'000)}};
        group.tracks[0].catalogRows = {{"rekordbox", "rb-keep"}, {"engine", "en-keep"}};
        group.tracks[1].catalogRows = {{"rekordbox", "rb-drop"}, {"engine", "en-drop"}};
        auto plan = DuplicateCleanupPlanner::plan(linedUp(group));
        assert(!plan.wouldStrandAFormat);
        for (const auto &format : catalogsWrittenBy(plan)) {
            assert(canWriteWholeCatalog(writeTargetsFor(plan, format)));
        }
        std::cout << "case 26 (a plan that strands nothing is writable in every catalog it touches) OK\n";
    }

    // ---- which catalog needs the merged cues written -----------------
    //
    // The gate that decides whether Clean Up writes cues at all. It used
    // to compare the merged set against plan.survivor.cues, which is the
    // UNION across the survivor's own catalog rows, so it answered "does
    // the survivor have this somewhere" while each write site needs "does
    // THIS catalog's row have it". Lost cues on a real shape, and was
    // fixed without a test, which is how it went wrong in the first
    // place.
    auto cue = [](CuePoint::Kind kind, int number, double positionMs) {
        CuePoint c;
        c.kind = kind;
        c.hotCueNumber = number;
        c.positionMs = positionMs;
        return c;
    };
    const CuePoint cueA = cue(CuePoint::Kind::Hot, 1, 1000.0);
    const CuePoint cueB = cue(CuePoint::Kind::Hot, 2, 2000.0);

    // The shape that lost a cue: rekordbox has both, Engine has none,
    // and the copy being removed has one of them in Engine. The union is
    // the same size as the merged set, so the old comparison wrote
    // nothing and the removal then took Engine's only copy with it.
    {
        DuplicateCleanupPlan plan;
        plan.survivor = makeTrack("keep", 200.0, 320, 8'000'000);
        plan.survivor.cues = {cueA, cueB};
        plan.survivor.catalogRows = {{"rekordbox", "rb-keep", {cueA, cueB}}, {"engine", "en-keep", {}}};
        Track doomed = makeTrack("drop", 200.0, 128, 3'000'000);
        doomed.cues = {cueA};
        doomed.catalogRows = {{"engine", "en-drop", {cueA}}};
        plan.toRemove = {doomed};
        plan.mergedCuesForSurvivor = {cueA, cueB};

        assert(catalogNeedsMergedCues(plan, "engine") && "Engine's row has neither cue and must be written");
        assert(!catalogNeedsMergedCues(plan, "rekordbox")
               && "rekordbox's row already has both, and rewriting it changes nothing");
        std::cout << "case 27 (the catalog missing a cue is written, the one that has it is not) OK\n";
    }

    // Same count, different cues: a row can hold as many as the merged
    // set and still be about to lose one. Counting would say no.
    {
        DuplicateCleanupPlan plan;
        plan.survivor = makeTrack("keep", 200.0, 320, 8'000'000);
        plan.survivor.cues = {cueA, cueB};
        plan.survivor.catalogRows = {{"rekordbox", "rb-keep", {cueA, cueB}},
                                     {"engine", "en-keep", {cueA, cue(CuePoint::Kind::Hot, 3, 3000.0)}}};
        Track doomed = makeTrack("drop", 200.0, 128, 3'000'000);
        doomed.cues = {cueB};
        doomed.catalogRows = {{"engine", "en-drop", {cueB}}};
        plan.toRemove = {doomed};
        plan.mergedCuesForSurvivor = {cueA, cueB};
        assert(catalogNeedsMergedCues(plan, "engine") && "two cues is not the same two cues");
        std::cout << "case 28 (a row with as many cues can still be losing one) OK\n";

    // What that count means to a person. One cue coming back into a
    // track with two catalog rows is written twice and is still one cue:
    // "2 cue(s) preserved" would be telling them they keep two.
    {
        DuplicateCleanupPlan plan;
        plan.survivor = makeTrack("keep", 200.0, 320, 8'000'000);
        plan.survivor.cues = {};
        plan.survivor.catalogRows = {{"rekordbox", "rb-keep", {}}, {"engine", "en-keep", {}}};
        Track doomed = makeTrack("drop", 200.0, 128, 3'000'000);
        doomed.cues = {cueA};
        doomed.catalogRows = {{"rekordbox", "rb-drop", {cueA}}, {"engine", "en-drop", {cueA}}};
        plan.toRemove = {doomed};
        plan.mergedCuesForSurvivor = {cueA};
        assert(catalogNeedsMergedCues(plan, "rekordbox") && catalogNeedsMergedCues(plan, "engine")
               && "both rows are written: the count of WRITES is two");
        assert(cuesPreservedBy(plan) == 1 && "and the count of CUES is one");
        std::cout << "case 28g (one cue written into two catalogs is one cue preserved) OK\n";
    }

    // And it must not collapse to "whatever one catalog gains". Two
    // catalogs each missing a different cue preserve two, which is the
    // case per-catalog counting was introduced for.
    {
        DuplicateCleanupPlan plan;
        plan.survivor = makeTrack("keep", 200.0, 320, 8'000'000);
        plan.survivor.cues = {};
        plan.survivor.catalogRows = {{"rekordbox", "rb-keep", {cueB}}, {"engine", "en-keep", {cueA}}};
        Track doomed = makeTrack("drop", 200.0, 128, 3'000'000);
        doomed.cues = {cueA, cueB};
        doomed.catalogRows = {{"rekordbox", "rb-drop", {cueA}}, {"engine", "en-drop", {cueB}}};
        plan.toRemove = {doomed};
        plan.mergedCuesForSurvivor = {cueA, cueB};
        assert(cuesPreservedBy(plan) == 2 && "rekordbox gains cue 1, Engine gains cue 2: two different cues");
        std::cout << "case 28h (two catalogs each missing a different cue preserve two) OK\n";
    }
    }

    // Two catalogs that simply disagree, with nothing being removed that
    // carries cues: divergence for Sync to settle, and not something a
    // clean-up may overwrite. A DJ whose rekordbox hot cue 1 is at 5 s
    // and whose Engine hot cue 1 is at 30 s put them there.
    {
        DuplicateCleanupPlan plan;
        plan.survivor = makeTrack("keep", 200.0, 320, 8'000'000);
        const CuePoint rekordboxOne = cue(CuePoint::Kind::Hot, 1, 5000.0);
        const CuePoint engineOne = cue(CuePoint::Kind::Hot, 1, 30000.0);
        plan.survivor.cues = {rekordboxOne};
        plan.survivor.catalogRows = {{"rekordbox", "rb-keep", {rekordboxOne}},
                                     {"engine", "en-keep", {engineOne}}};
        Track stray = makeTrack("stray", 200.0, 128, 3'000'000);  // a loose copy, no cues, no rows
        plan.toRemove = {stray};
        plan.mergedCuesForSurvivor = {rekordboxOne};
        assert(!catalogNeedsMergedCues(plan, "engine")
               && "Engine's own hot cue 1 is not a cue this clean-up may move");
        assert(!catalogNeedsMergedCues(plan, "rekordbox"));
        std::cout << "case 28b (catalogs that merely disagree are left to Sync) OK\n";
    }

    // The loss has to be in THIS catalog. A copy being removed from
    // rekordbox takes its rekordbox cues with it and costs Engine
    // nothing, so Engine is not written -- writing it would push a
    // rekordbox cue into a catalog that never had it, which is Sync's
    // decision and not this one's.
    {
        DuplicateCleanupPlan plan;
        plan.survivor = makeTrack("keep", 200.0, 320, 8'000'000);
        plan.survivor.cues = {cueA};
        plan.survivor.catalogRows = {{"rekordbox", "rb-keep", {cueA}}, {"engine", "en-keep", {}}};
        Track doomed = makeTrack("drop", 200.0, 128, 3'000'000);
        doomed.cues = {cueA};
        doomed.catalogRows = {{"rekordbox", "rb-drop", {cueA}}};  // no Engine row at all
        plan.toRemove = {doomed};
        plan.mergedCuesForSurvivor = {cueA};
        assert(!catalogNeedsMergedCues(plan, "rekordbox") && "rekordbox's survivor already has it");
        assert(!catalogNeedsMergedCues(plan, "engine")
               && "nothing is leaving Engine, so Engine has nothing to lose");
        std::cout << "case 28d (a copy removed from one catalog is not a loss in another) OK\n";
    }

    // The payload is this catalog's too, not the union. Engine's own hot
    // cue 1 sits at 30 s while rekordbox's is at 5 s, and a doomed
    // Engine copy carries hot cue 2: Engine must end up with ITS cue 1
    // and the new cue 2. Handing it the merged set would move cue 1 to
    // 5 s, because writeHotCues replaces a row's whole set.
    {
        DuplicateCleanupPlan plan;
        plan.survivor = makeTrack("keep", 200.0, 320, 8'000'000);
        const CuePoint rekordboxOne = cue(CuePoint::Kind::Hot, 1, 5000.0);
        const CuePoint engineOne = cue(CuePoint::Kind::Hot, 1, 30000.0);
        const CuePoint two = cue(CuePoint::Kind::Hot, 2, 60000.0);
        plan.survivor.cues = {rekordboxOne};  // the union, cue 1 taken by rekordbox
        plan.survivor.catalogRows = {{"rekordbox", "rb-keep", {rekordboxOne}},
                                     {"engine", "en-keep", {engineOne}}};
        Track doomed = makeTrack("drop", 200.0, 128, 3'000'000);
        doomed.cues = {two};
        doomed.catalogRows = {{"engine", "en-drop", {two}}};
        plan.toRemove = {doomed};
        plan.mergedCuesForSurvivor = {rekordboxOne, two};

        assert(catalogNeedsMergedCues(plan, "engine"));
        const auto forEngine = mergedCuesFor(plan, "engine");
        assert(forEngine.size() == 2);
        const bool keptEngineOne = std::any_of(forEngine.begin(), forEngine.end(), [&](const CuePoint &c) {
            return c.kind == CuePoint::Kind::Hot && c.hotCueNumber == 1 && c.positionMs == 30000.0;
        });
        const bool gainedTwo = std::any_of(forEngine.begin(), forEngine.end(), [&](const CuePoint &c) {
            return c.kind == CuePoint::Kind::Hot && c.hotCueNumber == 2;
        });
        assert(keptEngineOne && "Engine keeps its own hot cue 1, at 30 s");
        assert(gainedTwo && "and gains the one the copy being removed carried");
        assert(!catalogNeedsMergedCues(plan, "rekordbox") && "rekordbox loses nothing here");
        std::cout << "case 28e (each catalog is written its own set, not the union) OK\n";
    }

    // An uncollapsed copy is still a row in its own catalog: its cues
    // leave with it, and the catalog it leaves has to be written.
    {
        DuplicateCleanupPlan plan;
        plan.survivor = makeTrack("keep", 200.0, 320, 8'000'000);
        plan.survivor.cues = {cueA};
        plan.survivor.catalogRows = {{"rekordbox", "rb-keep", {cueA}}};
        Track doomed = makeTrack("drop", 200.0, 128, 3'000'000);
        doomed.format = "rekordbox";
        doomed.cues = {cueB};  // no catalogRows at all
        plan.toRemove = {doomed};
        plan.mergedCuesForSurvivor = {cueA, cueB};
        assert(catalogNeedsMergedCues(plan, "rekordbox")
               && "a copy with no catalogRows is still a row in its own format");
        assert(mergedCuesFor(plan, "rekordbox").size() == 2);
        std::cout << "case 28f (an uncollapsed copy's cues are not lost) OK\n";
    }

    // A memory cue read back a fraction off is the same cue: mergeCues
    // decided that when it built the set, and this has to agree or it
    // reports a loss that is not one, permanently, on every Engine row.
    {
        DuplicateCleanupPlan plan;
        plan.survivor = makeTrack("keep", 200.0, 320, 8'000'000);
        const CuePoint memory = cue(CuePoint::Kind::Memory, 0, 10000.0);
        const CuePoint sameMemoryDrifted = cue(CuePoint::Kind::Memory, 0, 10200.0);
        plan.survivor.cues = {memory};
        plan.survivor.catalogRows = {{"engine", "en-keep", {sameMemoryDrifted}}};
        Track doomed = makeTrack("drop", 200.0, 128, 3'000'000);
        doomed.cues = {memory};
        doomed.catalogRows = {{"engine", "en-drop", {memory}}};
        plan.toRemove = {doomed};
        plan.mergedCuesForSurvivor = {memory};
        assert(!catalogNeedsMergedCues(plan, "engine")
               && "200 ms apart is the same memory cue, by the rule that built the merged set");
        std::cout << "case 28c (a memory cue within the merge's tolerance is already there) OK\n";
    }

    // Nothing to write: every catalog already holds the merged set. This
    // is the case the approximation could not see, and it is the common
    // one -- a plan that writes nothing opens no write session, backs up
    // no database and copies no file to scratch.
    {
        DuplicateCleanupPlan plan;
        plan.survivor = makeTrack("keep", 200.0, 320, 8'000'000);
        plan.survivor.cues = {cueA, cueB};
        plan.survivor.catalogRows = {{"rekordbox", "rb-keep", {cueA, cueB}}, {"engine", "en-keep", {cueB, cueA}}};
        Track doomed = makeTrack("drop", 200.0, 128, 3'000'000);
        doomed.cues = {cueA};
        doomed.catalogRows = {{"engine", "en-drop", {cueA}}};
        plan.toRemove = {doomed};
        plan.mergedCuesForSurvivor = {cueA, cueB};
        assert(!catalogNeedsMergedCues(plan, "rekordbox"));
        assert(!catalogNeedsMergedCues(plan, "engine") && "order is not difference");
        std::cout << "case 29 (a catalog that already holds the merged set is left alone) OK\n";
    }

    // Uncollapsed: no catalogRows at all, so Track::cues IS this
    // catalog's own set and the size comparison is the right question.
    {
        DuplicateCleanupPlan plan;
        plan.survivor = makeTrack("keep", 200.0, 320, 8'000'000);
        plan.survivor.cues = {cueA};
        plan.mergedCuesForSurvivor = {cueA, cueB};
        assert(catalogNeedsMergedCues(plan, "rekordbox"));
        plan.mergedCuesForSurvivor = {cueA};
        assert(!catalogNeedsMergedCues(plan, "rekordbox"));
        std::cout << "case 30 (an uncollapsed plan is answered by its own cue set) OK\n";
    }

    // --- byte-identical copies (#66) -----------------------------------
    //
    // A re-export leaves "d01.mp3" and "d01-1.mp3": same bitrate, length
    // and size. The survivor used to be whichever the catalog listed
    // first, which nobody can see. Each case below lists the copy that
    // should LOSE first, so falling back to catalog order fails it.
    auto identicalCopy = [](std::string id, std::string path, std::vector<std::string> playlists) {
        Track t = makeTrack(std::move(id), 200.0, 320, 8'000'000);
        t.filePath = std::move(path);
        for (auto &name : playlists) {
            t.playlists.push_back({std::move(name), 1});
        }
        return t;
    };

    // The copy in more playlists wins, even with the longer path.
    {
        DuplicateGroup group{{identicalCopy("lesser", "/stick/Contents/d01.mp3", {"Warmup"}),
                              identicalCopy("more", "/stick/Contents/d01-1.mp3", {"Warmup", "Peak"})}};
        auto plan = DuplicateCleanupPlanner::plan(linedUp(group));
        assert(plan.survivor.sourceId == "more");
        assert(plan.survivorChosenBy == SurvivorRule::MorePlaylists);
        std::cout << "case 31 (identical copies: the one in more playlists is kept) OK\n";
    }

    // Playlists counted by name: one playlist listing a copy twice is not
    // two playlists.
    {
        DuplicateGroup group{{identicalCopy("twice", "/stick/Contents/d01-1.mp3", {"Warmup", "Warmup"}),
                              identicalCopy("once", "/stick/Contents/d01.mp3", {"Warmup"})}};
        auto plan = DuplicateCleanupPlanner::plan(linedUp(group));
        assert(plan.survivor.sourceId == "once");
        assert(plan.survivorChosenBy == SurvivorRule::ShorterPath);
        std::cout << "case 32 (as many playlists: the shorter path is kept; a repeat is one playlist) OK\n";
    }

    // Same length of path: the one that sorts first, never catalog order.
    {
        DuplicateGroup group{{identicalCopy("b", "/stick/Contents/b/d01.mp3", {}),
                              identicalCopy("a", "/stick/Contents/a/d01.mp3", {})}};
        auto plan = DuplicateCleanupPlanner::plan(linedUp(group));
        assert(plan.survivor.sourceId == "a");
        assert(plan.survivorChosenBy == SurvivorRule::PathOrder);
        std::cout << "case 33 (as long a path: the one that sorts first is kept) OK\n";
    }

    // The tie-breaks never outrank the audio: a higher bitrate in no
    // playlist still beats a lower one in two, and the reason says so.
    {
        Track better = identicalCopy("better", "/stick/Contents/d01-1.mp3", {});
        better.bitrate = 320;
        Track worse = identicalCopy("worse", "/stick/Contents/d01.mp3", {"Warmup", "Peak"});
        worse.bitrate = 192;
        DuplicateGroup group{{worse, better}};
        auto plan = DuplicateCleanupPlanner::plan(linedUp(group));
        assert(plan.survivor.sourceId == "better");
        assert(plan.survivorChosenBy == SurvivorRule::Bitrate);
        std::cout << "case 34 (audio rules come before the tie-breaks) OK\n";
    }

    // Each removed copy carries its own reason, and the group's is one
    // only when they agree: "low" goes on bitrate, "plain" on playlists,
    // and no one sentence is true of both.
    {
        Track low = identicalCopy("low", "/stick/Contents/d01-2.mp3", {});
        low.bitrate = 128;
        DuplicateGroup group{{identicalCopy("plain", "/stick/Contents/d01.mp3", {}), low,
                              identicalCopy("listed", "/stick/Contents/d01-1.mp3", {"Warmup"})}};
        auto plan = DuplicateCleanupPlanner::plan(linedUp(group));
        assert(plan.survivor.sourceId == "listed");
        assert(plan.toRemove.size() == 2 && plan.removedBy.size() == 2);
        assert(plan.toRemove[0].sourceId == "plain" && plan.removedBy[0] == SurvivorRule::MorePlaylists);
        assert(plan.toRemove[1].sourceId == "low" && plan.removedBy[1] == SurvivorRule::Bitrate);
        assert(plan.survivorChosenBy == SurvivorRule::Mixed);
        std::cout << "case 35 (each removed copy has its own reason; the group's only when they agree) OK\n";
    }

    // Lengths within the tolerance of a neighbour need not be within it of
    // each other. R (303 s) loses to X (301.5 s, larger) on size, X loses
    // to S (300 s, larger still) on size, so S is kept -- yet S is 3 s
    // shorter than R. That is not "keeps the larger file" of R, nor
    // "keeps the longer copy": it is said as what it is.
    {
        Track r = identicalCopy("R", "/stick/Contents/r.mp3", {});
        r.durationSeconds = 303.0;
        r.fileSizeBytes = 7'000'000;
        Track x = identicalCopy("X", "/stick/Contents/x.mp3", {});
        x.durationSeconds = 301.5;
        x.fileSizeBytes = 8'000'000;
        Track sCopy = identicalCopy("S", "/stick/Contents/s.mp3", {});
        sCopy.durationSeconds = 300.0;
        sCopy.fileSizeBytes = 9'000'000;
        auto plan = DuplicateCleanupPlanner::plan(linedUp(DuplicateGroup{{r, x, sCopy}}));
        assert(plan.survivor.sourceId == "S");
        assert(plan.toRemove[0].sourceId == "R" && plan.removedBy[0] == SurvivorRule::NotDirectly);
        assert(plan.toRemove[1].sourceId == "X" && plan.removedBy[1] == SurvivorRule::FileSize);
        assert(plan.survivorChosenBy == SurvivorRule::Mixed);
        std::cout << "case 35b (a survivor that won through a third copy is not given a reason it lacks) OK\n";
    }

    // With no bitrate known, length is still compared within the
    // tolerance: a length worked out to a different millisecond is the
    // same length, and the tie goes on to the path.
    {
        Track original = identicalCopy("original", "/stick/Contents/d01.mp3", {});
        original.bitrate = 0;
        Track reexport = identicalCopy("reexport", "/stick/Contents/d01-1.mp3", {});
        reexport.bitrate = 0;
        reexport.durationSeconds = original.durationSeconds + 0.0004;
        auto plan = DuplicateCleanupPlanner::plan(linedUp(DuplicateGroup{{reexport, original}}));
        assert(plan.survivor.sourceId == "original");
        assert(plan.survivorChosenBy == SurvivorRule::ShorterPath);
        std::cout << "case 35c (no bitrate: lengths within the tolerance are the same length) OK\n";
    }

    // The reasons for the other paths through the planner.
    {
        assert(DuplicateCleanupPlanner::plan(linedUp(DuplicateGroup{{makeTrack("solo", 200.0, 320, 1)}})).survivorChosenBy ==
               SurvivorRule::OnlyCopy);

        DuplicateGroup longer{{makeTrack("a", 200.0, 320, 8'000'000), makeTrack("b", 210.0, 320, 8'000'000)}};
        assert(DuplicateCleanupPlanner::plan(linedUp(longer)).survivorChosenBy == SurvivorRule::Duration);

        DuplicateGroup larger{{makeTrack("a", 200.0, 320, 8'000'000), makeTrack("b", 200.0, 320, 9'000'000)}};
        assert(DuplicateCleanupPlanner::plan(linedUp(larger)).survivorChosenBy == SurvivorRule::FileSize);

        // A stray with a higher bitrate still loses to the catalogued copy.
        DuplicateGroup catalogued{{makeStray("stray", 200.0, 320, 8'000'000), makeTrack("row", 200.0, 128, 3'000'000)}};
        auto plan = DuplicateCleanupPlanner::plan(linedUp(catalogued));
        assert(plan.survivor.sourceId == "row");
        assert(plan.survivorChosenBy == SurvivorRule::OnlyCatalogued);

        // Nothing at all to tell them apart: the first listed, and said so.
        DuplicateGroup same{{identicalCopy("first", "/stick/Contents/d01.mp3", {}),
                             identicalCopy("second", "/stick/Contents/d01.mp3", {})}};
        auto unbroken = DuplicateCleanupPlanner::plan(linedUp(same));
        assert(unbroken.survivor.sourceId == "first");
        assert(unbroken.survivorChosenBy == SurvivorRule::Unbroken);
        std::cout << "case 36 (every rule is reported as the one that decided) OK\n";
    }

    // #438: a copy whose file is missing is never kept. The best of the others
    // is, and every missing copy goes, said by its own rule; no file of it is
    // ever lined up, so cues only it has hold the group.
    {
        const auto withPath = [](Track t, std::string path) {
            t.filePath = std::move(path);
            return t;
        };
        // Not lined up: what a copy without its file always is.
        const auto unmeasured = [](DuplicateGroup group, size_t i) {
            group = linedUp(std::move(group));
            group.cueShifts[i].reset();
            return group;
        };
        DuplicateGroup two{{withPath(makeTrack("gone", 200.0, 320, 8'000'000), "/stick/Contents/gone.mp3"),
                            withPath(makeTrack("plays", 200.0, 128, 3'000'000), "/stick/Contents/plays.mp3")}};
        assert(DuplicateCleanupPlanner::plan(linedUp(two)).survivor.sourceId == "gone");
        auto plan = DuplicateCleanupPlanner::plan(unmeasured(two, 0), {0});
        assert(plan.survivor.sourceId == "plays");
        assert(plan.toRemove.size() == 1 && plan.toRemove[0].sourceId == "gone");
        assert(plan.missingFiles == std::vector<std::string>{"/stick/Contents/gone.mp3"});
        assert(plan.survivorChosenBy == SurvivorRule::FileMissing);
        assert(!plan.cuesOnMissingCopy);

        // Three copies, the best one missing: the better of the two left.
        DuplicateGroup three = two;
        three.tracks.push_back(withPath(makeTrack("also", 200.0, 256, 6'000'000), "/stick/Contents/also.mp3"));
        auto ofThree = DuplicateCleanupPlanner::plan(unmeasured(three, 0), {0});
        assert(ofThree.survivor.sourceId == "also");
        assert(ofThree.toRemove.size() == 2 && ofThree.missingFiles.size() == 1);
        assert(ofThree.survivorChosenBy == SurvivorRule::Mixed);

        // Two missing of three: both go.
        auto twoGone = DuplicateCleanupPlanner::plan(unmeasured(unmeasured(three, 0), 2), {0, 2});
        assert(twoGone.survivor.sourceId == "plays" && twoGone.missingFiles.size() == 2);
        assert(twoGone.survivorChosenBy == SurvivorRule::FileMissing);

        // A stray file is never kept over a listed copy, missing or not.
        DuplicateGroup stray{{withPath(makeTrack("listed", 200.0, 320, 8'000'000), "/stick/Contents/listed.mp3"),
                              makeStray("stray", 200.0, 320, 8'000'000)}};
        auto noStray = DuplicateCleanupPlanner::plan(unmeasured(stray, 0), {0});
        assert(noStray.toRemove.empty() && noStray.missingFiles.empty());

        // Every file missing: nothing to keep.
        assert(DuplicateCleanupPlanner::plan(unmeasured(unmeasured(two, 0), 1), {0, 1}).toRemove.empty());

        // Cues only the missing copy has hold it; a stray 0:00 memory cue, or a
        // pad the copy kept fills already, does not.
        DuplicateGroup cued = two;
        cued.tracks[0].cues = {CuePoint{CuePoint::Kind::Hot, 1, 30000.0, "", "drop"}};
        assert(DuplicateCleanupPlanner::plan(unmeasured(cued, 0), {0}).cuesOnMissingCopy);
        cued.tracks[1].cues = {CuePoint{CuePoint::Kind::Hot, 1, 30000.0, "", "drop"}};
        assert(!DuplicateCleanupPlanner::plan(unmeasured(cued, 0), {0}).cuesOnMissingCopy);
        DuplicateGroup junk = two;
        junk.tracks[0].cues = {CuePoint{CuePoint::Kind::Memory, 0, 0.0, "", ""}};
        assert(!DuplicateCleanupPlanner::plan(unmeasured(junk, 0), {0}).cuesOnMissingCopy);
        std::cout << "case 37 (a copy whose file is missing is never kept, #438) OK\n";
    }

    // #438 M1: cues are written per library, so they are compared per library.
    // The missing copy has hot cue 1 in rekordbox and in Engine; the copy kept
    // has it in rekordbox only. The folded cues are alike, Engine's are not.
    {
        const CuePoint hot1{CuePoint::Kind::Hot, 1, 30000.0, "", "drop"};
        const CuePoint hot2{CuePoint::Kind::Hot, 2, 60000.0, "", "break"};
        const auto rowOf = [](std::string format, std::string id, std::vector<CuePoint> cues) {
            CatalogRowRef row;
            row.format = std::move(format);
            row.sourceId = std::move(id);
            row.cues = std::move(cues);
            return row;
        };
        const auto copyOf = [](std::string id, std::string path, int bitrate, std::vector<CatalogRowRef> rows) {
            Track t = makeTrack(id, 200.0, bitrate, 8'000'000);
            t.filePath = std::move(path);
            t.catalogRows = std::move(rows);
            for (const auto &row : t.catalogRows) {
                t.cues = LocalRestorePlanner::mergeCues(t.cues, row.cues);
            }
            return t;
        };
        const auto unmeasured = [](DuplicateGroup group) {
            group = linedUp(std::move(group));
            group.cueShifts[0].reset();
            return group;
        };
        DuplicateGroup engineGap{{copyOf("gone", "/stick/Contents/gone.mp3", 320,
                                         {rowOf("rekordbox", "1", {hot1}), rowOf("engine", "11", {hot1})}),
                                  copyOf("plays", "/stick/Contents/plays.mp3", 128,
                                         {rowOf("rekordbox", "2", {hot1}), rowOf("engine", "12", {})})}};
        auto gap = DuplicateCleanupPlanner::plan(unmeasured(engineGap), {0});
        assert(gap.survivor.sourceId == "plays" && !gap.wouldStrandAFormat);
        assert(gap.cuesOnMissingCopy);
        // Named, copy and library, for what the page says (#438 S4).
        assert(gap.cuesOnMissingCopyFile == "/stick/Contents/gone.mp3" && gap.cuesOnMissingCopyLibrary == "engine");
        DuplicateGroup noGap = engineGap;
        noGap.tracks[1].catalogRows[1].cues = {hot1};
        assert(!DuplicateCleanupPlanner::plan(unmeasured(noGap), {0}).cuesOnMissingCopy);

        // No OneLibrary row on the missing copy: OneLibrary takes its export.pdb
        // cues, which the kept copy's OneLibrary row lacks.
        DuplicateGroup plusGap{{copyOf("gone", "/stick/Contents/gone.mp3", 320, {rowOf("rekordbox", "1", {hot2})}),
                                copyOf("plays", "/stick/Contents/plays.mp3", 128,
                                       {rowOf("rekordbox", "2", {hot2}), rowOf("onelibrary", "22", {})})}};
        const auto plusGapPlan = DuplicateCleanupPlanner::plan(unmeasured(plusGap), {0});
        assert(plusGapPlan.cuesOnMissingCopy && plusGapPlan.cuesOnMissingCopyLibrary == "onelibrary");
        DuplicateGroup plusNoGap = plusGap;
        plusNoGap.tracks[1].catalogRows[1].cues = {hot2};
        assert(!DuplicateCleanupPlanner::plan(unmeasured(plusNoGap), {0}).cuesOnMissingCopy);

        // #620: the same with both files there, the copies not lined up.
        auto there = DuplicateCleanupPlanner::plan(unmeasured(engineGap));
        assert(there.survivor.sourceId == "gone" && !there.cuesOnMissingCopy);
        DuplicateGroup keptGap = engineGap;
        std::swap(keptGap.tracks[0].catalogRows, keptGap.tracks[1].catalogRows);
        std::swap(keptGap.tracks[0].cues, keptGap.tracks[1].cues);
        auto unaligned = DuplicateCleanupPlanner::plan(unmeasured(keptGap));
        assert(unaligned.survivor.sourceId == "gone" && unaligned.hasCuesOnUnalignedCopy);
        DuplicateGroup keptNoGap = noGap;
        std::swap(keptNoGap.tracks[0].catalogRows, keptNoGap.tracks[1].catalogRows);
        std::swap(keptNoGap.tracks[0].cues, keptNoGap.tracks[1].cues);
        assert(!DuplicateCleanupPlanner::plan(unmeasured(keptNoGap)).hasCuesOnUnalignedCopy);
        std::cout << "case 38 (a missing copy's cues are compared per library, #438 M1, #620) OK\n";
    }

    std::cout << "all cases passed\n";
    return 0;
}
