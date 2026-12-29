// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include <algorithm>
#include <cassert>
#include <iostream>
#include <random>
#include <string>
#include <vector>

#include "application/path_key.hpp"
#include "domain/junk_cue.hpp"
#include "domain/metadata_merge.hpp"
#include "domain/metadata_restore.hpp"
#include "domain/sync_planning.hpp"
#include "domain/track_matching.hpp"

using seabass::domain::addIdsOfRenamed;
using seabass::domain::CuePoint;
using seabass::domain::MetadataRestoreProposal;
using seabass::domain::MetadataRestoreScope;
using seabass::domain::MetadataRestoreSource;
using seabass::domain::PlaylistMembership;
using seabass::domain::proposalInRestoreScope;
using seabass::domain::RecordedIdsByLabel;
using seabass::domain::resolveRestoreSources;
using seabass::domain::restorePlaylistCounts;
using seabass::domain::restoreSourceKey;
using seabass::domain::restoreSources;
using seabass::domain::planMetadataRestore;
using seabass::domain::Track;

namespace
{

// The two dates every case below is decided against when nothing else
// separates the copies. Named for what they mean: whichever side was
// edited more recently wins the last step of the merge rule.
constexpr std::int64_t StickWrittenLongAgo = 1'700'000'000;
constexpr std::int64_t StickWrittenRecently = 1'900'000'000;
constexpr std::int64_t StoredAt = 1'800'000'000;

int padAtAny(const std::vector<CuePoint> &cues, int pad)
{
    return static_cast<int>(std::count_if(cues.begin(), cues.end(), [&](const CuePoint &cue) {
        return cue.kind == CuePoint::Kind::Hot && cue.hotCueNumber == pad;
    }));
}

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
    // store outlives the stick, so a path is the one thing about a
    // stored row that cannot be trusted -- and matchTracks treats an
    // exact path match as decisive, which is why it must never get the
    // chance to fire here. Artist, title and length do the work.
    track.filePath.clear();
    track.metadataModifiedAt = StoredAt;
    return track;
}

const MetadataRestoreProposal *find(const std::vector<MetadataRestoreProposal> &proposals, const std::string &title)
{
    for (const auto &proposal : proposals) {
        if (proposal.stickTrack.title == title) {
            return &proposal;
        }
    }
    return nullptr;
}

}  // namespace

