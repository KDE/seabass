// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include <cassert>
#include <iostream>
#include <set>
#include <string>
#include <vector>

#include "domain/metadata_backup_plan.hpp"
#include "domain/metadata_merge.hpp"
#include "domain/unread_cues.hpp"

using seabass::domain::CatalogRowRef;
using seabass::domain::CuePoint;
using seabass::domain::KnownOrigins;
using seabass::domain::MetadataBackupPlan;
using seabass::domain::MetadataBackupProposal;
using seabass::domain::planMetadataBackup;
using seabass::domain::ReplacedValues;
using seabass::domain::Track;
using seabass::domain::ValueOrigins;

namespace
{

// The dates each case below is decided against when nothing else
// separates the two copies. Named for what they mean: the last step of
// the merge rule gives it to whichever side was edited more recently.
constexpr std::int64_t StickWrittenLongAgo = 1'700'000'000;
constexpr std::int64_t StickWrittenRecently = 1'900'000'000;
constexpr std::int64_t StoredAt = 1'800'000'000;

CuePoint hotCue(int number, double positionMs)
{
    CuePoint cue;
    cue.kind = CuePoint::Kind::Hot;
    cue.hotCueNumber = number;
    cue.positionMs = positionMs;
    cue.color = "#FF0000";
    return cue;
}

Track stickTrack(const std::string &title, const std::string &artist = "Kalte Nacht")
{
    Track track;
    track.format = "rekordbox";
    track.sourceId = "42";
    track.title = title;
    track.artist = artist;
    track.filename = title + ".mp3";
    track.filePath = "/media/RV2/Contents/" + artist + "/" + title + ".mp3";
    track.durationSeconds = 361.5;
    return track;
}

Track storedTrack(const std::string &title, const std::string &artist = "Kalte Nacht")
{
    Track track = stickTrack(title, artist);
    track.format = "metadata-store";
    track.sourceId = "7";
    // No path at all, exactly as MetadataStore::readAll leaves it. The
    // store outlives the stick it was filled from, so a path is the one
    // thing about a stored row that cannot be trusted -- and matchTracks
    // treats an exact path match as decisive, which is why it must never
    // get the chance to fire here.
    track.filePath.clear();
    track.metadataModifiedAt = StoredAt;
    return track;
}

const MetadataBackupProposal &only(const MetadataBackupPlan &plan)
{
    assert(plan.proposals.size() == 1);
    return plan.proposals.front();
}

// A plan made on the spot dies at the end of the line that made it, and a
// reference into it with it: `const auto &p = only(planMetadataBackup(...))`
// read freed memory. A temporary plan hands back a copy instead, which the
// reference then keeps alive.
MetadataBackupProposal only(MetadataBackupPlan &&plan)
{
    assert(plan.proposals.size() == 1);
    return std::move(plan.proposals.front());
}

}  // namespace

int main()
{
    // ---- new to the store ------------------------------------------
    {
        Track stick = stickTrack("Zwielicht");
        stick.cues = {hotCue(1, 1000.0), hotCue(2, 2000.0)};
        stick.rating = 4;
        stick.comment = "peak time";

        const auto plan = planMetadataBackup({stick}, {}, StickWrittenLongAgo);
        const auto &p = only(plan);
        assert(p.isNew);
        assert(p.storedId.empty());
        assert(p.offersAnything());
        assert(p.cuesOffered && p.ratingOffered && p.commentOffered);
        // Nothing to conflict with: a track the store has never seen is
        // one fact, not three disagreements.
        assert(!p.cuesConflict && !p.ratingConflict && !p.commentConflict);
        assert(p.cuesFillAGap);
        // Measured against nothing, so every cue on it counts as added.
        assert(p.cuesAdded() == 2);
        assert(plan.tracksSeen == 1);
        assert(plan.alreadyCurrent == 0);
        std::cout << "case 1 (new to the store: everything is offered, nothing conflicts) OK\n";
    }

    // ---- the same recording twice on the stick ------------------------
    // The store keeps one row per recording. Offering both copies made a
    // backup that never came out current: saving one made the other differ.
    {
        Track first = stickTrack("Zwielicht");
        first.cues = {hotCue(1, 1000.0)};
        Track second = stickTrack("Zwielicht");
        second.sourceId = "43";
        second.filename = "Zwielicht (1).mp3";
        second.filePath = "/media/RV2/Contents/Kalte Nacht/Copies/Zwielicht (1).mp3";
        second.cues = {hotCue(1, 1000.0), hotCue(2, 2000.0)};
        Track stored = storedTrack("Zwielicht");
        stored.cues = second.cues;

        // One copy is what the store holds: nothing to offer, the other is counted.
        const auto current = planMetadataBackup({first, second}, {stored}, StickWrittenRecently);
        assert(current.proposals.empty());
        assert(current.alreadyCurrent == 1);
        assert(current.otherCopies == 1);

        // Neither is: one proposal, the copy with more cues.
        stored.cues.clear();
        const auto neither = planMetadataBackup({first, second}, {stored}, StickWrittenRecently);
        const auto &p = only(neither);
        assert(p.stickTrack.sourceId == "43");
        assert(neither.otherCopies == 1);

        // Both new: one proposal, so the store gets one row and the next
        // plan finds that copy current.
        const auto fresh = planMetadataBackup({first, second}, {}, StickWrittenRecently);
        assert(only(fresh).isNew);
        assert(only(fresh).stickTrack.sourceId == "43");
        assert(fresh.otherCopies == 1);
        // One copy is current, and the other has cues set since: those are
        // real work, so that copy is still offered.
        Track withMore = second;
        withMore.cues = {hotCue(1, 1000.0), hotCue(2, 2000.0), hotCue(3, 3000.0)};
        const auto more = planMetadataBackup({first, withMore}, {[&] {
                                                 Track s = storedTrack("Zwielicht");
                                                 s.cues = first.cues;
                                                 return s;
                                             }()},
                                             StickWrittenRecently);
        assert(only(more).stickTrack.cues.size() == 3);
        std::cout << "case 1b (two copies of one recording: one proposal, none when one is current and the other adds nothing) OK\n";
    }

    // ---- a second copy whose length cannot be read --------------------
    // matchTracks never pairs it (its key names two tracks on the stick),
    // so it used to be offered as new on every run, and storing it
    // disturbed the recording's row. Seen on a real stick 17 times over.
    {
        Track withLength = stickTrack("Zwielicht");
        withLength.cues = {hotCue(1, 1000.0)};
        Track noLength = stickTrack("Zwielicht");
        noLength.sourceId = "43";
        noLength.filename = "Zwielicht-2.mp3";
        noLength.filePath = "/media/RV2/Contents/Kalte Nacht/Copies/Zwielicht-2.mp3";
        noLength.durationSeconds = 0.0;
        noLength.cues = withLength.cues;
        Track stored = storedTrack("Zwielicht");
        stored.cues = withLength.cues;

        // The store holds the recording: the copy adds nothing, so nothing is offered.
        const auto current = planMetadataBackup({withLength, noLength}, {stored}, StickWrittenRecently);
        assert(current.proposals.empty());
        assert(current.alreadyCurrent == 1);
        assert(current.otherCopies == 1);

        // Neither is stored yet: nothing says they are one recording, so
        // both are offered, as store() would give them a row each; the next
        // plan finds each current.
        const auto fresh = planMetadataBackup({withLength, noLength}, {}, StickWrittenRecently);
        assert(fresh.proposals.size() == 2);
        assert(fresh.otherCopies == 0);

        // A radio edit without cues or a length beside a stored extended
        // mix is a recording of its own to store(); it must reach the store
        // once rather than vanish as a copy on every scan.
        Track radioEdit = noLength;
        radioEdit.cues.clear();
        const auto radio = planMetadataBackup({withLength, radioEdit}, {stored}, StickWrittenRecently);
        assert(only(radio).stickTrack.sourceId == "43");
        Track storedRadio = storedTrack("Zwielicht");
        storedRadio.sourceId = "9";
        storedRadio.durationSeconds = 0.0;
        const auto radioSettled = planMetadataBackup({withLength, radioEdit}, {stored, storedRadio}, StickWrittenRecently);
        assert(radioSettled.proposals.empty());

        // Same cues as the stored row, but a rating it does not hold: offered.
        Track rated = noLength;
        rated.rating = 5;
        const auto ratedPlan = planMetadataBackup({withLength, rated}, {stored}, StickWrittenRecently);
        assert(only(ratedPlan).stickTrack.sourceId == "43");

        // The copy carries cues neither the store nor the other copy has:
        // real work, so it is offered.
        Track ownCues = noLength;
        ownCues.cues = {hotCue(1, 7000.0)};
        const auto own = planMetadataBackup({withLength, ownCues}, {stored}, StickWrittenRecently);
        assert(only(own).stickTrack.sourceId == "43");
        assert(only(own).isNew);

        // Once stored as a row of its own, the list settles.
        Track storedCopy = storedTrack("Zwielicht");
        storedCopy.sourceId = "8";
        storedCopy.durationSeconds = 0.0;
        storedCopy.cues = ownCues.cues;
        const auto settled = planMetadataBackup({withLength, ownCues}, {stored, storedCopy}, StickWrittenRecently);
        assert(settled.proposals.empty());
        std::cout << "case 1c (a second copy without a length is offered only for cues nobody holds) OK\n";
    }

    // ---- already current -------------------------------------------
    {
        Track stick = stickTrack("Zwielicht");
        stick.cues = {hotCue(1, 1000.0)};
        stick.rating = 4;
        Track stored = storedTrack("Zwielicht");
        stored.cues = {hotCue(1, 1000.0)};
        stored.rating = 4;

        const auto plan = planMetadataBackup({stick}, {stored}, StickWrittenLongAgo);
        // The whole point of the list: a backup that would change
        // nothing about this track is not a decision anyone needs to
        // make, so it is counted and not shown.
        assert(plan.proposals.empty());
        assert(plan.alreadyCurrent == 1);
        assert(plan.tracksSeen == 1);
        std::cout << "case 2 (identical copies are counted, not listed) OK\n";
    }

    // ---- the store fills a gap --------------------------------------
    {
        Track stick = stickTrack("Zwielicht");
        stick.cues = {hotCue(1, 1000.0), hotCue(2, 2000.0), hotCue(3, 3000.0)};
        Track stored = storedTrack("Zwielicht");  // no cues at all

        const auto plan = planMetadataBackup({stick}, {stored}, StickWrittenLongAgo);
        const auto &p = only(plan);
        assert(!p.isNew);
        assert(p.storedId == "7");
        assert(p.cuesOffered);
        assert(p.cuesFillAGap);
        assert(!p.cuesConflict);
        assert(p.cuesAdded() == 3);
        std::cout << "case 3 (stored row has no cues: the stick's three fill the gap) OK\n";
    }

    // ---- more cues beats fewer, whichever side is newer --------------
    {
        Track stick = stickTrack("Zwielicht");
        stick.cues = {hotCue(1, 1000.0), hotCue(2, 2000.0), hotCue(3, 3000.0), hotCue(4, 4000.0)};
        Track stored = storedTrack("Zwielicht");
        stored.cues = {hotCue(1, 5000.0)};

        // Step 2 of the merge rule decides before the dates are even
        // consulted, so the older stick still wins on four cues to one.
        const auto plan = planMetadataBackup({stick}, {stored}, StickWrittenLongAgo);
        const auto &p = only(plan);
        assert(p.cuesOffered);
        assert(p.cuesConflict);
        assert(!p.cuesFillAGap);
        assert(p.cuesAdded() == 3);  // four after, one before
        std::cout << "case 4 (four cues beat one even from the older side) OK\n";
    }

    // ---- and the stored copy can win --------------------------------
    {
        Track stick = stickTrack("Zwielicht");
        stick.cues = {hotCue(1, 1000.0)};
        Track stored = storedTrack("Zwielicht");
        stored.cues = {hotCue(1, 5000.0), hotCue(2, 6000.0), hotCue(3, 7000.0)};

        const auto plan = planMetadataBackup({stick}, {stored}, StickWrittenRecently);
        // Nothing else on the track, so with the cues refused there is
        // nothing left to offer and the row does not reach the list.
        assert(plan.proposals.empty());
        assert(plan.alreadyCurrent == 1);
        std::cout << "case 5 (stored cue set wins: the row is left off the list) OK\n";
    }

    // ---- field groups are decided separately -------------------------
    {
        Track stick = stickTrack("Zwielicht");
        stick.cues = {hotCue(1, 1000.0)};
        stick.comment = "needs a re-rip";
        Track stored = storedTrack("Zwielicht");
        stored.cues = {hotCue(1, 5000.0), hotCue(2, 6000.0), hotCue(3, 7000.0)};

        const auto plan = planMetadataBackup({stick}, {stored}, StickWrittenRecently);
        const auto &p = only(plan);
        // The cues lost, and the comment the store never had still goes
        // in. A track is not one decision.
        assert(!p.cuesOffered);
        assert(p.commentOffered);
        assert(p.offersAnything());
        assert(p.cuesAdded() == 0);
        std::cout << "case 6 (cues refused, comment still offered) OK\n";
    }

    // ---- a conflict the stick wins on recency ------------------------
    {
        Track stick = stickTrack("Zwielicht");
        stick.rating = 5;
        Track stored = storedTrack("Zwielicht");
        stored.rating = 2;

        const auto newer = planMetadataBackup({stick}, {stored}, StickWrittenRecently);
        assert(only(newer).ratingOffered);
        assert(only(newer).ratingConflict);

        const auto older = planMetadataBackup({stick}, {stored}, StickWrittenLongAgo);
        // Same disagreement, older stick: the stored rating stays and
        // the row drops off the list entirely.
        assert(older.proposals.empty());
        assert(older.alreadyCurrent == 1);
        std::cout << "case 7 (a disagreeing rating follows the dates both ways) OK\n";
    }

    // ---- what a tick would replace (#460) ----------------------------
    {
        Track stick = stickTrack("Zwielicht");
        stick.rating = 3;
        stick.comment = "opener";
        stick.playCount = 2;
        stick.cues = {hotCue(1, 1000.0), hotCue(2, 9000.0), hotCue(3, 12000.0)};
        Track stored = storedTrack("Zwielicht");
        stored.rating = 4;
        stored.comment = "peak time";
        stored.playCount = 9;
        stored.cues = {hotCue(1, 1000.0), hotCue(2, 5000.0)};

        // One tick for a new cue takes all of these along.
        const auto all = planMetadataBackup({stick}, {stored}, StickWrittenRecently);
        const auto &p = only(all);
        assert(p.cuesOffered && p.cuesAdded() == 1);
        assert(p.replaced.cues == 1 && "pad 2 was elsewhere; pad 1 stays");
        assert(p.replaced.rating == 4 && p.replaced.comment == "peak time" && p.replaced.playCount == 9);
        assert(p.replaced.any() && p.replaced.conflict && "from which stick is not known");

        // What the backup keeps is not replaced: an older stick takes its
        // extra cue there and nothing else.
        const auto older = planMetadataBackup({stick}, {stored}, StickWrittenLongAgo);
        assert(only(older).cuesOffered && only(older).replaced.cues == 1);
        assert(!only(older).replaced.rating && only(older).replaced.comment.empty() && !only(older).replaced.playCount);

        // Blanks filled, every cue still there and one more, a play count
        // that went up: all wins, nothing goes.
        stick.cues = {hotCue(1, 1000.0), hotCue(2, 5000.0), hotCue(3, 12000.0)};
        stick.playCount = 12;
        stored.rating.reset();
        stored.comment.clear();
        const auto wins = planMetadataBackup({stick}, {stored}, StickWrittenRecently);
        const auto &w = only(wins);
        assert(w.cuesOffered && w.cuesConflict && w.ratingOffered && w.commentOffered && w.playCountOffered);
        assert(!w.replaced.any() && !w.replaced.conflict);

        // A cue nudged by less than half a beat is no reason to write, but
        // beside a new one its old place goes all the same.
        stick.bpm = stored.bpm = 120.0;
        stick.cues[1].positionMs = 5200.0;
        const auto nudged = planMetadataBackup({stick}, {stored}, StickWrittenRecently);
        assert(only(nudged).replaced.cues == 1);

        // A new track has nothing to replace.
        assert(!only(planMetadataBackup({stick}, {}, StickWrittenRecently)).replaced.any());
        std::cout << "case replaces (each value of the backup that goes is told) OK\n";
    }

    // Whose value goes (#460): this stick's own is only brought up to date,
    // another's or one of unknown origin is a conflict. Never the play count.
    {
        const auto stored = [] {
            Track row = storedTrack("Zwielicht");
            row.rating = 4;
            row.comment = "peak time";
            row.playCount = 9;
            row.cues = {hotCue(1, 1000.0)};
            return row;
        }();
        const auto conflictOf = [&](const Track &stick, const std::string &id, const ValueOrigins &from) {
            const auto p = only(planMetadataBackup({stick}, {stored}, StickWrittenRecently, {id, {{"7", from}}}));
            assert(p.replaced.any());
            return p.replaced.conflict;
        };
        Track cues = stored;
        cues.format = "rekordbox";
        cues.cues = {hotCue(1, 5000.0)};
        Track rating = stored;
        rating.rating = 3;
        Track comment = stored;
        comment.comment = "opener";
        Track played = stored;
        played.playCount = 2;
        const auto anothers = [](std::string ValueOrigins::*field) {
            ValueOrigins from = ValueOrigins::all("A");
            from.*field = "B";
            return from;
        };
        for (const Track *stick : {&cues, &rating, &comment, &played}) {
            assert(!conflictOf(*stick, "A", ValueOrigins::all("A")) && "its own");
            // Another field's origin does not matter to this one.
            assert(conflictOf(*stick, "A", anothers(&ValueOrigins::cues)) == (stick == &cues));
            assert(conflictOf(*stick, "A", anothers(&ValueOrigins::rating)) == (stick == &rating));
            assert(conflictOf(*stick, "A", anothers(&ValueOrigins::comment)) == (stick == &comment));
            assert(!conflictOf(*stick, "A", anothers(&ValueOrigins::playCount)));
            // Neither side known is not the same stick twice.
            assert(conflictOf(*stick, "", ValueOrigins{}) == (stick != &played));
        }
        // Own cues with another's rating beside them.
        cues.rating = 3;
        assert(conflictOf(cues, "A", anothers(&ValueOrigins::rating)));
        std::cout << "case replaces (whose value goes) OK\n";
    }

    // Engine's own cues: a memory cue rekordbox does not have (#460).
    {
        const auto withEngines = [](double ownMs) {
            CuePoint own;
            own.kind = CuePoint::Kind::Memory;
            own.positionMs = ownMs;
            Track stick = stickTrack("Zwielicht");
            stick.cues = {hotCue(1, 1000.0), own};
            seabass::domain::CatalogRowRef rekordbox{"rekordbox", "1"};
            rekordbox.cues = {hotCue(1, 1000.0)};
            seabass::domain::CatalogRowRef engine{"engine", "2"};
            engine.cues = {hotCue(1, 1000.0), own};
            stick.catalogRows = {rekordbox, engine};
            return stick;
        };
        Track stored = storedTrack("Zwielicht");
        stored.cues = {hotCue(1, 1000.0)};
        const auto first = planMetadataBackup({withEngines(20000.0)}, {stored}, StickWrittenRecently);
        assert(only(first).engineCuesOffered && !only(first).replaced.any());
        stored.engineCues = {withEngines(40000.0).cues[1]};
        const auto moved = planMetadataBackup({withEngines(20000.0)}, {stored}, StickWrittenRecently);
        assert(only(moved).engineCuesOffered && !only(moved).cuesOffered);
        assert(only(moved).replaced.engineCues == 1 && only(moved).replaced.cues == 0 && only(moved).replaced.conflict);
        ValueOrigins from = ValueOrigins::all("B");
        from.engineCues = "A";
        assert(!only(planMetadataBackup({withEngines(20000.0)}, {stored}, StickWrittenRecently, {"A", {{"7", from}}}))
                    .replaced.conflict);
        from = ValueOrigins::all("A");
        from.engineCues = "B";
        assert(only(planMetadataBackup({withEngines(20000.0)}, {stored}, StickWrittenRecently, {"A", {{"7", from}}}))
                   .replaced.conflict);
        std::cout << "case replaces (Engine's own cues) OK\n";
    }

    // The name of a cue that stays (#460): typed by the DJ, so losing it is
    // told, and a conflict where it is another stick's.
    {
        const auto named = [](CuePoint cue, const std::string &name, const std::string &color = {}) {
            cue.comment = name;
            cue.color = color;
            return cue;
        };
        Track stored = storedTrack("Zwielicht");
        stored.cues = {named(hotCue(1, 1000.0), "Drop", "#ff0000"), named(hotCue(2, 5000.0), "Break")};
        // A third cue is the reason to take this stick's list.
        const auto after = [&](std::vector<CuePoint> cues, const ValueOrigins &from) {
            Track stick = stickTrack("Zwielicht");
            stick.format = "rekordbox";
            stick.cues = std::move(cues);
            stick.cues.push_back(hotCue(3, 12000.0));
            const auto p = only(planMetadataBackup({stick}, {stored}, StickWrittenRecently, {"A", {{"7", from}}}));
            assert(p.cuesOffered);
            return p.replaced;
        };
        const ValueOrigins own = ValueOrigins::all("A");
        const ValueOrigins others = ValueOrigins::all("B");
        auto gone = after({hotCue(1, 1000.0), named(hotCue(2, 5000.0), "Break")}, others);
        assert(gone.cues == 0 && gone.cueNames == 1 && gone.any() && gone.conflict);
        gone = after({hotCue(1, 1000.0), named(hotCue(2, 5000.0), "Outro")}, own);
        assert(gone.cueNames == 2 && !gone.conflict && "this stick's own is an ordinary update");
        // The same names, another colour: nothing goes.
        assert(!after({named(hotCue(1, 1000.0), "Drop", "#00ff00"), named(hotCue(2, 5000.0), "Break")}, others).any());
        // A cue that goes takes its name along, and is told once.
        gone = after({named(hotCue(1, 1000.0), "Drop")}, others);
        assert(gone.cues == 1 && gone.cueNames == 0);
        // A name added is no loss, nor one Engine gave.
        stored.cues = {hotCue(1, 1000.0), named(hotCue(2, 5000.0), "Cue 2")};
        assert(!after({named(hotCue(1, 1000.0), "Drop"), hotCue(2, 5000.0)}, others).any());
        std::cout << "case replaces (the names of cues) OK\n";
    }

    // Playlists of another stick (#460): told, and no conflict.
    {
        Track stored = storedTrack("Zwielicht");
        stored.playlists = {{"Warmup", 1}, {"Festival", 1}};
        Track stick = stickTrack("Zwielicht");
        stick.playlists = {{"Warmup", 1}};
        const auto from = [&](const std::set<std::string> &last) {
            return only(planMetadataBackup({stick}, {stored}, StickWrittenRecently, {"A", {}, last}));
        };
        assert(from({}).playlistsOffered && from({}).replaced.playlists && !from({}).replaced.conflict);
        assert(from({"7"}).playlistsOffered && !from({"7"}).replaced.any() && "its own playlists, changed");
        // One more than the backup has: nothing goes.
        stick.playlists = {{"Warmup", 1}, {"Festival", 1}, {"Afterhour", 1}};
        assert(from({}).playlistsOffered && !from({}).replaced.any());
        std::cout << "case replaces (another stick's playlists) OK\n";
    }

    // What goes against what a row said would (#460).
    {
        Track stored = storedTrack("Zwielicht");
        stored.rating = 4;
        stored.cues = {hotCue(1, 1000.0)};
        Track stick = stickTrack("Zwielicht");
        stick.rating = 3;
        stick.cues = {hotCue(1, 7000.0)};
        const auto gone = [&](const std::string &whose) {
            return only(planMetadataBackup({stick}, {stored}, StickWrittenRecently, {"A", {{"7", ValueOrigins::all(whose)}}})).replaced;
        };
        const auto said = gone("A");
        assert(!said.goesBeyond(said) && said.goesBeyond({}) && !ReplacedValues{}.goesBeyond(said));
        assert(gone("B").goesBeyond(said) && !said.goesBeyond(gone("B")) && "the same, but another stick's");
        // As many cues and a rating as before, but others.
        stored.cues = {hotCue(1, 3000.0)};
        assert(gone("A").goesBeyond(said));
        stored.cues = {hotCue(1, 1000.0)};
        stored.rating = 2;
        assert(gone("A").goesBeyond(said));
        std::cout << "case replaces (more than the row said) OK\n";
    }

    // ---- nothing to recognise it by ----------------------------------
    {
        Track anonymous;
        anonymous.format = "rekordbox";
        anonymous.durationSeconds = 200.0;
        // No title, no artist, no filename: a row nothing could ever
        // match again, which the store itself refuses to write.
        const auto plan = planMetadataBackup({anonymous}, {}, StickWrittenLongAgo);
        assert(plan.proposals.empty());
        assert(plan.withoutIdentity == 1);
        assert(plan.tracksSeen == 1);
        assert(plan.alreadyCurrent == 0);
        std::cout << "case 8 (no title, artist or filename: counted, never offered) OK\n";
    }

    {
        Track streaming = stickTrack("Zwielicht");
        streaming.streamingSource = "tidal";
        streaming.cues = {hotCue(1, 1000.0)};
        const auto plan = planMetadataBackup({streaming}, {}, StickWrittenLongAgo);
        // A streaming link names no file on any stick, so there is
        // nothing a restore could ever put its cues back on.
        assert(plan.proposals.empty());
        assert(plan.withoutIdentity == 1);
        std::cout << "case 9 (a streaming link is not a file to back up) OK\n";
    }

    // ---- the list keeps the stick's own order ------------------------
    {
        Track first = stickTrack("Aufbruch");
        first.cues = {hotCue(1, 1000.0)};
        Track second = stickTrack("Bernstein");
        second.filename = "Bernstein.mp3";
        second.cues = {hotCue(1, 1000.0)};
        Track third = stickTrack("Dunkelheit");
        third.cues = {hotCue(1, 1000.0)};

        // The middle one is already stored and current; the outer two
        // are new. A plan that bunched new tracks at one end would
        // reorder the list under the user for no reason.
        Track storedSecond = storedTrack("Bernstein");
        storedSecond.cues = {hotCue(1, 1000.0)};

        const auto plan = planMetadataBackup({first, second, third}, {storedSecond}, StickWrittenLongAgo);
        assert(plan.proposals.size() == 2);
        assert(plan.proposals[0].stickTrack.title == "Aufbruch");
        assert(plan.proposals[1].stickTrack.title == "Dunkelheit");
        assert(plan.tracksSeen == 3);
        assert(plan.alreadyCurrent == 1);
        std::cout << "case 10 (proposals come back in the stick's own order) OK\n";
    }

    // ---- everything else store() keeps current -----------------------
    //
    // The regression these guard: offersAnything() once asked only about
    // cues, rating and comment, so a track differing in nothing else was
    // counted alreadyCurrent, never listed, never staged and therefore
    // never handed to MetadataStore::store() -- which would have merged
    // every one of the fields below. The store simply stopped being
    // brought up to date.
    {
        Track stick = stickTrack("Zwielicht");
        stick.playlists = {{"Techno/Peak Time", 0}, {"Warmup", 3}};
        Track stored = storedTrack("Zwielicht");  // stored under no playlist at all

        const auto plan = planMetadataBackup({stick}, {stored}, StickWrittenLongAgo);
        const auto &p = only(plan);
        assert(p.playlistsOffered);
        assert(p.offersAnything());

        // Engine's playlists did not read (#647): what the track says of its
        // playlists is short, and is no reason, new or known.
        const auto unread = [&](const std::vector<Track> &stored) {
            return planMetadataBackup({stick}, stored, StickWrittenLongAgo, {}, {}, {}, {}, /*playlistsUnread=*/true);
        };
        assert(unread({stored}).proposals.empty() && unread({stored}).alreadyCurrent == 1);
        const MetadataBackupProposal fresh = only(unread({}));
        assert(fresh.isNew && !fresh.playlistsOffered);
        std::cout << "case 11 (a new playlist is a reason to back the track up) OK\n";
    }

    {
        Track stick = stickTrack("Zwielicht");
        stick.playlists = {{"Warmup", 3}, {"Techno/Peak Time", 0}};
        Track stored = storedTrack("Zwielicht");
        // Same set, listed in the other order and at other positions.
        stored.playlists = {{"Techno/Peak Time", 7}, {"Warmup", 1}};

        const auto plan = planMetadataBackup({stick}, {stored}, StickWrittenLongAgo);
        // Order is not meaningful, so a reshuffle is not a change -- and
        // if it were, every track on the stick would be on this list.
        assert(plan.proposals.empty());
        assert(plan.alreadyCurrent == 1);
        std::cout << "case 12 (the same playlists in another order are not a change) OK\n";
    }

    {
        Track stick = stickTrack("Zwielicht");
        stick.playCount = 41;
        Track stored = storedTrack("Zwielicht");
        stored.playCount = 12;

        const auto plan = planMetadataBackup({stick}, {stored}, StickWrittenRecently);
        assert(only(plan).playCountOffered);
        std::cout << "case 13 (a play count that moved on is worth storing) OK\n";
    }

    {
        Track stick = stickTrack("Zwielicht");
        stick.artworkPath = "/media/RV2/Contents/cover.jpg";
        Track stored = storedTrack("Zwielicht");  // no cover copied yet

        const auto plan = planMetadataBackup({stick}, {stored}, StickWrittenLongAgo);
        assert(only(plan).artworkOffered);

        // And not once the store has one: a cover is not authored data,
        // so a stored one is as good as an incoming one and store()
        // deliberately does not re-hash it.
        stored.artworkPath = "/home/dj/Seabass/metadata/artwork/abc.jpg";
        const auto second = planMetadataBackup({stick}, {stored}, StickWrittenLongAgo);
        assert(second.proposals.empty());
        assert(second.alreadyCurrent == 1);
        std::cout << "case 14 (a cover fills a gap, and only a gap) OK\n";
    }

    {
        Track stick = stickTrack("Zwielicht");
        stick.title = "Zwielicht (Remastered)";  // the DJ fixed the tag
        Track stored = storedTrack("Zwielicht");

        const auto plan = planMetadataBackup({stick}, {stored}, StickWrittenLongAgo);
        assert(only(plan).identityRefresh);
        std::cout << "case 15 (a corrected title reaches the store that has to find it later) OK\n";
    }

    {
        Track stick = stickTrack("Zwielicht");
        stick.bpm = 128.0;
        stick.durationSeconds = 361.5;
        Track stored = storedTrack("Zwielicht");
        // The same readings, off by the rounding two catalogs differ by.
        stored.bpm = 128.02;
        stored.durationSeconds = 360.4;

        const auto plan = planMetadataBackup({stick}, {stored}, StickWrittenLongAgo);
        // Within tolerance on both, so nothing to do -- otherwise every
        // track on the stick would be on a list whose whole purpose is
        // to be short.
        assert(plan.proposals.empty());
        assert(plan.alreadyCurrent == 1);
        std::cout << "case 16 (a rounding in a tempo or a length is not a change) OK\n";
    }

    {
        Track stick = stickTrack("Zwielicht");
        stick.title.clear();
        stick.artist.clear();  // a catalog that could not read the tags
        Track stored = storedTrack("Zwielicht");

        const auto plan = planMetadataBackup({stick}, {stored}, StickWrittenLongAgo);
        // store() writes CASE WHEN ? <> '' THEN ? ELSE title END, so a
        // failed reading cannot blank the stored value -- and must not
        // be reported as though it would.
        assert(plan.proposals.empty());
        assert(plan.alreadyCurrent == 1);
        std::cout << "case 17 (a tag nobody could read never counts as a change) OK\n";
    }

    // A stray cue is nothing to back up: the store will not take it, so
    // offering to copy it -- or counting it among what a backup would
    // add -- promises something that will not happen.
    {
        CuePoint stray;
        stray.kind = CuePoint::Kind::Memory;
        stray.positionMs = 340;

        Track onlyStrays = stickTrack("Nur Ein Moment");
        onlyStrays.cues = {stray};
        const auto plan = planMetadataBackup({onlyStrays}, {}, StickWrittenLongAgo);
        const auto &proposal = only(plan);
        assert(proposal.isNew);
        assert(!proposal.cuesOffered && "there is nothing here a backup would take");
        assert(proposal.cuesAdded() == 0);

        Track mixed = stickTrack("Halb So Wild");
        mixed.cues = {stray, hotCue(1, 30'000.0)};
        const auto second = planMetadataBackup({mixed}, {}, StickWrittenLongAgo);
        const auto &both = only(second);
        assert(both.cuesOffered);
        assert(both.cuesAdded() == 1 && "one real cue, not two");
        std::cout << "case 18 (a stray cue is not something a backup would take) OK\n";
    }

    // ---- another recording of the same length is not this track (#63) ----
    // Three tracks new to the store, none with a filename, beside a stored
    // row of another recording that has none either and a length within
    // the matching window of all three. Each is new. They used to be
    // paired with that row, as three copies of it, and the plan offered
    // one of the three.
    {
        std::vector<Track> stick;
        for (int i = 0; i < 3; ++i) {
            Track track = stickTrack("Neu " + std::to_string(i), "Neue Band");
            track.filename.clear();
            track.durationSeconds = 400.0 + i;
            track.cues = {hotCue(1, 1000.0)};
            stick.push_back(track);
        }
        Track other = storedTrack("Ganz Anders", "Andere Band");
        other.filename.clear();
        other.durationSeconds = 400.0;
        const auto plan = planMetadataBackup(stick, {other}, StickWrittenLongAgo);
        assert(plan.otherCopies == 0 && "none of them is a copy of another recording");
        assert(plan.proposals.size() == 3 && "each one is offered");
        for (const auto &proposal : plan.proposals) {
            assert(proposal.isNew && proposal.storedId.empty());
        }
        std::cout << "case 19 (no filename on either side is not a match) OK\n";
    }

    std::cout << "metadata_backup_plan_test: all cases passed\n";
    // ---- a loop is never the cue at its start ---------------------------
    // The stick turned pad 2 into a loop since the last backup. Taken for
    // the stored cue at its start, it was never offered, and the store
    // kept a cue the stick no longer has.
    {
        Track stick = stickTrack("Zwielicht");
        CuePoint loop = hotCue(2, 2000.0);
        loop.isLoop = true;
        loop.loopEndMs = 6000.0;
        stick.cues = {hotCue(1, 1000.0), loop};
        Track stored = storedTrack("Zwielicht");
        stored.cues = {hotCue(1, 1000.0), hotCue(2, 2000.0)};

        const auto &p = only(planMetadataBackup({stick}, {stored}, StickWrittenRecently));
        assert(p.cuesConflict && "a loop where the store has a cue is a difference");
        assert(p.cuesOffered && "and the newer stick's loop is offered");

        // A loop made longer on the stick, the same way.
        stored.cues = {hotCue(1, 1000.0), loop};
        CuePoint longer = loop;
        longer.loopEndMs = 9000.0;
        stick.cues = {hotCue(1, 1000.0), longer};
        const auto &q = only(planMetadataBackup({stick}, {stored}, StickWrittenRecently));
        assert(q.cuesConflict && q.cuesOffered && "a loop whose out point moved is another loop");
        std::cout << "case loop (a loop on the stick is offered, its out point too) OK\n";
    }

    // ---- half a beat when both copies know the tempo ----------------------
    {
        Track stick = stickTrack("Zwielicht");
        stick.bpm = 128.0;
        stick.cues = {hotCue(1, 1100.0)};
        Track stored = storedTrack("Zwielicht");
        stored.bpm = 128.0;
        stored.cues = {hotCue(1, 1000.0)};
        const auto plan = planMetadataBackup({stick}, {stored}, StickWrittenRecently);
        assert((plan.proposals.empty() || !plan.proposals.front().cuesConflict)
               && "100 ms is within half a beat at 128 BPM: the same cue");
        stored.bpm = 0.0;
        assert(only(planMetadataBackup({stick}, {stored}, StickWrittenRecently)).cuesConflict
               && "without a tempo the 60 ms fallback holds");
        std::cout << "case tempo (half a beat of the agreed tempo, else 60 ms) OK\n";
    }

    // ---- stored cues an earlier build misread ------------------------------
    // A row Engine's rekordbox import left unplayed holds its cues on
    // rekordbox's timeline. An earlier build added the file's shift to
    // them and stored them that late with that shift. The same row read
    // now (flagged, positions as stored) compares equal within the
    // tolerance, so the cues are not offered, but the track is: its stored
    // cue timing is corrected, and it is not counted as already current.
    // Not flagged, or a cue moved by more than the stored shift (a DJ's
    // nudge within the tolerance): already current, as before.
    {
        const double shiftMs = 2257.0 * 1000.0 / 44100.0;
        Track stored = storedTrack("Misread");
        stored.bpm = 128.0;
        stored.cues = {hotCue(1, 5000.0 + shiftMs)};
        stored.storedEngineCueShiftMs = shiftMs;
        Track stick = stickTrack("Misread");
        stick.bpm = 128.0;
        stick.format = "engine";
        stick.engineCuesOnRekordboxTimeline = true;
        stick.cues = {hotCue(1, 5000.0)};

        const auto plan = planMetadataBackup({stick}, {stored}, StickWrittenRecently);
        assert(plan.alreadyCurrent == 0 && plan.proposals.size() == 1);
        const auto &p = plan.proposals.front();
        assert(p.cueTimingCorrected && !p.cuesOffered && !p.cuesConflict && p.offersAnything());

        Track unflagged = stick;
        unflagged.engineCuesOnRekordboxTimeline = false;
        const auto plain = planMetadataBackup({unflagged}, {stored}, StickWrittenRecently);
        assert(plain.alreadyCurrent == 1 && plain.proposals.empty() && "not flagged: already current");

        Track nudged = stored;
        nudged.cues = {hotCue(1, 5120.0 + shiftMs)};
        const auto moved = planMetadataBackup({stick}, {nudged}, StickWrittenRecently);
        assert(moved.alreadyCurrent == 1 && moved.proposals.empty() && "a cue moved 120 ms is an edit, kept");

        Track fromRekordbox = stored;
        fromRekordbox.storedEngineCueShiftMs.reset();
        const auto rekordbox = planMetadataBackup({stick}, {fromRekordbox}, StickWrittenRecently);
        assert(rekordbox.alreadyCurrent == 1 && "a stored copy on rekordbox's timeline needs nothing");
        std::cout << "case misread (stored cue timing an earlier build misread is offered for correction) OK\n";
    }

    // #263: one library's cues could not be read. What the others have goes
    // into the backup only with every cue that is there, and never as the
    // first: it may be a part of them.
    {
        Track stored = storedTrack("Unread");
        stored.cues = {hotCue(1, 5000.0)};
        Track stick = stickTrack("Unread");
        stick.cues = {hotCue(1, 9000.0), hotCue(2, 12000.0)};
        const auto cuesTaken = [&](const std::vector<Track> &backup) {
            const auto plan = planMetadataBackup({stick}, backup, StickWrittenRecently);
            const bool taken = !plan.proposals.empty() && plan.proposals.front().cuesOffered;
            const bool any = !backup.empty() && !backup.front().cues.empty();
            assert(plan.cuesKept.size() == (stick.cuesDamaged && !taken && any ? 1u : 0u));
            assert(plan.cuesNotStored.size() == (stick.cuesDamaged && !taken && !any ? 1u : 0u));
            return taken;
        };
        Track without = stored;
        without.cues.clear();
        assert(cuesTaken({stored}) && cuesTaken({without}) && cuesTaken({}));
        stick.cuesDamaged = true;
        assert(!cuesTaken({stored}) && !cuesTaken({without}) && !cuesTaken({}));
        stick.cues = {hotCue(1, 5000.0), hotCue(2, 12000.0)};
        assert(cuesTaken({stored}) && !cuesTaken({without}) && !cuesTaken({}));
        // Only Engine's unread: rekordbox's are the first to be stored.
        stick.catalogRows = {seabass::domain::CatalogRowRef{"rekordbox", "42"}, seabass::domain::CatalogRowRef{"engine", "7"}};
        stick.catalogRows[1].cuesDamaged = true;
        assert(cuesTaken({without}) && cuesTaken({}));
        stick.cues = {hotCue(1, 9000.0), hotCue(2, 12000.0)};
        assert(!cuesTaken({stored}));
        stick.catalogRows[0].cuesDamaged = true;
        assert(!cuesTaken({without}) && !cuesTaken({}));
        std::cout << "case unread (cues beside unread ones do not go over the backup) OK\n";
    }

    // #437: an Engine row without a sample rate whose file gives none has its
    // cues at a guess. One such cue makes the whole list unread.
    {
        const auto engineRow = [](const std::string &title, std::vector<CuePoint> cues) {
            Track row = stickTrack(title);
            row.format = "engine";
            row.sourceId = "7";
            row.cues = std::move(cues);
            return row;
        };
        CuePoint guess = hotCue(1, 2721.0);
        guess.guessedRateOf = "/media/RV2/Contents/Kalte Nacht/Geraten.mp3";
        const std::vector<CuePoint> atAGuess = {guess, hotCue(2, 0.0)};

        Track streamed = engineRow("Gestreamt", atAGuess);
        streamed.streamingSource = "TIDAL";
        Track damaged = engineRow("Kaputt", atAGuess);
        damaged.cuesDamaged = true;
        std::vector<Track> rows = {engineRow("Geraten", atAGuess), engineRow("Sicher", {hotCue(1, 2500.0)}), streamed, damaged};
        const std::vector<Track> taken = seabass::domain::takeGuessedCuesAsUnread(rows);
        assert(taken.size() == 1 && taken[0].title == "Geraten" && "the one the page names for its sample rate");
        assert(rows[0].cues.empty() && rows[0].cuesDamaged && "unread as a whole, never \"has no cues\"");
        assert(rows[1].cues.size() == 1 && !rows[1].cuesDamaged);
        assert(rows[2].cues.size() == 2 && !rows[2].cuesDamaged);
        assert(rows[3].cues.empty() && rows[3].cuesDamaged);
        assert(seabass::domain::takeGuessedCuesAsUnread(rows).empty());

        // Nothing stored: the track is, its cues are not. Stored: they stay.
        const auto fresh = planMetadataBackup({rows[0]}, {}, StickWrittenRecently);
        assert(fresh.proposals.size() == 1 && !fresh.proposals.front().cuesOffered && fresh.cuesNotStored.size() == 1);
        Track stored = storedTrack("Geraten");
        stored.cues = {hotCue(1, 2500.0)};
        const auto kept = planMetadataBackup({rows[0]}, {stored}, StickWrittenRecently);
        assert(kept.cuesKept.size() == 1 && (kept.proposals.empty() || !kept.proposals.front().cuesOffered));
        // Its play count was stored with this stick's date while its cues
        // could not be read: the kept ones are as old as before, and the one
        // moved meanwhile is offered. The rating goes by the row's own date,
        // here the stick's own: which is newer is not known, so it is asked
        // about (#658). By a later one the backup's stays, unasked.
        Track played = stored;
        played.metadataModifiedAt = StickWrittenRecently;
        played.storedDates = seabass::domain::StoredDates::all(StickWrittenRecently);
        played.storedDates->cues = StoredAt;
        played.rating = 5;
        Track movedSince = engineRow("Geraten", {hotCue(1, 3500.0)});
        movedSince.rating = 2;
        const auto moved = planMetadataBackup({movedSince}, {played}, StickWrittenRecently);
        assert(moved.proposals.size() == 1 && moved.proposals.front().cuesOffered && moved.proposals.front().ratingOffered);
        assert(moved.proposals.front().replaced.orderUnknown && moved.proposals.front().replaced.rating == 5);
        constexpr std::int64_t Later = StickWrittenRecently + 1'000'000;
        played.metadataModifiedAt = Later;
        played.storedDates = seabass::domain::StoredDates::all(Later);
        played.storedDates->cues = StoredAt;
        const auto known = planMetadataBackup({movedSince}, {played}, StickWrittenRecently);
        assert(known.proposals.size() == 1 && known.proposals.front().cuesOffered && !known.proposals.front().ratingOffered
               && !known.proposals.front().replaced.orderUnknown);
        // Nothing moved, nothing offered; and without a date of their own the
        // cues are as late as the row, and stay.
        movedSince.cues = stored.cues;
        assert(planMetadataBackup({movedSince}, {played}, StickWrittenRecently).proposals.empty());
        movedSince.cues = {hotCue(1, 3500.0)};
        played.storedDates.reset();
        assert(planMetadataBackup({movedSince}, {played}, StickWrittenRecently).proposals.empty());
        // Readable again: offered, whatever an earlier backup said of it.
        stored.cues.clear();
        const auto readable = planMetadataBackup({engineRow("Geraten", {hotCue(1, 2500.0)})}, {stored}, StickWrittenRecently);
        assert(readable.proposals.size() == 1 && readable.proposals.front().cuesOffered);

        // The rule itself takes no cue at a guess, should one get that far.
        const Track unasked = engineRow("Geraten", atAGuess);
        const auto refused = planMetadataBackup({unasked}, {}, StickWrittenRecently);
        assert(refused.proposals.size() == 1 && !refused.proposals.front().cuesOffered);
        assert(!seabass::domain::backupTakesEngineCues(unasked, unasked.cues, {}, StickWrittenRecently, StoredAt, 50.0));
        std::cout << "case guess (cues at a guessed sample rate count as unread) OK\n";
    }

    // ---- the row the store writes into goes before the pairing (#460) -------
    {
        Track stick = stickTrack("Zwielicht");
        stick.rating = 4;
        Track stored = storedTrack("Zwielicht");
        stored.rating = 2;
        Track other = storedTrack("Morgenrot");
        other.sourceId = "8";
        other.rating = 1;

        const auto asked = [&](const std::vector<std::string> &rows) {
            return only(planMetadataBackup({stick}, {stored, other}, StickWrittenRecently, {}, rows));
        };
        assert(asked({}).storedId == "7" && "not asked: as matched");
        assert(asked({"8"}).storedId == "8" && asked({"8"}).replaced.rating == 1);
        // Asked, and the store knows no row: it makes one and replaces nothing.
        const MetadataBackupProposal fresh = asked({""});
        assert(fresh.isNew && fresh.storedId.empty() && !fresh.replaced.rating && !fresh.replaced.conflict);
        std::cout << "case store rows (a track the store has no row for is new) OK\n";
    }

    // ---- the genre (#368) --------------------------------------------------
    {
        const seabass::domain::GenreSame same = [](std::string_view a, std::string_view b) {
            const auto fold = [](std::string_view text) {
                std::string out;
                for (const char c : text) {
                    if (c != ' ') {
                        out += static_cast<char>(c >= 'A' && c <= 'Z' ? c + 32 : c);
                    }
                }
                return out;
            };
            return fold(a) == fold(b);
        };
        const auto planned = [&](const std::string &onStick, const Track &stored, std::int64_t at, const ValueOrigins &from = {},
                                 bool unread = false) {
            Track stick = stickTrack("Zwielicht");
            stick.genre = onStick;
            stick.genreUnread = unread;
            return planMetadataBackup({stick}, {stored}, at, {"A", {{"7", from}}}, {}, same);
        };
        Track none = storedTrack("Zwielicht");
        none.genreUnread = true;  // no genre backed up
        Track house = storedTrack("Zwielicht");
        house.genre = "House";

        const MetadataBackupProposal gap = only(planned("House", none, StickWrittenLongAgo));
        assert(gap.genreOffered && !gap.genreConflict && gap.replaced.genre.empty() && "a gap is filled, however old");
        Track blank = storedTrack("Zwielicht");  // backed up as none
        assert(only(planned("House", blank, StickWrittenLongAgo)).genreOffered);
        assert(planned(" house ", house, StickWrittenRecently).proposals.empty() && "one genre: nothing to offer");
        assert(planned("", house, StickWrittenRecently).proposals.empty() && "none never erases a genre");
        assert(planned("Techno", none, StickWrittenRecently, {}, true).proposals.empty() && "an unread genre is not backed up");

        const MetadataBackupProposal newer = only(planned("Techno", house, StickWrittenRecently, ValueOrigins::all("A")));
        assert(newer.genreOffered && newer.genreConflict && newer.replaced.genre == "House" && !newer.replaced.conflict
               && "a newer stick wins; its own genre goes without a word");
        const MetadataBackupProposal anothers = only(planned("Techno", house, StickWrittenRecently, ValueOrigins::all("B")));
        assert(anothers.replaced.genre == "House" && anothers.replaced.conflict && anothers.replaced.each.contains("genre House")
               && "another stick's genre is decided by hand");
        const auto older = planned("Techno", house, StickWrittenLongAgo);
        assert(older.proposals.empty() && "an older stick's other genre does not win");

        // Engine's own genre goes before the folded one.
        Track both = stickTrack("Zwielicht");
        both.genre = "House";
        both.catalogRows = {{.format = "rekordbox", .genre = "House"}, {.format = "engine", .genre = "Techno"}};
        const MetadataBackupProposal engines = only(planMetadataBackup({both}, {house}, StickWrittenRecently, {}, {}, same));
        assert(engines.genreOffered && engines.replaced.genre == "House");
        assert(only(planMetadataBackup({both}, {}, StickWrittenRecently, {}, {}, same)).genreOffered && "new, with its genre");
        std::cout << "case genre (backed up by the merge rule, one genre in two spellings) OK\n";
    }

    // ---- which is newer is not known (#658) ------------------------
    {
        Track stored = storedTrack("Zwielicht");
        stored.cues = {hotCue(1, 1000.0)};
        stored.rating = 3;
        stored.comment = "peak time";
        stored.playCount = 5;
        Track stick = stickTrack("Zwielicht");
        stick.cues = {hotCue(1, 9000.0)};
        stick.rating = 4;
        stick.comment = "closing";
        stick.playCount = 6;
        const KnownOrigins own{"A", {{"7", ValueOrigins::all("A")}}, {}};
        // A player without a clock, one that leaves the library's date, a
        // changed time zone: listed, and for the person to tick.
        for (const std::int64_t at : {std::int64_t(0), StoredAt, StoredAt - 3600}) {
            const MetadataBackupProposal p = only(planMetadataBackup({stick}, {stored}, at, own));
            assert(p.cuesOffered && p.ratingOffered && p.commentOffered && p.playCountOffered);
            assert(p.replaced.orderUnknown && p.replaced.conflict && p.replaced.cues == 1 && p.replaced.rating == 3);
        }
        // So is a value in the backup that came from such a stick.
        Track undated = stored;
        undated.metadataModifiedAt = 0;
        assert(only(planMetadataBackup({stick}, {undated}, StickWrittenRecently, own)).replaced.orderUnknown);
        // Where the dates tell, nothing is different.
        const MetadataBackupProposal newer = only(planMetadataBackup({stick}, {stored}, StickWrittenRecently, own));
        assert(newer.cuesOffered && !newer.replaced.orderUnknown && !newer.replaced.conflict);
        assert(planMetadataBackup({stick}, {stored}, StickWrittenLongAgo, own).proposals.empty());

        // The same values, a blank filled, or more plays: nothing to ask.
        Track same = stick;
        same.cues = stored.cues;
        same.rating = stored.rating;
        same.comment = stored.comment;
        const MetadataBackupProposal played = only(planMetadataBackup({same}, {stored}, 0, own));
        assert(played.playCountOffered && !played.replaced.conflict && !played.commentOffered && !played.ratingOffered);
        same.playCount = 4;
        assert(planMetadataBackup({same}, {stored}, 0, own).proposals.empty() && "fewer plays are no news");

        // What was shown without that word is not agreed to.
        ReplacedValues shown = newer.replaced;
        shown.conflict = true;
        ReplacedValues now = shown;
        now.orderUnknown = true;
        assert(now.goesBeyond(shown) && !shown.goesBeyond(now));

        // Two copies that differ for good: one is what the backup has, and
        // the list settles.
        Track copy = same;
        copy.sourceId = "43";
        copy.filePath = "/media/RV2/Contents/Compilations/Zwielicht.mp3";
        copy.rating = 1;
        assert(planMetadataBackup({same, copy}, {stored}, StoredAt, own).proposals.empty());
        std::cout << "case unknown (listed for the person where nothing tells which is newer) OK\n";
    }

    // ---- a cue saved to the analysis files alone (#658) ------------
    {
        const std::string anlz = "/PIONEER/USBANLZ/P001/00000001/ANLZ0000.DAT";
        Track stored = storedTrack("Zwielicht");
        stored.cues = {hotCue(1, 1000.0)};
        stored.rating = 3;
        Track stick = stickTrack("Zwielicht");
        stick.cues = {hotCue(1, 9000.0)};
        stick.rating = 4;
        stick.analysisFile = anlz;
        const KnownOrigins own{"A", {{"7", ValueOrigins::all("A")}}, {}};
        std::vector<std::string> looked;
        bool later = true;
        const auto plan = [&](const Track &one, std::int64_t at) {
            looked.clear();
            return planMetadataBackup({one}, {stored}, at, own, {}, {}, [&](const std::string &file) {
                looked.push_back(file);
                return later;
            });
        };
        // The library is older than the backup, the cues may be newer than
        // it: for the person to say. The rating goes by the library.
        const MetadataBackupProposal p = only(plan(stick, StickWrittenLongAgo));
        assert(p.cuesOffered && !p.ratingOffered && p.replaced.orderUnknown && p.replaced.conflict && p.replaced.cues == 1);
        assert(looked == std::vector<std::string>{anlz});
        later = false;
        assert(plan(stick, StickWrittenLongAgo).proposals.empty() && looked.size() == 1);
        later = true;

        // No file is looked at where its time decides nothing: the same cues,
        // more or fewer, a stick that is newer, or of unknown date.
        Track other = stick;
        other.cues = stored.cues;
        assert(plan(other, StickWrittenLongAgo).proposals.empty() && looked.empty());
        other.cues = {hotCue(1, 9000.0), hotCue(2, 20'000.0)};
        assert(!only(plan(other, StickWrittenLongAgo)).replaced.orderUnknown && looked.empty());
        other.cues.clear();
        assert(plan(other, StickWrittenLongAgo).proposals.empty() && looked.empty());
        assert(!only(plan(stick, StickWrittenRecently)).replaced.orderUnknown && looked.empty());
        assert(only(plan(stick, 0)).replaced.orderUnknown && looked.empty());
        other = stick;
        other.format = "engine";
        assert(plan(other, StickWrittenLongAgo).proposals.empty() && looked.empty() && "Engine keeps its cues in its database");

        // A file two libraries know: rekordbox's row is the one to look at,
        // and not where it has what the backup has.
        CatalogRowRef rekordbox;
        rekordbox.format = "rekordbox";
        rekordbox.analysisFile = anlz;
        rekordbox.cues = stick.cues;
        CatalogRowRef oneLibrary = rekordbox;
        oneLibrary.format = "onelibrary";
        other = stick;
        other.catalogRows = {rekordbox, oneLibrary};
        assert(only(plan(other, StickWrittenLongAgo)).replaced.orderUnknown && looked.size() == 1);
        other.catalogRows[0].cues = stored.cues;
        assert(plan(other, StickWrittenLongAgo).proposals.empty() && looked.empty());
        std::cout << "case analysis files (cues that may be newer than their library are asked about) OK\n";
    }

    // A library of the stick did not read (#647): only what the backup lacks
    // is taken. Stored are A and C, C of Engine's; rekordbox alone has A and a
    // new B, as many and later.
    {
        Track stored = storedTrack("Zwielicht");
        stored.cues = {hotCue(1, 1000.0), hotCue(3, 90000.0)};
        stored.rating = 5;
        stored.comment = "peak time";
        stored.playCount = 7;
        stored.genre = "Techno";
        stored.playlists = {{"Warmup", 1}, {"Engine Warmup", 1}};
        Track stick = stickTrack("Zwielicht");
        stick.cues = {hotCue(1, 1000.0), hotCue(2, 40000.0)};
        stick.rating = 1;
        stick.comment = "Engine's";
        stick.playCount = 9;
        stick.genre = "House";
        stick.playlists = {{"Warmup", 1}};
        const auto planned = [](const Track &one, const Track &with, bool unread, std::int64_t at = StickWrittenRecently,
                                bool rekordboxUnread = false) {
            Track taken = one;
            if (unread) {
                leaveWhatTheBackupHas(taken, with, rekordboxUnread);
            }
            return planMetadataBackup({taken}, {with}, at, {}, {}, {}, {}, unread);
        };
        const MetadataBackupProposal read = only(planned(stick, stored, false));
        assert(read.cuesOffered && read.ratingOffered && read.commentOffered && read.genreOffered && read.playCountOffered
               && read.playlistsOffered && "all read: the later one wins");
        assert(planned(stick, stored, true).proposals.empty() && "one unread: nothing of the backup's is replaced");
        // Nor offered for the person to decide, where the dates do not tell (#658).
        assert(only(planned(stick, stored, false, 0)).replaced.orderUnknown);
        assert(planned(stick, stored, true, 0).proposals.empty() && planned(stick, stored, true, StoredAt).proposals.empty());

        Track more = stick;
        more.cues.push_back(hotCue(4, 120000.0));
        assert(planned(more, stored, true).proposals.empty() && "nor by more cues that lack one of the backup's");
        more.cues.push_back(hotCue(3, 90000.0));
        const MetadataBackupProposal all = only(planned(more, stored, true));
        assert(all.cuesOffered && !all.ratingOffered && !all.commentOffered && !all.genreOffered && !all.playCountOffered
               && !all.playlistsOffered && all.stickTrack.cues.size() == 4 && "cues with all of the backup's among them are taken");
        stored.cues[1].comment = "Drop";
        assert(planned(more, stored, true).proposals.empty() && "but not where one loses its name");

        // Nor where one is elsewhere by less than half a beat, which is the
        // same cue for the merge rule: its place would go, named or not.
        Track moved = more;
        moved.bpm = 128.0;
        Track placed = stored;
        placed.bpm = 128.0;
        for (const char *name : {"Drop", ""}) {
            placed.cues[1].comment = name;
            moved.cues.back().comment = name;
            moved.cues.back().positionMs = 90000.0;
            assert(only(planned(moved, placed, true)).cuesOffered && "at its place: taken");
            moved.cues.back().positionMs = 90150.0;
            assert(planned(moved, placed, false).proposals.size() == 1 && "all read: taken");
            assert(planned(moved, placed, true).proposals.empty() && "a library unread: the backup's place stays");
            moved.cues.back().comment.clear();
            assert(planned(moved, placed, true).proposals.empty() && "and its name");
        }

        // rekordbox unread: nothing tells which of Engine's cues are its own,
        // so none are taken where the backup has some, of either kind.
        stored.cues[1].comment.clear();
        assert(only(planned(more, stored, true)).cuesOffered);
        assert(planned(more, stored, true, StickWrittenRecently, true).proposals.empty());
        Track enginesOnly = stored;
        enginesOnly.engineCues = enginesOnly.cues;
        enginesOnly.cues.clear();
        assert(planned(more, enginesOnly, true, StickWrittenRecently, true).proposals.empty());
        assert(only(planned(more, storedTrack("Zwielicht"), true, StickWrittenRecently, true)).cuesOffered && "a gap is filled");

        const MetadataBackupProposal gaps = only(planned(stick, storedTrack("Zwielicht"), true));
        assert(gaps.cuesOffered && gaps.ratingOffered && gaps.commentOffered && gaps.genreOffered && gaps.playCountOffered
               && !gaps.playlistsOffered && "what the backup lacks is filled");
        std::cout << "case unread library (only what the backup lacks is taken) OK\n";
    }

    return 0;
}