int main()
{
    // ---- the headline case: a stick track with no cues at all -------
    {
        Track stick = stickTrack("Erste");
        Track stored = storedTrack("Erste");
        stored.cues = {hotCue(1, 32000.0), hotCue(2, 64000.0)};

        // The stick was written more recently and still gets the cues:
        // it has none, so this is a blank being filled, and step one of
        // the rule settles it before any date is consulted.
        const auto proposals = planMetadataRestore({stick}, {stored}, StickWrittenRecently);
        assert(proposals.size() == 1);
        assert(proposals[0].cuesOffered);
        assert(proposals[0].cuesFillAGap);
        assert(!proposals[0].cuesConflict);
        assert(proposals[0].cues.size() == 2);
        assert(proposals[0].cuesAdded() == 2);
        // Matched with no path on the stored side at all.
        assert(proposals[0].storedId == "7");
        std::cout << "case 1 (no cues on the stick, cues in the store) OK\n";
    }

    // ---- a track that already has everything --------------------------
    {
        Track stick = stickTrack("Erste");
        stick.cues = {hotCue(1, 32000.0)};
        Track stored = storedTrack("Erste");
        stored.cues = {hotCue(1, 32000.0)};

        const auto proposals = planMetadataRestore({stick}, {stored}, StickWrittenLongAgo);
        // Not a decision anyone needs to make, so not on the list.
        assert(proposals.empty());
        std::cout << "case 2 (nothing to offer, nothing proposed) OK\n";
    }

    // ---- cues that differ: the larger set wins -------------------------
    {
        Track stick = stickTrack("Erste");
        stick.cues = {hotCue(1, 32000.0)};
        Track stored = storedTrack("Erste");
        stored.cues = {hotCue(1, 48000.0), hotCue(2, 64000.0)};

        // Two stored cues against one on the stick. More cues wins, and
        // it wins whichever side was written last: this is the case the
        // rule exists for, a re-export having left one cue where there
        // used to be several.
        for (const std::int64_t stickAt : {StickWrittenLongAgo, StickWrittenRecently}) {
            const auto proposals = planMetadataRestore({stick}, {stored}, stickAt);
            assert(proposals.size() == 1);
            assert(proposals[0].cuesOffered);
            assert(proposals[0].cuesConflict);
            assert(!proposals[0].cuesFillAGap);
            assert(proposals[0].cues.size() == 2);
        }
        std::cout << "case 3 (more cues wins, whenever each side was written) OK\n";
    }

    // ---- cues that differ with nothing to choose between them ----------
    {
        Track stick = stickTrack("Erste");
        stick.cues = {hotCue(1, 32000.0), hotCue(2, 90000.0)};
        Track stored = storedTrack("Erste");
        stored.cues = {hotCue(1, 48000.0), hotCue(2, 64000.0)};

        // Equal counts, so the rule falls through to the dates. A stick
        // re-cued since the backup keeps its own work.
        const auto recent = planMetadataRestore({stick}, {stored}, StickWrittenRecently);
        assert(recent.empty());

        // And a stick that has not been touched since takes the stored
        // set back.
        const auto stale = planMetadataRestore({stick}, {stored}, StickWrittenLongAgo);
        assert(stale.size() == 1);
        assert(stale[0].cuesOffered);
        assert(stale[0].cuesConflict);
        std::cout << "case 4 (equal counts fall through to the later edit) OK\n";
    }

    // ---- a conflict does not block the other fields -------------------
    {
        Track stick = stickTrack("Erste");
        stick.cues = {hotCue(1, 32000.0), hotCue(2, 90000.0)};  // conflicts, same count
        stick.comment = "";                                      // blank
        Track stored = storedTrack("Erste");
        stored.cues = {hotCue(1, 48000.0), hotCue(2, 64000.0)};
        stored.comment = "peak time";
        stored.rating = 4;

        const auto proposals = planMetadataRestore({stick}, {stored}, StickWrittenRecently);
        assert(proposals.size() == 1);
        // Cues kept: they conflict, the counts are equal, and the stick
        // was written last.
        assert(!proposals[0].cuesOffered);
        assert(proposals[0].cuesConflict);
        // The comment and rating land anyway: the stick has neither, and
        // filling a blank is not overwriting.
        assert(proposals[0].commentOffered);
        assert(proposals[0].comment == "peak time");
        assert(proposals[0].ratingOffered);
        assert(*proposals[0].rating == 4);
        std::cout << "case 5 (each field group decided on its own) OK\n";
    }

    // ---- a rating of 0 is a rating ------------------------------------
    {
        Track stick = stickTrack("Erste");
        stick.rating = 0;               // explicitly zero stars
        Track stored = storedTrack("Erste");
        stored.rating = 5;

        // Zero stars is a decision the DJ made, not an empty field, so
        // this is a disagreement rather than a blank and the dates
        // decide it. A stick rated since the backup keeps its zero.
        const auto recent = planMetadataRestore({stick}, {stored}, StickWrittenRecently);
        assert(recent.empty());

        const auto stale = planMetadataRestore({stick}, {stored}, StickWrittenLongAgo);
        assert(stale.size() == 1);
        assert(stale[0].ratingConflict);
        assert(*stale[0].rating == 5);
        std::cout << "case 6 (zero stars is a rating, not a blank) OK\n";
    }

    // ---- nothing is ever replaced with nothing -------------------------
    {
        Track stick = stickTrack("Erste");
        stick.cues = {hotCue(1, 32000.0)};
        stick.comment = "peak time";
        stick.rating = 4;
        // A store row that holds nothing at all, and a stick that has
        // not been written in years. The dates say the store is newer;
        // it still takes nothing away, because an empty field is a gap
        // in the store rather than an instruction to clear one.
        Track stored = storedTrack("Erste");

        const auto proposals = planMetadataRestore({stick}, {stored}, StickWrittenLongAgo);
        assert(proposals.empty());
        std::cout << "case 7 (an empty store never erases what is on the stick) OK\n";
    }

    // ---- a stick track the store has never seen -----------------------
    {
        Track stick = stickTrack("Unknown", "Nobody");
        Track stored = storedTrack("Erste");
        stored.cues = {hotCue(1, 1000.0)};

        const auto proposals = planMetadataRestore({stick}, {stored}, StickWrittenLongAgo);
        assert(proposals.empty());
        std::cout << "case 8 (an unmatched stick track is left alone) OK\n";
    }

    // ---- length keeps two mixes apart ---------------------------------
    {
        Track radioEdit = stickTrack("One Track");
        radioEdit.durationSeconds = 210.0;
        Track storedExtended = storedTrack("One Track");
        storedExtended.durationSeconds = 480.0;
        storedExtended.cues = {hotCue(1, 400000.0)};

        const auto proposals = planMetadataRestore({radioEdit}, {storedExtended}, StickWrittenLongAgo);
        // A cue 6:40 into a 3:30 track would be past the end of it.
        assert(proposals.empty());
        std::cout << "case 9 (a different length is a different track) OK\n";
    }

    // ---- matching survives what a path would not -----------------------
    {
        // The same recording, re-exported into a library that lays its
        // folders out differently and renames the file. A planner keyed
        // on paths would see two unrelated tracks; this one restores the
        // cues, which is the flexibility the store exists to provide.
        Track stick = stickTrack("Erste");
        stick.filePath = "/media/REBUILT/Contents/UnknownArtist/01 - Erste (Original Mix).mp3";
        stick.filename = "01 - Erste (Original Mix).mp3";
        Track stored = storedTrack("Erste");
        stored.cues = {hotCue(1, 32000.0)};

        const auto proposals = planMetadataRestore({stick}, {stored}, StickWrittenRecently);
        assert(proposals.size() == 1);
        assert(proposals[0].cuesOffered);
        std::cout << "case 10 (a renamed file on a rebuilt stick still matches) OK\n";
    }

    // ---- several tracks at once ---------------------------------------
    {
        Track first = stickTrack("Erste");
        Track second = stickTrack("Zweite");
        second.sourceId = "43";
        Track thirdWithCues = stickTrack("Dritte");
        thirdWithCues.sourceId = "44";
        thirdWithCues.cues = {hotCue(1, 1000.0)};

        Track storedFirst = storedTrack("Erste");
        storedFirst.cues = {hotCue(1, 1000.0)};
        Track storedThird = storedTrack("Dritte");
        storedThird.sourceId = "9";
        storedThird.cues = {hotCue(1, 1000.0)};

        const auto proposals =
            planMetadataRestore({first, second, thirdWithCues}, {storedFirst, storedThird}, StickWrittenLongAgo);
        assert(proposals.size() == 1);
        assert(find(proposals, "Erste") != nullptr);
        assert(find(proposals, "Zweite") == nullptr);  // the store has never seen it
        assert(find(proposals, "Dritte") == nullptr);  // already has the same cue
        std::cout << "case 11 (only the tracks with something to gain) OK\n";
    }

    // ---- what each format can actually take ---------------------------
    //
    // The planner offers a comment whenever the store has one and the
    // stick does not; which formats can store it is the writer's
    // business. This pins the fact the page depends on: a proposal
    // carries the catalog rows that decide it, so a track catalogued
    // only in DeviceLibrary is distinguishable from one Engine also
    // holds. See tests/pdb_rating_write_test.cpp for why that matters.
    {
        Track rekordboxOnly = stickTrack("Erste");
        rekordboxOnly.catalogRows = {{"rekordbox", "42"}};
        Track alsoEngine = stickTrack("Zweite");
        alsoEngine.sourceId = "43";
        alsoEngine.catalogRows = {{"rekordbox", "43"}, {"engine", "900"}};

        Track storedFirst = storedTrack("Erste");
        storedFirst.comment = "peak time";
        storedFirst.rating = 4;
        Track storedSecond = storedTrack("Zweite");
        storedSecond.sourceId = "8";
        storedSecond.comment = "closer";

        const auto proposals =
            planMetadataRestore({rekordboxOnly, alsoEngine}, {storedFirst, storedSecond}, StickWrittenLongAgo);
        assert(proposals.size() == 2);

        const auto *first = find(proposals, "Erste");
        assert(first && first->commentOffered);
        assert(first->stickTrack.catalogRows.size() == 1);
        assert(first->stickTrack.catalogRows[0].format == "rekordbox");
        // A rating goes back even on this one: export.pdb stores it in a
        // byte that is already there.
        assert(first->ratingOffered && *first->rating == 4);

        const auto *second = find(proposals, "Zweite");
        assert(second && second->commentOffered);
        bool hasEngine = false;
        for (const auto &row : second->stickTrack.catalogRows) {
            if (row.format == "engine") {
                hasEngine = true;
            }
        }
        assert(hasEngine);
        std::cout << "case 12 (a proposal carries the catalogs that decide what can be written) OK\n";
    }

    // 13. A stray memory cue at 0:00 is a fault, not work anyone did. A
    //     restore must never put one back -- backups taken before this
    //     was filtered on the way in still hold them -- and a stick
    //     carrying nothing but strays has no cues to weigh against, so
    //     the store fills a gap rather than fighting a conflict.
    {
        CuePoint stray;
        stray.kind = CuePoint::Kind::Memory;
        stray.positionMs = 340;  // what Engine's own analysis leaves

        Track stick = stickTrack("Nur Ein Moment");
        stick.cues = {stray};
        Track stored = storedTrack("Nur Ein Moment");
        stored.cues = {hotCue(1, 30'000), stray};

        const auto proposals = planMetadataRestore({stick}, {stored}, StoredAt - 1000);
        const MetadataRestoreProposal *proposal = find(proposals, "Nur Ein Moment");
        assert(proposal != nullptr);
        assert(proposal->cuesOffered);
        assert(proposal->cuesFillAGap && "a stick with only strays has no cues to keep");
        assert(!proposal->cuesConflict);
        assert(proposal->cues.size() == 1 && "the stray is not written back");
        assert(proposal->cues.front().kind == CuePoint::Kind::Hot);
        assert(proposal->cuesAdded() == 1 && "and the count is of cues that are really added");

        // A hot cue at the start is noise on the same terms, so a
        // restore does not put one back either; one further in does.
        Track stickTwo = stickTrack("Am Anfang");
        Track storedTwo = storedTrack("Am Anfang");
        storedTwo.cues = {hotCue(1, 0), hotCue(2, 45'000.0)};
        const auto more = planMetadataRestore({stickTwo}, {storedTwo}, StoredAt - 1000);
        const MetadataRestoreProposal *second = find(more, "Am Anfang");
        assert(second != nullptr && second->cuesOffered);
        assert(second->cues.size() == 1 && "only the one that is really a cue");
        assert(second->cues.front().positionMs == 45'000.0);
        std::cout << "case 13 (stray cues are not restored, and a stick holding only strays counts as empty) OK\n";
    }

    // ---- case 14: the backup's playlists travel onto the proposal -----
    //
    // What the restore page's playlist picker narrows on. The stored
    // side's record, because a stick that lost its cues after a rebuild
    // may have lost its playlists with them.
    {
        Track stick = stickTrack("Neonlicht");
        Track stored = storedTrack("Neonlicht");
        stored.cues = {hotCue(1, 12'000.0)};
        stored.playlists = {PlaylistMembership{"Techno/Peak Time", 3}, PlaylistMembership{"Warm Up", 1},
                            PlaylistMembership{"Warm Up", 7}};
        const auto proposals = planMetadataRestore({stick}, {stored}, StickWrittenLongAgo);
        const MetadataRestoreProposal *proposal = find(proposals, "Neonlicht");
        assert(proposal != nullptr);
        assert(proposal->storedPlaylists.size() == 2 && "one entry per playlist, however often it lists the track");
        assert(proposal->storedPlaylists[0] == "Techno/Peak Time");
        assert(proposal->storedPlaylists[1] == "Warm Up");
        std::cout << "case 14 (the backup's playlists travel onto the proposal) OK\n";
    }

    // ---- case 15: scoping a restore to one stick's backup ---------------
    //
    // Keyed on the stick's identity, not its label: two sticks both called
    // NO NAME are the ordinary case, and a restore narrowed to one of them
    // must not take the other's tracks along.
    {
        const auto from = [](const std::string &title, const std::string &libraryId, const std::string &label) {
            MetadataRestoreProposal proposal;
            proposal.stickTrack = stickTrack(title);
            proposal.storedFrom = label;
            proposal.storedFromLibraryId = libraryId;
            proposal.cuesOffered = true;
            return proposal;
        };
        const std::vector<MetadataRestoreProposal> proposals = {
            from("A", "uuid-1", "NO NAME"), from("B", "uuid-2", "NO NAME"), from("C", "uuid-1", "NO NAME"),
            from("D", "", "RV2"),           from("E", "", ""),
        };
        assert(restoreSourceKey(proposals[0]) != restoreSourceKey(proposals[1])
               && "two sticks sharing a label are two sticks");
        assert(restoreSourceKey(proposals[3]) == "label:RV2" && "the label stands in when no id was recorded");
        // A row the store knows neither the id nor the label of is still a
        // stick of its own in the picker, and its key is not the empty
        // one, which means "every stick": picking it used to select
        // everything while the picker said "A stick with no name".
        assert(!restoreSourceKey(proposals[4]).empty() && "empty is the key of every stick");
        assert(restoreSourceKey(proposals[4]) != restoreSourceKey(proposals[3]));
        {
            const MetadataRestoreScope unnamed{restoreSourceKey(proposals[4]), {}};
            int inUnnamed = 0;
            for (const auto &proposal : proposals) {
                inUnnamed += proposalInRestoreScope(proposal, unnamed) ? 1 : 0;
            }
            assert(inUnnamed == 1 && "the unidentified stick's scope is E alone, not every stick");
            assert(proposalInRestoreScope(proposals[4], unnamed));
        }
        const MetadataRestoreScope first{restoreSourceKey(proposals[0]), {}};
        int inFirst = 0;
        for (const auto &proposal : proposals) {
            inFirst += proposalInRestoreScope(proposal, first) ? 1 : 0;
        }
        assert(inFirst == 2 && "A and C, and not B from the other NO NAME");
        assert(proposalInRestoreScope(proposals[1], MetadataRestoreScope{}) && "no scope keeps everything");

        const auto sources = restoreSources(proposals);
        assert(sources.size() == 4);
        // Sorted by label, then key: "" first, the two NO NAMEs by id, RV2.
        assert(sources[0].label.empty() && sources[0].proposalCount == 1);
        assert(sources[0].key == restoreSourceKey(proposals[4]) && !sources[0].key.empty());
        assert(sources[1].label == "NO NAME" && sources[1].key == "id:uuid-1" && sources[1].proposalCount == 2);
        assert(sources[2].label == "NO NAME" && sources[2].key == "id:uuid-2" && sources[2].proposalCount == 1);
        assert(sources[3].label == "RV2" && sources[3].proposalCount == 1);
        std::cout << "case 15 (a restore scoped to one stick's backup, keyed on the stick not its label) OK\n";
    }

    // ---- case 16: scoping a restore to one playlist ----------------------
    //
    // A track is in a playlist when the backup recorded it there or the
    // stick lists it there. The counts are of proposals, per stick.
    {
        const auto proposal = [](const std::string &title, const std::string &libraryId,
                                 std::vector<std::string> storedPlaylists, std::vector<std::string> stickPlaylists) {
            MetadataRestoreProposal p;
            p.stickTrack = stickTrack(title);
            for (const auto &name : stickPlaylists) {
                p.stickTrack.playlists.push_back(PlaylistMembership{name, 1});
            }
            p.storedPlaylists = std::move(storedPlaylists);
            p.storedFromLibraryId = libraryId;
            p.cuesOffered = true;
            return p;
        };
        const std::vector<MetadataRestoreProposal> proposals = {
            proposal("Stored only", "uuid-1", {"Warm Up"}, {}),
            proposal("Stick only", "uuid-1", {}, {"Warm Up"}),
            proposal("Both", "uuid-2", {"Warm Up"}, {"Warm Up", "Closing"}),
            proposal("Neither", "uuid-2", {"Closing"}, {}),
        };
        const MetadataRestoreScope warmUp{{}, "Warm Up"};
        assert(proposalInRestoreScope(proposals[0], warmUp) && "the backup's record counts");
        assert(proposalInRestoreScope(proposals[1], warmUp) && "and so does the stick's own");
        assert(proposalInRestoreScope(proposals[2], warmUp));
        assert(!proposalInRestoreScope(proposals[3], warmUp));
        // Both narrowings at once: one stick's backup AND one playlist.
        const MetadataRestoreScope both{"id:uuid-2", "Warm Up"};
        assert(!proposalInRestoreScope(proposals[0], both) && "right playlist, wrong stick");
        assert(proposalInRestoreScope(proposals[2], both));
        assert(!proposalInRestoreScope(proposals[3], both) && "right stick, wrong playlist");

        const auto all = restorePlaylistCounts(proposals, "");
        assert(all.size() == 2);
        assert(all.at("Warm Up") == 3 && "counted once per proposal, whichever side lists it");
        assert(all.at("Closing") == 2 && "a track both sides list there is one track");
        {
            // #324: Kid in the folder Odd and a top-level "Odd/Kid" on the
            // stick. The backup keeps the path alone, so the third, in
            // neither on the stick, is under neither.
            std::vector<MetadataRestoreProposal> twins = {
                proposal("In the folder", "uuid-1", {"Odd/Kid"}, {}),
                proposal("At the top", "uuid-1", {"Odd/Kid"}, {}),
                proposal("In the backup", "uuid-1", {"Odd/Kid"}, {}),
            };
            twins[0].stickTrack.playlists = {{"Odd/Kid", 0, 0, {"Odd", "Kid"}}};
            twins[1].stickTrack.playlists = {{"Odd/Kid", 0, 0, {"Odd/Kid"}}};
            const auto counts = restorePlaylistCounts(twins, "");
            assert((counts == std::map<std::string, int>{{"Odd/Kid (Kid in Odd)", 1}, {"Odd/Kid (top level)", 1}}));
            const MetadataRestoreScope inFolder{{}, "Odd/Kid (Kid in Odd)"};
            assert(proposalInRestoreScope(twins[0], inFolder) && !proposalInRestoreScope(twins[1], inFolder)
                   && !proposalInRestoreScope(twins[2], inFolder));
        }
        const auto second = restorePlaylistCounts(proposals, "id:uuid-2");
        assert(second.at("Warm Up") == 1 && second.at("Closing") == 2 && "counted within the picked stick");
        std::cout << "case 16 (a restore scoped to one playlist, as the backup or the stick lists it) OK\n";
    }

    // ---- case 17: one stick whose rows are only partly stamped ----------
    //
    // The store recorded a stick's library id only from some point on, so
    // one stick's older rows carry just its label. They are the same
    // stick: one picker entry, and picking it restores all of them. Only
    // when two recorded sticks share the label is there no telling which
    // an unstamped row belongs to, and then those rows stay apart, marked
    // so the page can say so.
    {
        const auto from = [](const std::string &title, const std::string &libraryId, const std::string &label) {
            MetadataRestoreProposal proposal;
            proposal.stickTrack = stickTrack(title);
            proposal.storedFrom = label;
            proposal.storedFromLibraryId = libraryId;
            proposal.cuesOffered = true;
            return proposal;
        };
        const auto inScopeOf = [](const std::vector<MetadataRestoreProposal> &proposals, const std::string &key) {
            int n = 0;
            for (const auto &proposal : proposals) {
                n += proposalInRestoreScope(proposal, MetadataRestoreScope{key, {}}) ? 1 : 0;
            }
            return n;
        };

        // Partial stamping: RV2's three rows, one of them from before ids.
        {
            std::vector<MetadataRestoreProposal> proposals = {
                from("A", "uuid-rv2", "RV2"), from("B", "", "RV2"), from("C", "uuid-rv2", "RV2"),
                from("D", "", "LONELY"), from("E", "", ""),
            };
            resolveRestoreSources(proposals, {{"RV2", {"uuid-rv2"}}});
            assert(restoreSourceKey(proposals[1]) == restoreSourceKey(proposals[0])
                   && "an unstamped row joins the one stick recorded under its label");
            const auto sources = restoreSources(proposals);
            assert(sources.size() == 3 && "RV2 is one entry, LONELY one, the unknown stick one");
            const auto rv2 = std::find_if(sources.begin(), sources.end(),
                                          [](const auto &source) { return source.label == "RV2"; });
            assert(rv2 != sources.end() && rv2->key == "id:uuid-rv2" && rv2->proposalCount == 3);
            assert(!rv2->idNotRecorded);
            assert(inScopeOf(proposals, rv2->key) == 3 && "picking RV2 restores the whole stick");
            assert(restoreSourceKey(proposals[3]) == "label:LONELY" && "a label no id was recorded for stays a label");
            assert(restoreSourceKey(proposals[4]) == "unknown");
            for (const auto &source : sources) {
                assert(!source.idNotRecorded && "nothing here is ambiguous");
            }
        }

        // Two recorded sticks share the label: an unstamped row cannot be
        // put under either, and says so.
        {
            std::vector<MetadataRestoreProposal> proposals = {
                from("A", "uuid-1", "NO NAME"), from("B", "uuid-2", "NO NAME"), from("C", "", "NO NAME"),
                from("D", "", "NO NAME"),
            };
            resolveRestoreSources(proposals, {{"NO NAME", {"uuid-1", "uuid-2"}}});
            assert(restoreSourceKey(proposals[0]) != restoreSourceKey(proposals[1]) && "two sticks stay two");
            assert(restoreSourceKey(proposals[2]) == "label:NO NAME" && "not guessed onto either stick");
            const auto sources = restoreSources(proposals);
            assert(sources.size() == 3);
            int unrecorded = 0;
            for (const auto &source : sources) {
                assert(source.label == "NO NAME");
                if (source.idNotRecorded) {
                    unrecorded++;
                    assert(source.key == "label:NO NAME" && source.proposalCount == 2);
                }
            }
            assert(unrecorded == 1 && "the unstamped rows are marked as such");
            assert(inScopeOf(proposals, "id:uuid-1") == 1 && inScopeOf(proposals, "id:uuid-2") == 1);
            assert(inScopeOf(proposals, "label:NO NAME") == 2);
        }

        // On Linux an old row has "_" for a space in the name (#660). It
        // joins the stick only while no other can be meant: not with an id
        // of its own name beside it, nor with two sticks that fit.
        {
            const auto mayBe = [](const std::string &old, const std::string &name) {
                return old == "MY_STICK" && (name == "MY STICK" || name == "MY  STICK");
            };
            const auto keyOfOldRow = [&](RecordedIdsByLabel recorded) {
                std::vector<MetadataRestoreProposal> proposals = {from("A", "", "MY_STICK"), from("B", "uuid-1", "MY STICK")};
                addIdsOfRenamed(recorded, {"MY_STICK"}, mayBe);
                resolveRestoreSources(proposals, recorded);
                return restoreSourceKey(proposals[0]);
            };
            assert(keyOfOldRow({{"MY STICK", {"uuid-1"}}, {"OTHER", {"uuid-9"}}}) == "id:uuid-1");
            assert(keyOfOldRow({{"MY STICK", {"uuid-1"}}, {"MY_STICK", {"uuid-1"}}}) == "id:uuid-1");
            assert(keyOfOldRow({{"MY STICK", {"uuid-1"}}, {"MY_STICK", {"uuid-2"}}}) == "label:MY_STICK");
            assert(keyOfOldRow({{"MY STICK", {"uuid-1"}}, {"MY  STICK", {"uuid-2"}}}) == "label:MY_STICK");
        }
        std::cout << "case 17 (a stick whose rows are only partly stamped with its id is one stick) OK\n";
    }

    // ---- case 18: the sticks under a label come from the store --------
    //
    // Which recorded sticks share an unstamped row's label is a fact about
    // the store, not about this scan's proposals. Stick B, also NO NAME,
    // has nothing to offer this stick, so none of its rows are proposals;
    // it is still a stick the unstamped rows may have come from. Counted
    // from the proposals, A looked like the only NO NAME, and B's older
    // rows were filed, and restored, as A's.
    //
    // And that mark is decided once, at resolution: a save that lands A's
    // rows leaves only the unstamped ones, and recounting from those found
    // no recorded id under the label and dropped it.
    {
        const auto from = [](const std::string &title, const std::string &libraryId, const std::string &label) {
            MetadataRestoreProposal proposal;
            proposal.stickTrack = stickTrack(title);
            proposal.storedFrom = label;
            proposal.storedFromLibraryId = libraryId;
            proposal.cuesOffered = true;
            return proposal;
        };
        std::vector<MetadataRestoreProposal> proposals = {
            from("A1", "uuid-a", "NO NAME"), from("A2", "uuid-a", "NO NAME"), from("Old", "", "NO NAME"),
        };
        resolveRestoreSources(proposals, {{"NO NAME", {"uuid-a", "uuid-b"}}});
        assert(restoreSourceKey(proposals[2]) == "label:NO NAME" && "not filed under A while B shares the label");
        assert(proposals[2].sourceIdNotRecorded);
        auto sources = restoreSources(proposals);
        assert(sources.size() == 2);
        const auto unrecorded = [](const std::vector<MetadataRestoreSource> &list) {
            return std::count_if(list.begin(), list.end(), [](const auto &source) {
                return source.key == "label:NO NAME" && source.idNotRecorded;
            });
        };
        assert(unrecorded(sources) == 1 && "the unstamped rows say which stick is not recorded");

        // A's rows land and leave the list; the mark stays.
        proposals.erase(proposals.begin(), proposals.begin() + 2);
        sources = restoreSources(proposals);
        assert(sources.size() == 1);
        assert(unrecorded(sources) == 1 && "still not recorded after the recorded stick's rows landed");
        std::cout << "case 18 (which sticks share a label is the store's, and the mark outlives a save) OK\n";
    }

    std::cout << "all metadata_restore_test cases passed\n";
    // ---- a loop is never the cue at its start ---------------------------
    // The store holds pad 2 as a loop, the stick as a cue at the loop's
    // start. cueSetsEqual called those the same, so the restore offered
    // nothing and the loop never came back. Compared as Sync compares now.
    {
        Track stick = stickTrack("Erste");
        stick.cues = {hotCue(1, 32000.0), hotCue(2, 48000.0)};
        Track stored = storedTrack("Erste");
        CuePoint loop = hotCue(2, 48000.0);
        loop.isLoop = true;
        loop.loopEndMs = 52000.0;
        stored.cues = {hotCue(1, 32000.0), loop};

        const auto proposals = planMetadataRestore({stick}, {stored}, StickWrittenLongAgo);
        assert(proposals.size() == 1 && "the loop is a difference to offer");
        assert(proposals[0].cuesConflict);
        assert(proposals[0].cuesOffered && proposals[0].cues.size() == 2 && proposals[0].cues[1].isLoop);

        // And the loop's out point counts too.
        Track stickWithLoop = stick;
        CuePoint shorter = loop;
        shorter.loopEndMs = 50000.0;
        stickWithLoop.cues = {hotCue(1, 32000.0), shorter};
        const auto again = planMetadataRestore({stickWithLoop}, {stored}, StickWrittenLongAgo);
        assert(again.size() == 1 && again[0].cuesConflict && "a loop whose out point moved is another loop");
        std::cout << "case loop (a loop on one side is a difference, its out point too) OK\n";
    }

    // ---- half a beat when both copies know the tempo ----------------------
    {
        Track stick = stickTrack("Erste");
        stick.bpm = 128.0;
        stick.cues = {hotCue(1, 32000.0)};
        Track stored = storedTrack("Erste");
        stored.bpm = 128.0;
        stored.cues = {hotCue(1, 32100.0)};
        assert(planMetadataRestore({stick}, {stored}, StickWrittenLongAgo).empty()
               && "100 ms is within half a beat at 128 BPM: the same cue");
        stored.bpm = 0.0;
        const auto noTempo = planMetadataRestore({stick}, {stored}, StickWrittenLongAgo);
        assert(noTempo.size() == 1 && noTempo[0].cuesConflict && "without a tempo the 60 ms fallback holds");
        std::cout << "case tempo (half a beat of the agreed tempo, else 60 ms) OK\n";
    }

    // ---- an Engine streaming link is never a restore target ----------------
    //
    // WHALESHARK, 2026-10-31: thirteen TIDAL rows matched stored tracks by
    // artist and title and were listed, but a streaming row has no catalog
    // row to write (collapseCatalogRows), so ticking one staged nothing and
    // said nothing. The store never takes one in either
    // (hasStorableIdentity in metadata_backup_plan.cpp).
    {
        Track streaming = stickTrack("Erste");
        streaming.format = "engine";
        streaming.streamingSource = "TIDAL";
        streaming.filename = "ae24417ebce87d5de4b1b5ac952e0aa881e9ea23.mp4";
        Track stored = storedTrack("Erste");
        stored.cues = {hotCue(1, 32000.0)};
        assert(planMetadataRestore({streaming}, {stored}, StickWrittenRecently).empty()
               && "a streaming link is not offered a restore");

        // And it does not stand in the way of the file itself: the stored
        // track still finds the local copy on the same stick.
        Track local = stickTrack("Erste");
        const auto proposals = planMetadataRestore({streaming, local}, {stored}, StickWrittenRecently);
        assert(proposals.size() == 1 && proposals[0].stickTrack.streamingSource.empty());
        std::cout << "case streaming (an Engine streaming link is never offered a restore) OK\n";
    }

    // #263: rekordbox's cue list could not be read, and Engine still has the
    // cues of the backup, or newer ones. Offered to rekordbox alone. Engine's
    // own damaged blob is not written to.
    {
        Track stored = storedTrack("Unread");
        stored.cues = {hotCue(1, 5000.0)};
        Track stick = stickTrack("Unread");
        stick.catalogRows = {seabass::domain::CatalogRowRef{"rekordbox", "42"}, seabass::domain::CatalogRowRef{"engine", "7"}};
        for (const double at : {5000.0, 9000.0}) {
            stick.cues = {hotCue(1, at)};
            stick.catalogRows[0].cuesDamaged = stick.catalogRows[1].cuesDamaged = false;
            assert(planMetadataRestore({stick}, {stored}, StickWrittenRecently).empty());
            stick.catalogRows[1].cuesDamaged = true;
            assert(planMetadataRestore({stick}, {stored}, StickWrittenRecently).empty());
            stick.catalogRows[0].cuesDamaged = true;
            const auto offered = planMetadataRestore({stick}, {stored}, StickWrittenRecently);
            assert(offered.size() == 1 && offered[0].cues.size() == 1 && offered[0].replacesUnreadCues(false));
            assert(offered[0].cuesGoTo(stick.catalogRows[0], false) && !offered[0].cuesGoTo(stick.catalogRows[1], false));
        }
        // The backup has more cues than the readable library, which keeps its
        // own all the same: newer ones, the ones it had, or none.
        stored.cues = {hotCue(1, 5000.0), hotCue(2, 12000.0), hotCue(3, 20000.0)};
        for (const std::vector<CuePoint> &readable : {std::vector{hotCue(7, 15000.0)}, std::vector{hotCue(1, 5000.0)}, std::vector<CuePoint>{}}) {
            stick.cues = readable;
            stick.catalogRows[0].cuesDamaged = true;
            stick.catalogRows[0].cues.clear();
            stick.catalogRows[1].cuesDamaged = false;
            stick.catalogRows[1].cues = readable;
            const auto offered = planMetadataRestore({stick}, {stored}, StickWrittenLongAgo);
            assert(offered.size() == 1 && offered[0].cuesGoTo(stick.catalogRows[0], false) && !offered[0].cuesGoTo(stick.catalogRows[1], false));
            // The other way round: Engine's blob is not written to.
            std::swap(stick.catalogRows[0].cues, stick.catalogRows[1].cues);
            std::swap(stick.catalogRows[0].cuesDamaged, stick.catalogRows[1].cuesDamaged);
            assert(planMetadataRestore({stick}, {stored}, StickWrittenLongAgo).empty());
        }
        // A write to the rekordbox row goes into OneLibrary too: not while
        // that has cues of its own, in a file of its own, that can be read.
        stick.catalogRows[0].cuesDamaged = true;
        stick.catalogRows[0].cues.clear();
        stick.catalogRows[1] = seabass::domain::CatalogRowRef{"onelibrary", "9"};
        stick.catalogRows[1].cues = stick.cues = {hotCue(7, 15000.0)};
        assert(planMetadataRestore({stick}, {stored}, StickWrittenLongAgo).empty());
        stick.catalogRows[1].cues.clear();
        assert(planMetadataRestore({stick}, {stored}, StickWrittenLongAgo).size() == 1);
        std::cout << "case unread (a library whose cues could not be read gets the backup's) OK\n";
    }

    // ---- case gone: a library that lost its cue file (#274) ---------------
    //
    // It shows no cues, so the ones another library has may be newer than the
    // backup. One the backup has not stays: the cues are for the library
    // that lost its file.
    {
        Track stored = storedTrack("Gone");
        stored.cues = {hotCue(1, 5000.0), hotCue(2, 12000.0), hotCue(3, 20000.0)};
        Track stick = stickTrack("Gone");
        stick.catalogRows = {seabass::domain::CatalogRowRef{"rekordbox", "42"}, seabass::domain::CatalogRowRef{"engine", "7"}};
        const auto planned = [&](const std::vector<CuePoint> &engineCues) {
            stick.cues = stick.catalogRows[1].cues = engineCues;
            auto offered = planMetadataRestore({stick}, {stored}, StickWrittenLongAgo);
            assert(offered.size() == 1 && offered[0].cuesOffered);
            offered[0].cueFileGone = {"rekordbox:42"};
            offered[0].keepNewerCuesElsewhere();
            return offered[0];
        };
        const auto &engine = stick.catalogRows[1];
        assert(!planned({hotCue(7, 15000.0)}).cuesGoTo(engine, true) && "a new cue stays");
        assert(planned({hotCue(7, 15000.0)}).cuesOnlyTo == std::set<std::string>{"rekordbox:42"});
        assert(!planned({hotCue(1, 6000.0)}).cuesGoTo(engine, true) && "so does a moved one");
        assert(planned({hotCue(1, 5000.0)}).cuesGoTo(engine, false) && "nothing is lost: the two others are added");
        assert(planned({}).cuesGoTo(engine, false) && "a gap is filled");
        // A write to the rekordbox row goes into OneLibrary too: not while
        // that has readable cues in a file of its own.
        stick.catalogRows.push_back(seabass::domain::CatalogRowRef{"onelibrary", "9"});
        stick.catalogRows[2].cues = {hotCue(7, 15000.0)};
        const auto dropped = planned({hotCue(7, 15000.0)});
        assert(!dropped.cuesOffered && dropped.cuesConflict && "counted with the conflicts left alone");
        std::cout << "case gone (a library that lost its cue file costs no newer cue elsewhere) OK\n";
    }

    // ---- case unmarked: a backup of 1.0 costs rekordbox no pad (#280) ------
    //
    // It does not say which cues are Engine's alone. Pads 1 and 2 are on
    // memory cues, as Engine's copies of them would be.
    {
        const auto memoryCue = [](double ms) {
            CuePoint cue;
            cue.kind = CuePoint::Kind::Memory;
            cue.positionMs = ms;
            return cue;
        };
        const std::vector<CuePoint> memory = {memoryCue(60000.0), memoryCue(90000.0)};
        const std::vector<CuePoint> pads = {hotCue(1, 60000.0), hotCue(2, 90000.0), hotCue(3, 120000.0)};
        const auto with = [](std::vector<CuePoint> cues, const std::vector<CuePoint> &more) {
            cues.insert(cues.end(), more.begin(), more.end());
            return cues;
        };
        Track stored = storedTrack("Unmarked");
        stored.cues = with(memory, pads);
        // The pads a restore gives rekordbox; -1: no offer.
        const auto padsBack = [&](const std::vector<CuePoint> &rekordbox, const std::optional<std::vector<CuePoint>> &engine) {
            Track stick = stickTrack("Unmarked");
            stick.cues = with(rekordbox, engine.value_or(std::vector<CuePoint>{}));
            stick.catalogRows = {seabass::domain::CatalogRowRef{"rekordbox", "42"}};
            stick.catalogRows[0].cues = rekordbox;
            if (engine) {
                stick.catalogRows.push_back(seabass::domain::CatalogRowRef{"engine", "7"});
                stick.catalogRows[1].cues = *engine;
            }
            const auto offered = planMetadataRestore({stick}, {stored}, StickWrittenLongAgo);
            if (offered.size() != 1 || !offered[0].cuesOffered) {
                return -1;
            }
            const auto cues = offered[0].cuesFor("rekordbox");
            return static_cast<int>(std::count_if(cues.begin(), cues.end(),
                                                  [](const CuePoint &cue) { return cue.kind == CuePoint::Kind::Hot; }));
        };
        const std::vector<int> back = {padsBack(with(memory, {pads[0], pads[2]}), std::nullopt), padsBack(memory, std::nullopt),
                                       padsBack(memory, std::vector<CuePoint>{}), padsBack(memory, std::vector<CuePoint>{pads[1]})};
        for (const int count : back) {
            std::cout << "  pads back: " << count << "\n";
        }
        std::cout.flush();
        assert((back == std::vector<int>{3, 3, 3, 3})
               && "rekordbox alone lost pad 2; all pads; beside an empty Engine; Engine kept pad 2");
        // A mark from elsewhere takes no pad that rekordbox has here.
        stored.engineCues = {stored.cues[3]};
        stored.cues.erase(stored.cues.begin() + 3);
        assert(padsBack(with(memory, {pads[0], pads[1]}), std::nullopt) == 3);
        std::cout << "case unmarked (a backup of 1.0 costs rekordbox no pad) OK\n";
    }

    // ---- case own: rekordbox's newer pad is not for Engine's lost ones (#280)
    {
        CuePoint memory;
        memory.kind = CuePoint::Kind::Memory;
        memory.positionMs = 60000.0;
        CuePoint mainCue = memory;
        mainCue.positionMs = 150000.0;
        const CuePoint copy = hotCue(2, 60000.0);
        const auto onStick = [&](const std::vector<CuePoint> &rekordbox, const std::vector<CuePoint> &engine) {
            Track stick = stickTrack("Own");
            stick.cues = rekordbox;
            for (const CuePoint &cue : engine) {
                if (!seabass::domain::everyCueIn({cue}, rekordbox, 10.0)
                    && std::none_of(rekordbox.begin(), rekordbox.end(), [&](const CuePoint &other) {
                           return cue.kind == CuePoint::Kind::Hot && other.kind == cue.kind && other.hotCueNumber == cue.hotCueNumber;
                       })) {
                    stick.cues.push_back(cue);
                }
            }
            stick.catalogRows = {seabass::domain::CatalogRowRef{"rekordbox", "42"}, seabass::domain::CatalogRowRef{"engine", "7"}};
            stick.catalogRows[0].cues = rekordbox;
            stick.catalogRows[1].cues = engine;
            return stick;
        };
        // The backup as Metadata Backup makes it of a stick.
        const auto backupOf = [&](const Track &stick) {
            Track stored = storedTrack("Own");
            const auto split = seabass::domain::splitCues(stick, {}, {});
            stored.cues = split.cues;
            stored.engineCues = split.engine;
            return stored;
        };
        const auto writes = [](const MetadataRestoreProposal &proposal, std::size_t row) {
            return proposal.cuesOffered && proposal.cuesGoTo(proposal.stickTrack.catalogRows[row], false);
        };
        const Track stored = backupOf(onStick({hotCue(1, 20000.0), memory}, {hotCue(1, 20000.0), copy, mainCue}));
        for (const std::int64_t written : {StickWrittenLongAgo, StickWrittenRecently}) {
            const Track now = onStick({hotCue(1, 20000.0), memory, hotCue(5, 80000.0)}, {});
            for (const auto &proposal : planMetadataRestore({now}, {stored}, written)) {
                std::cout << "  rekordbox written: " << writes(proposal, 0) << std::endl;
                assert(!writes(proposal, 0) && "pad 5 would be gone");
            }
        }
        std::cout << "case own (rekordbox's newer pad stays) OK\n";

        // ---- case asks: rekordbox and Engine differ on a pad (#282) ------
        using Answer = MetadataRestoreProposal::PadAnswer;
        const auto padAt = [](const std::vector<CuePoint> &cues, int pad) {
            for (const CuePoint &cue : cues) {
                if (cue.kind == CuePoint::Kind::Hot && cue.hotCueNumber == pad) {
                    return cue.positionMs;
                }
            }
            return -1.0;
        };
        const auto asks = [&](const Track &stick, const Track &backup, const char *what) {
            auto plan = planMetadataRestore({stick}, {backup}, StickWrittenLongAgo);
            std::cout << "  " << what << std::endl;
            assert(plan.size() == 1 && plan[0].cuesOffered && plan[0].padsOpen() && plan[0].padsThatDiffer().size() == 1);
            for (std::size_t row = 0; row < stick.catalogRows.size(); ++row) {
                assert(!writes(plan[0], row) && "nothing without an answer");
            }
            assert(!plan[0].metadataGoes(false));
            return plan[0];
        };
        // The backup knows both places; the stick lost rekordbox's cues, or
        // Engine's, or both.
        const std::vector<CuePoint> rekordbox = {hotCue(1, 20000.0), hotCue(3, 60000.0), memory};
        const std::vector<CuePoint> engine = {hotCue(1, 20000.0), hotCue(3, 90000.0)};
        const Track both = backupOf(onStick(rekordbox, engine));
        assert(both.engineCues.size() == 1 && padAt(both.cues, 3) == 60000.0);
        for (const Track &stick : {onStick({}, engine), onStick({hotCue(1, 20000.0), memory}, {}), onStick({}, {})}) {
            auto proposal = asks(stick, both, "both places known");
            proposal.answer = Answer::Rekordbox;
            assert(writes(proposal, 0) && padAt(proposal.cuesFor("rekordbox"), 3) == 60000.0
                   && padAt(proposal.cuesFor("engine"), 3) == 60000.0);
            proposal.answer = Answer::Engine;
            assert(writes(proposal, 0) && padAt(proposal.cuesFor("rekordbox"), 3) == 90000.0
                   && padAt(proposal.cuesFor("engine"), 3) == 90000.0);
            assert(padAt(proposal.cuesFor("rekordbox"), 1) == 20000.0 && "the other pads as they were");
        }
        // Engine moved its pad after the backup, or an older backup.
        asks(onStick({hotCue(1, 20000.0), memory}, engine), backupOf(onStick(rekordbox, rekordbox)), "moved since");
        // The same place everywhere: no question.
        {
            const auto plan = planMetadataRestore({onStick({memory}, {hotCue(3, 60000.0)})},
                                                  {backupOf(onStick(rekordbox, rekordbox))}, StickWrittenLongAgo);
            assert(plan.size() == 1 && !plan[0].padsOpen() && writes(plan[0], 0));
        }
        std::cout << "case asks (pads that differ wait for an answer) OK\n";

        // ---- case keeps: what a library has now stays (#280, #282) -------
        const auto loopOn = [](int pad, double ms, double endMs) {
            CuePoint cue = hotCue(pad, ms);
            cue.isLoop = true;
            cue.loopEndMs = endMs;
            return cue;
        };
        const auto memoryAt = [&](double ms) {
            CuePoint cue = memory;
            cue.positionMs = ms;
            return cue;
        };
        const auto has = [](const std::vector<CuePoint> &cues, const std::vector<CuePoint> &wanted) {
            return seabass::domain::everyCueIn(wanted, cues, 10.0);
        };
        int wrong = 0;
        const auto expect = [&](bool ok, const char *what) {
            std::cout << (ok ? "  ok: " : "  WRONG: ") << what << std::endl;
            wrong += ok ? 0 : 1;
        };
        const auto backup = [&](std::vector<CuePoint> cues, std::vector<CuePoint> engines = {}) {
            Track stored = storedTrack("Own");
            stored.cues = std::move(cues);
            stored.engineCues = std::move(engines);
            return stored;
        };
        const auto engineOnly = [&](const std::vector<CuePoint> &cues) {
            Track stick = onStick({}, cues);
            stick.catalogRows.erase(stick.catalogRows.begin());
            return stick;
        };
        const std::vector<CuePoint> four = {hotCue(1, 10000.0), hotCue(2, 20000.0), memoryAt(60000.0), memoryAt(90000.0)};
        for (const std::int64_t written : {StickWrittenLongAgo, StickWrittenRecently}) {
            const std::vector<CuePoint> engines = {hotCue(1, 10000.0), hotCue(4, 60000.0), hotCue(5, 90000.0), memoryAt(150000.0)};
            for (const auto &now : {std::vector<CuePoint>{four[0], four[2], four[3]}, std::vector<CuePoint>{}}) {
                for (const auto &proposal : planMetadataRestore({onStick(now, engines)}, {backup(four)}, written)) {
                    expect(!proposal.padsOpen() && (!writes(proposal, 1) || has(proposal.cuesFor("engine"), engines)),
                           "1: Engine keeps its pads and its main cue");
                }
            }
        }
        {
            const Track stored = backup({hotCue(1, 10000.0), memoryAt(60000.0), memoryAt(90000.0), memoryAt(120000.0)});
            const auto plan = [&](const std::vector<CuePoint> &now) {
                return planMetadataRestore({engineOnly(now)}, {stored}, StickWrittenRecently);
            };
            const auto moved = plan({hotCue(1, 40000.0)});
            expect(moved.empty() || moved[0].padsOpen(), "2: a pad moved on a stick with only Engine is asked about");
            expect(plan({hotCue(1, 10000.0), hotCue(5, 50000.0)}).empty(), "2: no offer over Engine's new pad");
            expect(plan({hotCue(1, 10000.0), memoryAt(60000.0)}).empty(), "2: no offer once Engine has all it can hold");
        }
        {
            const CuePoint loop = loopOn(3, 30000.0, 38000.0);
            for (const bool loopInBackup : {true, false}) {
                const CuePoint plain = hotCue(3, 30000.0);
                const auto plan = planMetadataRestore({onStick({}, {loopInBackup ? plain : loop})},
                                                      {backup({loopInBackup ? loop : plain, memoryAt(60000.0)})}, StickWrittenLongAgo);
                expect(plan.size() == 1 && !plan[0].padsOpen() && has(plan[0].cuesFor("engine"), {loop})
                           && !has(plan[0].cuesFor("engine"), {plain}),
                       "3: the loop stays, without a question");
            }
        }
        {
            const std::vector<CuePoint> strays = {hotCue(1, 300.0)};
            const Track now = onStick({}, strays);
            const Track stored = backup({hotCue(1, 30000.0), memoryAt(60000.0)});
            const auto plan = planMetadataRestore({now}, {stored}, StickWrittenLongAgo);
            expect(plan.size() == 1 && !plan[0].padsOpen(), "4: a stray cue asks nothing");
            expect(seabass::domain::splitCues(onStick({hotCue(1, 30000.0)}, strays), {}, {}).engine.empty(), "4: nor is it stored");
        }
        {
            const std::vector<CuePoint> engines = {hotCue(3, 40000.0), loopOn(3, 50000.0, 58000.0)};
            auto plan = planMetadataRestore({onStick({memoryAt(60000.0)}, engines)},
                                            {backup({hotCue(3, 30000.0), memoryAt(60000.0), memoryAt(90000.0), memoryAt(120000.0)})},
                                            StickWrittenLongAgo);
            const bool asked = plan.size() == 1 && plan[0].padsOpen();
            if (asked) {
                plan[0].answer = Answer::Engine;
            }
            expect(asked && has(plan[0].cuesFor("engine"), engines), "5: Engine's answer keeps its cue and its loop");
        }

        // Two lists of cues at the same places, to the millisecond.
        const auto exactly = [](const std::vector<CuePoint> &cues, const std::vector<CuePoint> &wanted) {
            return cues.size() == wanted.size() && seabass::domain::everyCueIn(wanted, cues, 1.0);
        };
        const auto at128 = [](Track track) {
            track.bpm = 128.0;
            return track;
        };
        const std::vector<CuePoint> gap = {memoryAt(60000.0), memoryAt(90000.0)};
        const auto withGap = [&](std::vector<CuePoint> cues) {
            cues.insert(cues.end(), gap.begin(), gap.end());
            return cues;
        };
        // Half a beat is 234 ms here: the same cue, but not the same place.
        {
            const std::vector<CuePoint> theirs = {hotCue(1, 10200.0), loopOn(2, 20000.0, 20234.0), memoryAt(60200.0)};
            const auto plan = planMetadataRestore(
                {at128(onStick(theirs, {}))},
                {at128(backup({hotCue(1, 10000.0), loopOn(2, 20000.0, 20117.0), memoryAt(60000.0), hotCue(5, 50000.0)}))},
                StickWrittenLongAgo);
            const bool offered = plan.size() == 1 && !plan[0].padsOpen();
            auto wanted = theirs;
            wanted.push_back(hotCue(5, 50000.0));
            expect(offered && exactly(plan[0].cuesFor("rekordbox"), wanted), "6: pad, loop and memory cue stay to the millisecond");
            expect(offered && plan[0].cuesReplaced().empty(), "6: and nothing is called replaced");
            const std::vector<CuePoint> engines = {theirs[0], theirs[1]};
            const auto beside = planMetadataRestore(
                {at128(onStick({}, engines))},
                {at128(backup(withGap({hotCue(1, 10000.0), loopOn(2, 20000.0, 20117.0)})))}, StickWrittenLongAgo);
            expect(beside.size() == 1 && !beside[0].padsOpen()
                       && exactly(beside[0].cuesFor("engine"), {engines[0], engines[1], gap[0]}),
                   "6: on Engine's side too");
        }
        {
            const CuePoint plain = hotCue(1, 10000.0);
            auto plan = planMetadataRestore({at128(onStick({}, {plain}))}, {at128(backup(withGap({loopOn(1, 10200.0, 14200.0)})))},
                                            StickWrittenLongAgo);
            expect(plan.size() == 1 && plan[0].padsOpen(), "7: a loop 200 ms away does not swallow a cue");
        }
        // Three places: the question names the two it chooses between.
        {
            const auto plan = planMetadataRestore({onStick({hotCue(1, 50000.0)}, {hotCue(1, 40000.0)})},
                                                  {backup(withGap({hotCue(1, 30000.0)}))}, StickWrittenLongAgo);
            const auto pads = plan.size() == 1 ? plan[0].padsThatDiffer() : std::vector<MetadataRestoreProposal::PadDifference>{};
            expect(pads.size() == 1 && pads[0].rekordbox.positionMs == 50000.0 && pads[0].engine.positionMs == 40000.0
                       && pads[0].fromRekordbox,
                   "8: rekordbox's place is the one it has now");
            bool went = pads.size() == 1;
            for (const auto &[answer, ms] : {std::pair{Answer::Rekordbox, 50000.0}, {Answer::Engine, 40000.0}}) {
                if (went) {
                    MetadataRestoreProposal proposal = plan[0];
                    proposal.answer = answer;
                    went = padAt(proposal.cuesFor("rekordbox"), 1) == ms && padAt(proposal.cuesFor("engine"), 1) == ms;
                }
            }
            expect(went, "8: and the place chosen is the one written");
        }
        // Only rekordbox moved: asked as well.
        for (const char *format : {"rekordbox", "onelibrary"}) {
            Track stick = onStick({hotCue(1, 50000.0)}, {hotCue(1, 30000.0)});
            stick.catalogRows[0].format = format;
            const auto plan = planMetadataRestore({stick}, {backup(withGap({hotCue(1, 30000.0)}))}, StickWrittenLongAgo);
            const auto pads = plan.size() == 1 ? plan[0].padsThatDiffer() : std::vector<MetadataRestoreProposal::PadDifference>{};
            bool ok = pads.size() == 1 && plan[0].padsOpen() && pads[0].rekordbox.positionMs == 50000.0
                && pads[0].engine.positionMs == 30000.0 && pads[0].fromRekordbox;
            for (const auto &[answer, ms] : {std::pair{Answer::Rekordbox, 50000.0}, {Answer::Engine, 30000.0}}) {
                if (ok) {
                    MetadataRestoreProposal proposal = plan[0];
                    proposal.answer = answer;
                    ok = padAt(proposal.cuesFor(format), 1) == ms && padAt(proposal.cuesFor("engine"), 1) == ms;
                }
            }
            expect(ok, "11: rekordbox moved, Engine is where the backup is: asked");
        }
        // A plain cue that becomes the backup's loop is told of.
        for (const bool inRekordbox : {true, false}) {
            const std::vector<CuePoint> plain = {hotCue(1, 30000.0)};
            const auto plan = planMetadataRestore({onStick(inRekordbox ? plain : std::vector<CuePoint>{}, inRekordbox ? std::vector<CuePoint>{} : plain)},
                                                  {backup(withGap({loopOn(1, 30000.0, 34000.0)}))}, StickWrittenLongAgo);
            expect(plan.size() == 1 && !plan[0].padsOpen() && plan[0].cuesReplaced().size() == 1,
                   inRekordbox ? "12: rekordbox's cue that becomes a loop counts as replaced" : "12: Engine's too");
        }
        // rekordbox and OneLibrary are apart on pad 1, so they are left alone.
        {
            Track stick = onStick({hotCue(1, 20000.0), hotCue(3, 20000.0)}, {});
            stick.catalogRows.insert(stick.catalogRows.begin() + 1, seabass::domain::CatalogRowRef{"onelibrary", "2"});
            stick.catalogRows[1].cues = {hotCue(1, 30000.0)};
            const auto plan = planMetadataRestore({stick}, {backup(withGap({hotCue(3, 40000.0), hotCue(4, 50000.0)}))}, StickWrittenLongAgo);
            expect(plan.size() == 1 && !plan[0].padsOpen() && !writes(plan[0], 0) && writes(plan[0], 2)
                       && padAt(plan[0].cuesFor("engine"), 3) < 0.0 && padAt(plan[0].cuesFor("engine"), 4) == 50000.0,
                   "13: Engine does not get a cue that rekordbox has elsewhere and keeps");
            stick.catalogRows[0].cues = {loopOn(1, 30000.0, 34000.0)};
            const auto loop = planMetadataRestore({stick}, {backup(withGap({hotCue(4, 50000.0)}))}, StickWrittenLongAgo);
            expect(loop.size() == 1 && !writes(loop[0], 0) && writes(loop[0], 2),
                   "14: OneLibrary's cue does not become a loop only rekordbox has");
        }
        // Rekordbox's answer takes only the cue the question named.
        {
            auto plan = planMetadataRestore({onStick({}, {hotCue(3, 40000.0), loopOn(3, 50000.0, 58000.0)})},
                                            {backup(withGap({hotCue(3, 30000.0)}))}, StickWrittenLongAgo);
            const bool asked = plan.size() == 1 && plan[0].padsOpen();
            if (asked) {
                plan[0].answer = Answer::Rekordbox;
            }
            expect(asked && exactly(plan[0].cuesFor("engine"), {hotCue(3, 30000.0), loopOn(3, 50000.0, 58000.0), gap[0]}),
                   "9: Engine's loop on that pad, not named, stays");
        }
        // Cues of a backup on Engine's timeline are compared on it.
        {
            MetadataRestoreProposal proposal;
            proposal.stickTrack = onStick({loopOn(1, 10052.0, 14052.0)}, {});
            proposal.stickTrack.catalogRows[1].cueTimelineShiftMs = 52.0;
            proposal.cuesEngineShiftMs = 0.0;
            expect(exactly(proposal.cuesNow(proposal.stickTrack.catalogRows[0]), {loopOn(1, 10000.0, 14000.0)}),
                   "10: rekordbox's cues on the backup's timeline");
        }

        // ---- property: no cue goes but by rule ---------------------------
        //
        // Judged by the places alone, never by what the code calls the same.
        // A cue a library has now is there after a restore, to the
        // millisecond. It may go only where the backup has another on its
        // pad and the row says how many are replaced, from Engine only with
        // rekordbox's same one; or where it is one of the two places the
        // question showed, and the other was chosen. And a restore done
        // leaves nothing to offer.
        std::mt19937 random(280);
        const auto below = [&](int n) { return static_cast<int>(random() % static_cast<unsigned>(n)); };
        const auto off = [&] { return std::vector<double>{0.0, 0.0, 1.0, 40.0, 100.0, 150.0, 200.0}[static_cast<std::size_t>(below(7))]; };
        const auto place = [&] { return below(12) == 0 ? 400.0 : 10000.0 * (1 + below(4)) + off(); };
        const auto list = [&](bool engine) {
            std::vector<CuePoint> cues;
            for (int pad = 1; pad <= 3; ++pad) {
                const int kind = below(engine ? 5 : 4);  // 0, 1: none
                const double ms = place();
                if (kind == 2 || kind == 4) {
                    cues.push_back(hotCue(pad, ms));
                }
                if (kind >= 3) {
                    const double start = below(2) == 0 ? ms : place();
                    cues.push_back(loopOn(pad, start, start + std::vector<double>{4000.0, 117.0, 234.0}[static_cast<std::size_t>(below(3))]));
                }
            }
            for (int i = below(engine ? 2 : 4); i > 0; --i) {
                cues.push_back(memoryAt(10000.0 * (2 * i - below(2)) + off()));
            }
            return below(6) == 0 ? std::vector<CuePoint>{} : cues;
        };
        const auto nearOne = [](const CuePoint &a, const CuePoint &b, double ms) {
            return a.kind == b.kind && (a.kind == CuePoint::Kind::Memory || a.hotCueNumber == b.hotCueNumber) && a.isLoop == b.isLoop
                && std::abs(a.positionMs - b.positionMs) <= ms && (!a.isLoop || std::abs(a.loopEndMs - b.loopEndMs) <= ms);
        };
        const auto nearAny = [&](const CuePoint &cue, const std::vector<CuePoint> &cues, double ms) {
            return std::any_of(cues.begin(), cues.end(), [&](const CuePoint &other) { return nearOne(cue, other, ms); });
        };
        const auto loopAtStart = [](const std::vector<CuePoint> &cues, const CuePoint &cue, double ms = 59.0) {
            return cue.kind == CuePoint::Kind::Hot && !cue.isLoop && std::any_of(cues.begin(), cues.end(), [&](const CuePoint &other) {
                return other.isLoop && other.hotCueNumber == cue.hotCueNumber && std::abs(other.positionMs - cue.positionMs) <= ms;
            });
        };
        const auto state = [&] {
            const int libraries = 1 + below(7);  // 1: rekordbox, 2: OneLibrary, 4: Engine
            Track stick = onStick({}, {});
            stick.catalogRows.clear();
            for (const auto &[bit, format] : {std::pair{1, "rekordbox"}, {2, "onelibrary"}, {4, "engine"}, {8, "engine"}}) {
                if ((libraries & bit) != 0 || (bit == 8 && (libraries & 4) != 0 && below(8) == 0)) {
                    stick.catalogRows.push_back(seabass::domain::CatalogRowRef{format, std::to_string(bit)});
                    auto &rows = stick.catalogRows;
                    rows.back().cues = bit == 2 && rows.size() > 1 && below(3) != 0 ? rows[0].cues : list(bit >= 4);
                }
            }
            return stick;
        };
        const auto fold = [](Track &stick) {
            stick.cues.clear();
            for (const auto &row : stick.catalogRows) {
                const std::vector<CuePoint> before = stick.cues;
                for (const CuePoint &cue : row.cues) {
                    if (!seabass::domain::everyCueIn({cue}, before, 10.0)
                        && (cue.kind == CuePoint::Kind::Memory || padAtAny(before, cue.hotCueNumber) == 0)) {
                        stick.cues.push_back(cue);
                    }
                }
            }
        };
        const auto shown = [](const std::vector<CuePoint> &cues) {
            std::string text;
            for (const CuePoint &cue : cues) {
                text += (cue.kind == CuePoint::Kind::Memory ? "m" : (cue.isLoop ? "L" : "p") + std::to_string(cue.hotCueNumber)) + "@"
                    + std::to_string(static_cast<int>(cue.positionMs))
                    + (cue.isLoop ? "+" + std::to_string(static_cast<int>(cue.loopEndMs - cue.positionMs)) : "") + " ";
            }
            return text;
        };
        int restores = 0, questions = 0, replacing = 0, threePlaces = 0, broken = 0;
        for (int round = 0; round < 60000 && broken < 5; ++round) {
            Track from = state();
            fold(from);
            Track now = state();
            fold(now);
            Track stored = below(4) == 0 ? backup(list(false)) : backupOf(from);
            if (below(2) == 0) {
                now.bpm = stored.bpm = 128.0;
            }
            const std::int64_t written = below(2) == 0 ? StickWrittenLongAgo : StickWrittenRecently;
            // What the libraries of one side have now, strays aside.
            std::vector<CuePoint> rekordboxNow, engineNow;
            std::size_t engineRows = 0;
            for (const auto &row : now.catalogRows) {
                const auto cues = seabass::domain::withoutJunkCues(row.cues);
                auto &side = row.format == "engine" ? engineNow : rekordboxNow;
                side.insert(side.end(), cues.begin(), cues.end());
                engineRows += row.format == "engine" ? 1 : 0;
            }
            // rekordbox and Engine both have the pad and share nothing on
            // it, and the backup has a cue for it. Both within half a beat
            // of one cue in the backup: each keeps its own, no question.
            const auto reallyDiffer = [&](int pad) {
                const double halfBeat = now.bpm == 128.0 ? 234.0 : 60.0;
                const auto backups = seabass::domain::withoutJunkCues(stored.cues);
                return padAtAny(backups, pad) != 0 && padAtAny(rekordboxNow, pad) != 0 && padAtAny(engineNow, pad) != 0
                    && std::none_of(engineNow.begin(), engineNow.end(), [&](const CuePoint &cue) {
                           return cue.kind == CuePoint::Kind::Hot && cue.hotCueNumber == pad
                               && (nearAny(cue, rekordboxNow, halfBeat)
                                   || std::any_of(backups.begin(), backups.end(),
                                                  [&](const CuePoint &other) {
                                                      return nearOne(cue, other, halfBeat) && nearAny(other, rekordboxNow, halfBeat);
                                                  })
                                   || loopAtStart(rekordboxNow, cue, 60.0)
                                   || std::any_of(rekordboxNow.begin(), rekordboxNow.end(),
                                                  [&](const CuePoint &other) { return loopAtStart({cue}, other, 60.0); }));
                       });
            };
            const auto changesPad = [&](const std::vector<CuePoint> &before, const std::vector<CuePoint> &after, int pad) {
                const auto missing = [&](const std::vector<CuePoint> &cues, const std::vector<CuePoint> &in) {
                    return std::any_of(cues.begin(), cues.end(), [&](const CuePoint &cue) {
                        return cue.kind == CuePoint::Kind::Hot && cue.hotCueNumber == pad && !nearAny(cue, in, 60.0);
                    });
                };
                return missing(before, after) || missing(after, before);
            };
            for (const Answer answer : {Answer::Open, Answer::Rekordbox, Answer::Engine}) {
                auto plan = planMetadataRestore({now}, {stored}, written);
                if (plan.empty() || !plan[0].cuesOffered) {
                    break;
                }
                auto &proposal = plan[0];
                const auto asked = proposal.padsThatDiffer();
                proposal.answer = answer;
                std::string why;
                for (const auto &pad : asked) {
                    const int number = pad.rekordbox.hotCueNumber;
                    const bool held = padAtAny(rekordboxNow, number) != 0;
                    const bool engineHeld = padAtAny(engineNow, number) != 0;
                    if (number != pad.engine.hotCueNumber || !nearAny(pad.rekordbox, held ? rekordboxNow : stored.cues, 1.0)
                        || !nearAny(pad.engine, engineHeld ? engineNow : stored.engineCues, 1.0)) {
                        why += "the question shows a place nobody has; ";
                    }
                    threePlaces += held && !nearAny(pad.rekordbox, stored.cues, 300.0) && !nearAny(pad.engine, stored.cues, 300.0) ? 1 : 0;
                }
                const std::size_t replaced = proposal.cuesReplaced().size();
                Track after = now;
                bool wrote = false;
                for (std::size_t i = 0; i < now.catalogRows.size(); ++i) {
                    const auto &row = now.catalogRows[i];
                    const bool engine = row.format == "engine";
                    // A write to the one of rekordbox's libraries goes into the other.
                    bool writesHere = writes(proposal, i);
                    for (std::size_t j = 0; j < now.catalogRows.size(); ++j) {
                        writesHere = writesHere || (!engine && now.catalogRows[j].format != "engine" && writes(proposal, j));
                    }
                    if (!writesHere) {
                        continue;
                    }
                    wrote = true;
                    if (answer == Answer::Open && !asked.empty()) {
                        why += "written with a question open; ";
                    }
                    auto &to = after.catalogRows[i].cues;
                    to = seabass::domain::writtenOverStartCues(row.cues, proposal.cuesFor(row.format, row.sourceId), engine);
                    std::size_t lost = 0;
                    for (const CuePoint &cue : seabass::domain::withoutJunkCues(row.cues)) {
                        // rekordbox's two libraries get one list: a rounding
                        // apart, the place is the one or the other's.
                        const bool stays = nearAny(cue, to, 1.0)
                            || (!engine && std::any_of(to.begin(), to.end(), [&](const CuePoint &other) {
                                   return nearOne(cue, other, 60.0) && nearAny(other, rekordboxNow, 1.0);
                               }));
                        const bool answered = std::any_of(asked.begin(), asked.end(), [&](const auto &pad) {
                            return nearOne(cue, engine ? pad.engine : pad.rekordbox, 60.0)
                                && answer == (engine ? Answer::Rekordbox : Answer::Engine);
                        });
                        if (stays || answered) {
                            continue;
                        }
                        ++lost;
                        // Engine's entry counts where a rekordbox library
                        // has that cue by now.
                        const bool shared = !engine && std::any_of(stored.engineCues.begin(), stored.engineCues.end(), [&](const CuePoint &other) {
                            return other.hotCueNumber == cue.hotCueNumber && nearAny(other, rekordboxNow, 234.0);
                        });
                        const bool another = cue.kind == CuePoint::Kind::Hot && (shared || padAtAny(stored.cues, cue.hotCueNumber) != 0)
                            && !nearAny(cue, stored.cues, now.bpm == 128.0 ? 234.0 : 59.0);
                        // A plain cue becomes the loop from its place: the
                        // backup's, or the one chosen. It counts as lost.
                        std::vector<CuePoint> loops = stored.cues;
                        loops.insert(loops.end(), stored.engineCues.begin(), stored.engineCues.end());
                        for (const auto &pad : asked) {
                            loops.push_back(answer == Answer::Engine ? pad.engine : pad.rekordbox);
                        }
                        const bool becomesLoop = loopAtStart(to, cue) && loopAtStart(loops, cue);
                        if (!becomesLoop && (!another || (engine && !nearAny(cue, rekordboxNow, 60.0)))) {
                            why += row.format + " lost " + shown({cue}) + "; ";
                        }
                    }
                    if (lost > replaced) {
                        why += row.format + " lost more cues than the row says; ";
                    }
                    for (int pad = 1; pad <= 3; ++pad) {
                        if (reallyDiffer(pad) && changesPad(row.cues, to, pad)
                            && std::none_of(asked.begin(), asked.end(), [&](const auto &other) { return other.engine.hotCueNumber == pad; })) {
                            why += row.format + " pad " + std::to_string(pad) + " written without a question; ";
                        }
                    }
                    for (const auto &pad : asked) {
                        const CuePoint &chosen = answer == Answer::Engine ? pad.engine : pad.rekordbox;
                        if (engineRows < 2 && !nearAny(chosen, to, 60.0) && !loopAtStart(to, chosen)) {
                            why += row.format + " did not get " + shown({chosen}) + "; ";
                        }
                    }
                }
                questions += asked.empty() ? 0 : 1;
                restores += wrote ? 1 : 0;
                replacing += wrote && replaced > 0 ? 1 : 0;
                if (!wrote && asked.empty()) {
                    why += "an offer that writes nothing; ";
                }
                if (wrote) {
                    fold(after);
                    const auto again = planMetadataRestore({after}, {stored}, written);
                    if (asked.empty() && !again.empty() && again[0].cuesOffered) {
                        why += "offered again; ";
                    }
                }
                if (!why.empty()) {
                    ++broken;
                    std::cout << "  WRONG (round " << round << ", answer " << static_cast<int>(answer) << ", bpm " << now.bpm
                              << "): " << why << "\n    backup " << shown(stored.cues) << "| Engine's " << shown(stored.engineCues) << "\n";
                    for (const auto &pad : asked) {
                        std::cout << "    asked: " << shown({pad.rekordbox}) << "or Engine's " << shown({pad.engine}) << "\n";
                    }
                    for (std::size_t i = 0; i < now.catalogRows.size(); ++i) {
                        std::cout << "    " << now.catalogRows[i].format << ": " << shown(now.catalogRows[i].cues) << "-> "
                                  << shown(after.catalogRows[i].cues) << "\n";
                    }
                    break;
                }
                if (asked.empty()) {
                    break;
                }
            }
        }
        std::cout << "  " << restores << " restores, " << replacing << " replacing cues, " << questions << " with a question, "
                  << threePlaces << " of three places" << std::endl;
        assert(wrong == 0 && broken == 0);
        assert(restores > 1000 && questions > 1000 && replacing > 100 && threePlaces > 100);
        std::cout << "case keeps (a library keeps what it has) OK\n";
    }

    // ---- case looks: a cue still there keeps its name and colour (#281) ---
    {
        const auto look = [](CuePoint cue, const char *colour, const char *name, bool bare = false) {
            cue.color = colour;
            cue.comment = name;
            cue.bareSeabassEntry = bare;
            return cue;
        };
        const std::vector<CuePoint> backup = {look(hotCue(1, 5000.0), "#FF0000", "old"), look(hotCue(2, 9000.0), "#FF0000", "old"),
                                              look(hotCue(3, 12000.0), "#FF0000", "old"), look(hotCue(4, 15000.0), "#FF0000", "old")};
        const std::vector<CuePoint> now = {look(hotCue(1, 5100.0), "#00FF00", "new"), look(hotCue(2, 9000.0), "", ""),
                                           look(hotCue(3, 12000.0), "", "", true)};
        const auto out = seabass::domain::withNamesAndColoursNow(backup, now, 200.0);
        const auto is = [&](std::size_t i, const char *colour, const char *name) {
            return out[i].color == colour && out[i].comment == name && out[i].positionMs == backup[i].positionMs;
        };
        assert(out.size() == 4 && is(0, "#00FF00", "new") && is(1, "", ""));
        assert(is(2, "#FF0000", "old") && "lost in a write of Seabass's own");
        assert(is(3, "#FF0000", "old") && "gone from the stick");
        std::cout << "case looks (a cue still there keeps its name and colour) OK\n";
    }

    // ---- case guess: a place taken from a list read at a guessed sample
    // rate is a guess too, whichever rule took it (#433) ---
    {
        CuePoint guessed = hotCue(1, 1001.0);
        guessed.guessedRateOf = "file";
        const auto isGuess = [](const std::vector<CuePoint> &cues, double at) {
            return cues.size() == 1 && cues[0].positionMs == at && cues[0].guessedRateOf == "file";
        };
        MetadataRestoreProposal proposal;
        proposal.stickTrack = stickTrack("Guess");
        proposal.stickTrack.catalogRows = {seabass::domain::CatalogRowRef{"engine", "42", {guessed}}};
        proposal.cues = {hotCue(1, 1000.0)};
        proposal.cuesToleranceMs = 250.0;
        proposal.cuesOffered = true;
        assert(isGuess(proposal.cuesFor("engine", "42"), 1001.0) && "the backup's cue at the row's place");
        assert(isGuess(seabass::domain::keepExistingPlaces({hotCue(1, 1000.0)}, {guessed}), 1001.0));
        const auto moved = seabass::domain::cuesMovedToPlacesOf({hotCue(1, 1000.0)}, {guessed}, 250.0, 0.0, 20.0);
        assert(moved && isGuess(*moved, 1001.0));
        assert(isGuess(seabass::domain::keepExistingPlaces({guessed}, {hotCue(1, 1000.0)}), 1000.0)
               && "a guess stays one at a place that was read");
        CuePoint loop = hotCue(2, 1000.0);
        loop.isLoop = true;
        loop.loopEndMs = 2000.0;
        CuePoint longer = loop;
        longer.loopEndMs = 3000.0;
        longer.guessedRateOf = "file";
        loop.takeLoopEndOf(longer);
        assert(loop.loopEndMs == 3000.0 && loop.guessedRateOf == "file");
        std::cout << "case guess (a place read at a guess keeps its mark) OK\n";
    }

    // ---- case replaced: what of the stick goes, and what of that Select All
    // leaves to the DJ (#463) ---
    {
        using seabass::domain::CatalogRowRef;
        const auto onStick = [](std::vector<CuePoint> cues, std::vector<std::string> formats = {"rekordbox", "onelibrary"}) {
            Track track = stickTrack("Replaced");
            track.cues = cues;
            for (const std::string &format : formats) {
                track.catalogRows.push_back(CatalogRowRef{format, "42", cues});
            }
            return track;
        };
        Track stored = storedTrack("Replaced");
        stored.cues = {hotCue(1, 30'000.0), hotCue(2, 60'000.0), hotCue(3, 90'000.0)};
        stored.rating = 4;
        stored.comment = "peak time";
        const auto planned = [&](const Track &stick, std::int64_t written = StickWrittenLongAgo) {
            const auto plan = planMetadataRestore({stick}, {stored}, written);
            assert(plan.size() == 1);
            return plan[0].replaced(false);
        };
        // Every library has the track's rating and comment.
        const auto inEach = [](Track track) {
            for (CatalogRowRef &row : track.catalogRows) {
                row.annotation = {track.rating, track.comment};
            }
            return track;
        };

        // Emptied, or exported without: all gaps, nothing replaced.
        assert(!planned(onStick({})).any() && !planned(onStick({})).conflict);

        // Each of the three alone.
        Track rated = onStick({});
        rated.rating = 2;
        auto gone = planned(inEach(rated));
        assert(gone.rating == 2 && gone.cues == 0 && gone.comment.empty() && gone.conflict);
        Track commented = onStick({});
        commented.comment = "mine";
        gone = planned(inEach(commented));
        assert(gone.comment == "mine" && !gone.rating && gone.conflict);
        // Pad 1 elsewhere goes, pad 5 stays.
        gone = planned(onStick({hotCue(1, 45'000.0), hotCue(5, 120'000.0)}));
        assert(gone.cues == 1 && gone.conflict);

        // The same values: nothing goes.
        Track same = onStick({hotCue(1, 30'000.0), hotCue(2, 60'000.0)});
        same.rating = 4;
        same.comment = "peak time";
        assert(!planned(inEach(same)).any());
        // Cues within the tolerance, or in the first second, hold nothing back.
        assert(!planned(onStick({hotCue(1, 30'020.0)})).conflict);
        assert(!planned(onStick({hotCue(1, 0.0)})).conflict);

        // A loop on the pad goes too, and so do Engine's own cues.
        CuePoint loop = hotCue(1, 45'000.0);
        loop.isLoop = true;
        loop.loopEndMs = 49'000.0;
        assert(planned(onStick({loop})).cues == 1);

        // DeviceLibrary alone keeps its comment.
        Track deviceOnly = onStick({}, {"rekordbox"});
        deviceOnly.comment = "mine";
        deviceOnly = inEach(deviceOnly);
        assert(!planned(deviceOnly).any() && !planned(deviceOnly).conflict);

        // Put back to an older state of itself: named and held back like any
        // other. A player whose clock is behind leaves the same dates.
        Track older = onStick({hotCue(1, 45'000.0)});
        older.rating = 2;
        older.comment = "mine";
        older = inEach(older);
        gone = planned(older);
        assert(gone.cues == 1 && gone.rating == 2 && gone.comment == "mine" && gone.conflict);
        // More cues win over an edit the stick got later.
        gone = planned(onStick({hotCue(1, 45'000.0)}), StickWrittenRecently);
        assert(gone.cues == 1 && gone.conflict && "edited since the backup");
        // And where the stick's age is not known.
        assert(planned(older, 0).conflict);

        // A pad the DJ chose a side for is decided; another cue is not.
        MetadataRestoreProposal pads;
        pads.stickTrack = stickTrack("Pads");
        pads.stickTrack.catalogRows = {CatalogRowRef{"engine", "42", {hotCue(1, 70'000.0)}}};
        pads.cues = {hotCue(1, 10'000.0)};
        pads.cuesToleranceMs = 200.0;
        pads.cuesOffered = pads.cuesConflict = true;
        pads.storedAt = StoredAt;
        pads.stickModifiedAt = StickWrittenLongAgo;
        assert(pads.padsOpen() && !pads.replaced(false).any() && "still in question");
        pads.answer = MetadataRestoreProposal::PadAnswer::Rekordbox;
        assert(pads.replaced(false).cues == 1 && !pads.replaced(false).conflict);

        // One only OneLibrary has: the track itself is read without it, so
        // the restore looks like one that fills a gap.
        Track onlyThere = onStick({});
        onlyThere.catalogRows[1].annotation = {3, "mine"};
        gone = planned(onlyThere);
        assert(gone.rating == 3 && gone.comment == "mine" && gone.moreRatings.empty() && gone.moreComments.empty());
        assert(gone.conflict && "OneLibrary's own is held back");
        // Engine has another one than rekordbox, which has the backup's.
        Track engines = onStick({}, {"rekordbox", "onelibrary", "engine"});
        engines.catalogRows[0].annotation.rating = engines.catalogRows[1].annotation.rating = 2;
        engines.rating = 2;
        engines.catalogRows[2].annotation = {3, "Engine's"};
        engines.catalogRows[1].annotation.comment = "OneLibrary's";
        gone = planned(engines);
        assert(gone.rating == 2 && gone.moreRatings == std::vector<int>{3} && gone.conflict);
        assert(gone.comment == "OneLibrary's" && gone.moreComments == std::vector<std::string>{"Engine's"});
        engines.catalogRows[0].annotation.rating = engines.catalogRows[1].annotation.rating = 4;
        engines.catalogRows[1].annotation.comment = "peak time";
        gone = planned(engines);
        assert(gone.rating == 3 && gone.moreRatings.empty() && gone.comment == "Engine's" && gone.moreComments.empty());
        // DeviceLibrary's comment stays, also beside a library that takes one.
        Track devices = onStick({});
        devices.comment = devices.catalogRows[0].annotation.comment = "mine";
        assert(!planned(devices).any() && !planned(devices).conflict);
        std::cout << "case replaced (what of the stick goes, and what holds the row back) OK\n";

        // Two pads chosen in DeviceLibrary, and one cue of OneLibrary's that
        // nobody was asked about: fewer, and still not the DJ's choice.
        MetadataRestoreProposal fewer;
        fewer.stickTrack = stickTrack("Fewer");
        fewer.stickTrack.catalogRows = {CatalogRowRef{"rekordbox", "42", {hotCue(1, 45'000.0), hotCue(2, 55'000.0)}},
                                        CatalogRowRef{"engine", "42", {hotCue(1, 70'000.0), hotCue(2, 80'000.0)}}};
        fewer.cues = {hotCue(1, 10'000.0), hotCue(2, 20'000.0), hotCue(3, 90'000.0)};
        fewer.cuesToleranceMs = 200.0;
        fewer.cuesOffered = fewer.cuesConflict = true;
        fewer.storedAt = StoredAt;
        fewer.stickModifiedAt = StickWrittenLongAgo;
        fewer.answer = MetadataRestoreProposal::PadAnswer::Engine;
        assert(fewer.padsThatDiffer().size() == 2);
        assert(fewer.replaced(false).cues == 2 && !fewer.replaced(false).conflict && "only what was chosen");
        fewer.stickTrack.catalogRows.push_back(CatalogRowRef{"onelibrary", "42", {hotCue(3, 100'000.0)}});
        assert(fewer.padsThatDiffer().size() == 2);
        assert(fewer.replaced(false).cues == 2 && fewer.replaced(false).conflict && "OneLibrary's pad 3 was not");
        std::cout << "case replaced, per library (a cue nobody was asked about holds the row back) OK\n";

        // The stick's names stay with their cues. OneLibrary beside
        // DeviceLibrary gets that one's list, and its own names go.
        const auto named = [](const std::string &name, const std::string &color = "#FF0000") {
            CuePoint cue = hotCue(1, 30'000.0);
            cue.comment = name;
            cue.color = color;
            return cue;
        };
        stored.cues[0].comment = "Backup";
        const auto differing = [&](CuePoint device, CuePoint one) {
            Track track = onStick({device});
            track.catalogRows[1].cues = {std::move(one)};
            return planned(track);
        };
        gone = differing(named("Drop"), named("Break"));
        assert(gone.cueNames == 1 && gone.cues == 0 && gone.conflict);
        gone = differing(named(""), named("Break"));
        assert(gone.cueNames == 1 && gone.conflict && "lost for none");
        assert(!differing(named("Drop"), named("Drop")).any());
        assert(!differing(named("Drop"), named("")).any() && "only added");
        assert(!differing(named("Drop"), named("Drop", "#00FF00")).any() && "a colour alone");
        gone = planned(onStick({named("Drop")}, {"onelibrary"}));
        assert(!gone.any() && !gone.conflict && "its own name stays, not the backup's");
        std::cout << "case replaced, names (one that goes is told and holds the row back) OK\n";
    }

    // ---- the genre: into Engine, and only into a gap (#368) ---------------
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
        Track stored = storedTrack("Genre");
        stored.genre = "House";
        // The stick's rows: export.pdb, OneLibrary and Engine, with their genres.
        const auto onStick = [](const std::string &pdb, const std::string &one, const std::string &engine, bool withEngine = true) {
            Track stick = stickTrack("Genre");
            stick.catalogRows = {{.format = "rekordbox", .sourceId = "1", .genre = pdb}, {.format = "onelibrary", .sourceId = "2", .genre = one}};
            if (withEngine) {
                stick.catalogRows.push_back({.format = "engine", .sourceId = "3", .genre = engine});
            }
            stick.genre = !pdb.empty() ? pdb : !one.empty() ? one : engine;
            return stick;
        };
        const auto planned = [&](const Track &stick, const Track &backup) {
            return planMetadataRestore({stick}, {backup}, StickWrittenRecently, false, same);
        };

        // No rekordbox genre: the backup's, however old it is, as a gap.
        auto offer = planned(onStick("", "", ""), stored);
        assert(offer.size() == 1 && offer[0].genreOffered && offer[0].genre == "House" && !offer[0].genreToSync);
        assert(offer[0].offersAnything() && offer[0].metadataGoes(false) && offer[0].ticksMetadata()
               && offer[0].metadataCanBeTicked(false) && offer[0].tickable() && "a genre alone is ticked");
        assert(!offer[0].replaced(false).any() && !offer[0].replaced(false).conflict && "a gap: Select All takes it");
        Track noRekordbox = onStick("", "", "");
        noRekordbox.catalogRows.erase(noRekordbox.catalogRows.begin(), noRekordbox.catalogRows.begin() + 2);
        assert(planned(noRekordbox, stored).size() == 1 && planned(noRekordbox, stored)[0].genre == "House");
        // rekordbox has it in another spelling: rekordbox's spelling.
        offer = planned(onStick("house ", "HOUSE", ""), stored);
        assert(offer.size() == 1 && offer[0].genreOffered && offer[0].genre == "house " && "export.pdb's very spelling");
        offer = planned(onStick("", "HOUSE", ""), stored);
        assert(offer.size() == 1 && offer[0].genre == "HOUSE");
        Track oneLibraryFirst = onStick("house ", "HOUSE", "");
        std::swap(oneLibraryFirst.catalogRows[0], oneLibraryFirst.catalogRows[1]);
        offer = planned(oneLibraryFirst, stored);
        assert(offer.size() == 1 && offer[0].genre == "house " && "export.pdb's, whichever row comes first");
        // rekordbox has another: nothing, Sync brings that one.
        offer = planMetadataRestore({onStick("Techno", "", "")}, {stored}, StickWrittenRecently, true, same);
        assert(offer.size() == 1 && !offer[0].genreOffered && offer[0].genreToSync && !offer[0].offersAnything());
        assert(planned(onStick("House", "Techno", ""), stored).empty() && "either of its libraries");
        // Engine has one: never replaced, whichever.
        for (const std::string &engines : {"Techno", "House", "house"}) {
            const auto kept = planMetadataRestore({onStick("", "", engines)}, {stored}, StickWrittenLongAgo, true, same);
            assert(kept.size() == 1 && !kept[0].genreOffered && !kept[0].genreToSync && !kept[0].replaced(false).any());
        }
        // Unknown is never none: not where the stick's genre could not be read,
        // nor where the backup has none, or none kept; and not without Engine.
        Track unread = onStick("", "", "");
        unread.genreUnread = true;
        assert(planned(unread, stored).empty());
        Track none = stored;
        none.genre.clear();
        assert(planned(onStick("", "", ""), none).empty());
        none.genreUnread = true;
        assert(planned(onStick("", "", ""), none).empty());
        assert(planned(onStick("", "", "", false), stored).empty() && "Engine alone takes a genre");
        // Unset, the exact spelling: rekordbox's other spelling counts as another.
        assert(planMetadataRestore({onStick("house", "", "")}, {stored}, StickWrittenRecently).empty());
        // Staged per row: the genre on Engine's alone, the rest as before.
        offer = planned(onStick("", "", ""), stored);
        const auto &rows = offer[0].stickTrack.catalogRows;
        assert(!offer[0].forRow(rows[0], false).offersAnything() && !offer[0].forRow(rows[1], false).offersAnything()
               && "nothing staged on rekordbox's rows for a genre alone");
        assert(offer[0].forRow(rows[2], false).genreOffered && offer[0].forRow(rows[2], false).genre == "House");
        offer[0].ratingOffered = true;
        offer[0].rating = 4;
        assert(offer[0].forRow(rows[0], false).ratingOffered && !offer[0].forRow(rows[0], false).genreOffered
               && offer[0].forRow(rows[2], false).ratingOffered && offer[0].forRow(rows[2], false).genreOffered);

        // Cues that can only go with the analysis: a genre beside them does
        // not make one tick leave them behind; a rating still does, as before.
        MetadataRestoreProposal lost;
        lost.stickTrack = stickTrack("Verloren");
        lost.stickTrack.catalogRows = {{.format = "rekordbox", .sourceId = "42", .analysisFile = "/PIONEER/USBANLZ/P01/ANLZ0000.DAT"}};
        lost.cuesOffered = true;
        lost.cues = {hotCue(1, 5000.0)};
        lost.cueFileGone = {"rekordbox:42"};
        lost.analysis.kind = seabass::domain::RestoreAnalysisOffer::Kind::FillsAGap;
        lost.analysis.parts = {{.library = "rekordbox", .analyzePath = "/PIONEER/USBANLZ/P01/ANLZ0000.DAT", .cueFile = true}};
        assert(!lost.metadataGoes(false) && lost.metadataGoes(true));
        // What one tick brings: the analysis only where it fills a gap and the
        // cues need it. Each row without the genre as before it, where the
        // tick brought the analysis while nothing went without it.
        const auto beforeGenre = [](const MetadataRestoreProposal &row) {
            return row.metadataCanBeTicked(false) && !row.metadataGoes(false);
        };
        assert(lost.analysisComesAlong(false) && beforeGenre(lost) && "lost cues and a gap grid: both");
        assert(lost.analysisComesAlong(true) && "ticked stays ticked");
        lost.genreOffered = true;
        lost.genre = "House";
        assert(lost.metadataGoes(false) && !lost.metadataGoesBesidesGenre(false) && lost.metadataGoesBesidesGenre(true));
        assert(lost.analysisComesAlong(false) && "genre, lost cues and a gap grid: both");
        // A grid that would replace the stick's: the genre alone.
        MetadataRestoreProposal replacing = lost;
        replacing.analysis.kind = seabass::domain::RestoreAnalysisOffer::Kind::Replaces;
        assert(replacing.metadataCanBeTicked(false) && !replacing.analysisComesAlong(false) && "genre and a replacing grid: the genre alone");
        assert(replacing.analysisComesAlong(true) && "a grid the DJ ticked stays ticked");
        replacing.genreOffered = false;
        assert(!replacing.analysisComesAlong(false) && !replacing.metadataCanBeTicked(false) && "without it: no metadata tick, as before");
        // A gap grid and no cues: nobody asked for the grid.
        MetadataRestoreProposal noCues = lost;
        noCues.cuesOffered = false;
        noCues.cues.clear();
        assert(noCues.metadataCanBeTicked(false) && !noCues.analysisComesAlong(false) && "genre and a gap grid without cues: the genre alone");
        noCues.genreOffered = false;
        assert(!noCues.ticksMetadata() && "without it the row ticks its grid, as before");
        // A rating beside lost cues keeps the analysis out, as before the genre.
        lost.ratingOffered = true;
        lost.rating = 2;
        assert(lost.metadataGoesBesidesGenre(false) && !lost.analysisComesAlong(false));
        lost.genreOffered = false;
        assert(!lost.analysisComesAlong(false) && !beforeGenre(lost) && "a rating as before the genre");
        std::cout << "case genre (into Engine, and only into a gap) OK\n";

        // #474: two files that share a path key, which nothing tells apart
        // here, get no genre and no tick. Rows of a file the stick could not
        // tell from another (collapseCatalogRows: spellingUnsure) stay apart,
        // so the track cannot see the genre the other's rows hold.
        Track unsure = onStick("", "", "");
        unsure.spellingUnsure = true;
        const auto unsureOffer = planned(unsure, stored);
        assert((unsureOffer.empty() || (!unsureOffer[0].genreOffered && !unsureOffer[0].tickable()))
               && "a track the stick cannot tell from another: no genre, no tick");
        // Two files of one song beside each other ("Café" with é as one
        // character and as e plus an accent), and a backup that keeps no
        // path: it cannot say which of them its genre was the genre of.
        Track composed = onStick("", "", "");
        composed.filePath = "/media/RV2/Contents/Caf\xc3\xa9.mp3";
        Track decomposed = onStick("", "", "");
        decomposed.filePath = "/media/RV2/Contents/Cafe\xcc\x81.mp3";
        decomposed.sourceId = "43";
        const auto twins = planMetadataRestore({composed, decomposed}, {stored}, StickWrittenRecently, false, same,
                                               seabass::application::normalizedPathKey);
        assert(std::none_of(twins.begin(), twins.end(), [](const MetadataRestoreProposal &p) { return p.genreOffered; })
               && "one backed-up track for two files: neither gets its genre");
        // Twins by letter case alike.
        Track lower = onStick("", "", "");
        lower.filePath = "/media/RV2/Contents/genre.mp3";
        Track upper = onStick("", "", "");
        upper.filePath = "/media/RV2/Contents/GENRE.mp3";
        upper.sourceId = "45";
        const auto byCase = planMetadataRestore({lower, upper}, {stored}, StickWrittenRecently, false, same,
                                                seabass::application::normalizedPathKey);
        assert(std::none_of(byCase.begin(), byCase.end(), [](const MetadataRestoreProposal &p) { return p.genreOffered; })
               && "twins by letter case: neither gets the genre");
        // One song on the stick twice, in two folders, and one backed-up
        // track: an ordinary duplicate, two paths that no key folds into
        // one. Both take the backed-up genre, as before #474.
        Track inOne = onStick("", "", "");
        inOne.filePath = "/media/RV2/Contents/Kalte Nacht/Genre.mp3";
        Track inOther = onStick("", "", "");
        inOther.filePath = "/media/RV2/Contents/Compilations/Genre.mp3";
        inOther.sourceId = "44";
        const auto duplicates = planMetadataRestore({inOne, inOther}, {stored}, StickWrittenRecently, false, same,
                                                    seabass::application::normalizedPathKey);
        assert(duplicates.size() == 2
               && std::all_of(duplicates.begin(), duplicates.end(),
                              [](const MetadataRestoreProposal &p) { return p.genreOffered && p.genre == "House"; })
               && "one song in two folders: both are offered the backed-up genre");
        std::cout << "case genre twins (#474: no genre for files nothing tells apart) OK\n";
    }

    // ---- which is newer is not known (#658) ------------------------
    {
        const auto onStick = [](double cueMs, int rating, const std::string &comment) {
            Track one = stickTrack("Abend");
            one.cues = {hotCue(1, cueMs)};
            one.rating = rating;
            one.comment = comment;
            for (const char *format : {"rekordbox", "engine"}) {
                seabass::domain::CatalogRowRef row{format, "42"};
                row.cues = one.cues;
                row.annotation.rating = one.rating;
                row.annotation.comment = one.comment;
                one.catalogRows.push_back(row);
            }
            return one;
        };
        Track stored = storedTrack("Abend");
        stored.cues = {hotCue(1, 1000.0)};
        stored.rating = 3;
        stored.comment = "peak time";

        for (const std::int64_t at : {std::int64_t(0), StoredAt, StoredAt + 7200}) {
            const auto plan = planMetadataRestore({onStick(9000.0, 4, "closing")}, {stored}, at);
            assert(plan.size() == 1 && plan[0].cuesOffered && plan[0].ratingOffered && plan[0].commentOffered);
            assert(plan[0].orderUnknown() && plan[0].replaced(false).orderUnknown && plan[0].replaced(false).conflict);
        }
        Track undated = stored;
        undated.metadataModifiedAt = 0;
        assert(planMetadataRestore({onStick(9000.0, 4, "closing")}, {undated}, StickWrittenRecently).at(0).orderUnknown());

        // Where the dates tell, or there is nothing to replace, as before.
        const auto older = planMetadataRestore({onStick(9000.0, 4, "closing")}, {stored}, StickWrittenLongAgo);
        assert(older.size() == 1 && older[0].cuesOffered && !older[0].orderUnknown() && !older[0].replaced(false).orderUnknown);
        assert(planMetadataRestore({onStick(9000.0, 4, "closing")}, {stored}, StickWrittenRecently).empty());
        assert(planMetadataRestore({onStick(1000.0, 3, "peak time")}, {stored}, 0).empty());
        Track lost = stickTrack("Abend");
        lost.catalogRows = {seabass::domain::CatalogRowRef{"rekordbox", "42"}, seabass::domain::CatalogRowRef{"engine", "42"}};
        const auto gap = planMetadataRestore({lost}, {stored}, 0);
        assert(gap.size() == 1 && gap[0].cuesFillAGap && !gap[0].orderUnknown() && !gap[0].replaced(false).conflict);

        // Two copies that differ for good, one as the backup has it: the
        // other is not asked about at every look.
        Track copy = onStick(9000.0, 1, "for the radio");
        copy.sourceId = "43";
        copy.filePath = "/media/RV2/Contents/Compilations/Abend.mp3";
        for (const std::int64_t at : {std::int64_t(0), StoredAt}) {
            assert(planMetadataRestore({onStick(1000.0, 3, "peak time"), copy}, {stored}, at).empty());
        }

        // DeviceLibrary has no room for another comment: no question there.
        Track device = onStick(1000.0, 3, "closing");
        device.catalogRows.pop_back();
        assert(planMetadataRestore({device}, {stored}, 0).empty());
        std::cout << "case unknown (offered as such where nothing tells which is newer) OK\n";
    }

    // ---- a library on the stick could not be read (#661) --------------
    // The backup's values look like gaps, as the plan never saw what the
    // unread library has.
    {
        const auto onStick = [](const std::vector<std::string> &formats) {
            Track one = stickTrack("Morgen");
            one.cues = {hotCue(1, 1000.0)};
            for (const std::string &format : formats) {
                seabass::domain::CatalogRowRef row{format, "42"};
                row.cues = one.cues;
                one.catalogRows.push_back(row);
            }
            return one;
        };
        Track stored = storedTrack("Morgen");
        stored.cues = {hotCue(1, 1000.0), hotCue(3, 30000.0)};
        stored.rating = 3;
        stored.comment = "peak time";
        const auto planned = [&](const std::vector<std::string> &formats, const std::vector<std::string> &unread) {
            auto plan = planMetadataRestore({onStick(formats)}, {stored}, StickWrittenRecently);
            assert(plan.size() == 1);
            plan[0].leaveOutUnread(unread);
            return plan[0];
        };

        const MetadataRestoreProposal whole = planned({"rekordbox", "onelibrary", "engine"}, {});
        assert(whole.cuesOffered && whole.ratingOffered && whole.commentOffered);
        assert(!whole.cannotCompare() && !whole.replaced(false).libraryUnread && !whole.replaced(false).conflict
               && "every library read: gaps, which Select All fills");

        for (const auto &[unread, formats] : std::vector<std::pair<std::string, std::vector<std::string>>>{
                 {"engine", {"rekordbox", "onelibrary"}}, {"rekordbox", {"onelibrary", "engine"}}}) {
            const MetadataRestoreProposal p = planned(formats, {unread});
            assert(p.cuesOffered && p.ratingOffered && p.commentOffered && "still to be had, track by track");
            const auto gone = p.replaced(false);
            assert(p.cannotCompare() && gone.libraryUnread && gone.conflict && "for the person to decide");
            assert(!gone.any() && !gone.orderUnknown && "with nothing seen to go, and for its own reason");
        }

        // OneLibrary: what goes into DeviceLibrary goes into it too, over a
        // rating and a comment nobody saw.
        const MetadataRestoreProposal one = planned({"rekordbox", "engine"}, {"onelibrary"});
        assert(one.cuesOffered && one.cannotCompare());
        assert(!one.ratingOffered && !one.rating && !one.commentOffered && one.comment.empty());
        const MetadataRestoreProposal enginesOwn = planned({"engine"}, {"onelibrary"});
        assert(enginesOwn.ratingOffered && enginesOwn.commentOffered && enginesOwn.cannotCompare());

        Track rated = stored;
        rated.cues.clear();
        auto nothingLeft = planMetadataRestore({onStick({"rekordbox"})}, {rated}, StickWrittenRecently);
        assert(nothingLeft.size() == 1);
        nothingLeft[0].leaveOutUnread({"onelibrary"});
        assert(!nothingLeft[0].offersAnything() && !nothingLeft[0].cannotCompare());
        std::cout << "case library unread (listed as not to be compared, never a gap) OK\n";
    }

    return 0;
}
