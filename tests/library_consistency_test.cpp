// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include <cassert>
#include <cctype>
#include <iostream>

#include "domain/library_consistency.hpp"

using namespace seabass::domain;

namespace
{

Track makeTrack(std::string id, std::string filename, std::string title, std::string artist, double duration,
                 std::vector<CuePoint> cues = {})
{
    Track t;
    t.sourceId = std::move(id);
    t.filename = std::move(filename);
    t.title = std::move(title);
    t.artist = std::move(artist);
    t.durationSeconds = duration;
    t.cues = std::move(cues);
    return t;
}

const LibraryConsistencyIssue *findIssueContaining(const std::vector<LibraryConsistencyIssue> &issues,
                                                    const std::string &brokenSourceId)
{
    for (const auto &issue : issues) {
        for (const auto &t : issue.brokenGroup) {
            if (t.sourceId == brokenSourceId) {
                return &issue;
            }
        }
    }
    return nullptr;
}

}  // namespace

int main()
{
    // Case 1: a broken row with a cue-free healthy sibling (different
    // filename, same title+artist, mirrors the real "07_..." survivor
    // vs "11_..." orphan pattern), Repairable, nothing to write onto
    // the survivor.
    {
        Track survivor = makeTrack("847", "07_Domek-In My Head.mp3", "In My Head", "Domek", 245.0);
        Track broken = makeTrack("86", "11_Domek-In My Head.mp3", "In My Head", "Domek", 245.0);

        auto issues = LibraryConsistencyChecker::check({survivor}, {broken});
        const auto *issue = findIssueContaining(issues, "86");
        assert(issue != nullptr);
        assert(issue->kind == LibraryConsistencyIssue::Kind::Repairable);
        assert(issue->survivor.has_value() && issue->survivor->sourceId == "847");
        assert(issue->survivorCues.empty());
        std::cout << "case 1 (broken row with a cue-free healthy sibling) OK\n";
    }

    // Case 2: the broken row has cues the survivor doesn't. Its file is
    // gone, so where they belong on the survivor's audio cannot be known
    // (the two are different files, never lined up): not copied over
    // unmoved, and not thrown away with the row either. A conflict, for a
    // person, that says why.
    {
        CuePoint hotCue{CuePoint::Kind::Hot, 1, 5000.0, "#ff0000", "drop"};
        Track survivor = makeTrack("392", "17_Joris Voorn, Underworld-Too Little Too La.mp3", "Too Little Too Late",
                                    "Joris Voorn, Underworld", 300.0);
        Track broken = makeTrack("644", "10_Joris Voorn, Underworld-Too Little Too La.mp3", "Too Little Too Late",
                                   "Joris Voorn, Underworld", 300.0, {hotCue});

        auto issues = LibraryConsistencyChecker::check({survivor}, {broken});
        const auto *issue = findIssueContaining(issues, "644");
        assert(issue != nullptr);
        assert(issue->kind == LibraryConsistencyIssue::Kind::Conflict);
        assert(issue->cuesCannotBeLinedUp && "held back because the cues would cross, not because they differ");
        assert(issue->survivorCues.empty() && "nothing is written onto another file unmoved");
        std::cout << "case 2 (a broken row's cues are not copied onto another file) OK\n";
    }

    // Case 2b: a file moved, its old row left behind with the same cues as
    // the new one. Nothing would cross: repaired as before, nothing written.
    {
        CuePoint hotCue{CuePoint::Kind::Hot, 1, 5000.0, "#ff0000", "drop"};
        Track survivor = makeTrack("392", "17_Joris Voorn, Underworld-Too Little Too La.mp3", "Too Little Too Late",
                                    "Joris Voorn, Underworld", 300.0, {hotCue});
        Track broken = makeTrack("644", "10_Joris Voorn, Underworld-Too Little Too La.mp3", "Too Little Too Late",
                                   "Joris Voorn, Underworld", 300.0, {hotCue});
        auto issues = LibraryConsistencyChecker::check({survivor}, {broken});
        const auto *issue = findIssueContaining(issues, "644");
        assert(issue != nullptr);
        assert(issue->kind == LibraryConsistencyIssue::Kind::Repairable && !issue->cuesCannotBeLinedUp);
        assert(issue->survivorCues.empty());
        std::cout << "case 2b (an old row with the survivor's own cues is repaired) OK\n";
    }

    // Case 3: survivor and broken row both have cues, and they genuinely
    // differ, Conflict, never guessed.
    {
        CuePoint cueA{CuePoint::Kind::Hot, 1, 5000.0, "#ff0000", "drop"};
        CuePoint cueB{CuePoint::Kind::Hot, 1, 9000.0, "#00ff00", "breakdown"};
        Track survivor = makeTrack("1", "song.mp3", "Song", "Artist", 200.0, {cueA});
        Track broken = makeTrack("2", "song_1.mp3", "Song", "Artist", 200.0, {cueB});

        auto issues = LibraryConsistencyChecker::check({survivor}, {broken});
        const auto *issue = findIssueContaining(issues, "2");
        assert(issue != nullptr);
        assert(issue->kind == LibraryConsistencyIssue::Kind::Conflict);
        std::cout << "case 3 (genuinely differing cues, Conflict, not guessed) OK\n";
    }

    // Case 4: a broken row with no match anywhere in this catalog,
    // Missing.
    {
        Track healthy = makeTrack("1", "unrelated.mp3", "Unrelated Song", "Someone Else", 180.0);
        Track broken = makeTrack("2", "gone.mp3", "Completely Different", "Nobody", 999.0);

        auto issues = LibraryConsistencyChecker::check({healthy}, {broken});
        const auto *issue = findIssueContaining(issues, "2");
        assert(issue != nullptr);
        assert(issue->kind == LibraryConsistencyIssue::Kind::Missing);
        assert(!issue->survivor.has_value());
        std::cout << "case 4 (no match anywhere, Missing) OK\n";
    }

    // Case 5: two broken siblings sharing one healthy survivor, mirrors
    // the real "In My Head" 86+87 -> 847 case exactly. One Repairable
    // issue, both broken rows folded into the same brokenGroup.
    {
        Track survivor = makeTrack("847", "07_Domek-In My Head.mp3", "In My Head", "Domek", 245.0);
        Track brokenA = makeTrack("86", "11_Domek-In My Head.mp3", "In My Head", "Domek", 245.0);
        Track brokenB = makeTrack("87", "11_Domek-In My Head_1.mp3", "In My Head", "Domek", 245.0);

        auto issues = LibraryConsistencyChecker::check({survivor}, {brokenA, brokenB});
        const auto *issueA = findIssueContaining(issues, "86");
        const auto *issueB = findIssueContaining(issues, "87");
        assert(issueA != nullptr && issueB != nullptr);
        assert(issueA == issueB);  // same issue object, one shared brokenGroup
        assert(issueA->kind == LibraryConsistencyIssue::Kind::Repairable);
        assert(issueA->brokenGroup.size() == 2);
        std::cout << "case 5 (two broken siblings share one Repairable issue) OK\n";
    }

    // Case 6: every copy in a duplicate group is broken, Missing, even
    // though DuplicateTrackFinder still recognized them as copies of the
    // same song (there's simply nothing healthy to survive onto).
    {
        Track brokenA = makeTrack("1", "song.mp3", "Song", "Artist", 200.0);
        Track brokenB = makeTrack("2", "song_1.mp3", "Song", "Artist", 200.0);

        auto issues = LibraryConsistencyChecker::check({}, {brokenA, brokenB});
        const auto *issue = findIssueContaining(issues, "1");
        assert(issue != nullptr);
        assert(issue->kind == LibraryConsistencyIssue::Kind::Missing);
        assert(issue->brokenGroup.size() == 2);
        std::cout << "case 6 (every copy broken, Missing, nothing to survive onto) OK\n";
    }

    // #449: several healthy copies of a missing file. One is taken only
    // when it alone has the missing file's name, and its size where the
    // library records it. Otherwise the person chooses.
    const auto sized = [](Track t, const std::string &path, std::uint64_t bytes) {
        t.filePath = path;
        t.catalogFileBytes = bytes;
        return t;
    };
    const auto copyOf = [&](const std::string &id, const std::string &folder, const std::string &name,
                            std::uint64_t bytes) {
        return sized(makeTrack(id, name, "Song", "Artist", 200.0), "/stick/" + folder + "/" + name, bytes);
    };
    const Track gone = copyOf("9", "old", "song.mp3", 5000);
    const auto only = [&](const std::vector<Track> &healthy, const std::vector<Track> &broken) {
        const auto issues = LibraryConsistencyChecker::check(healthy, broken);
        assert(issues.size() == 1);
        return issues.front();
    };

    // 7: the second copy alone has the name and size.
    {
        const auto issue = only({copyOf("1", "a", "song_1.mp3", 5000), copyOf("2", "b", "Song.MP3", 5000)}, {gone});
        assert(issue.kind == LibraryConsistencyIssue::Kind::Repairable);
        assert(issue.survivor && issue.survivor->sourceId == "2");
        assert(issue.copies.size() == 2);
        std::cout << "case 7 (the one copy with the name and size is taken, not the first) OK\n";
    }
    // 8: none has the name, two have it, or the named one has another size.
    for (const auto &healthy : std::vector<std::vector<Track>>{
             {copyOf("1", "a", "song_1.mp3", 5000), copyOf("2", "b", "song_2.mp3", 5000)},
             {copyOf("1", "a", "song.mp3", 5000), copyOf("2", "b", "song.mp3", 5000)},
             {copyOf("1", "a", "song.mp3", 4000), copyOf("2", "b", "song_1.mp3", 5000)},
             {copyOf("1", "a", "song.mp3", 0), copyOf("2", "b", "song_1.mp3", 5000)}}) {
        const auto issue = only(healthy, {gone});
        assert(issue.kind == LibraryConsistencyIssue::Kind::ChooseCopy);
        assert(!issue.survivor && issue.survivorCues.empty());
        assert(issue.copies.size() == 2);
    }
    std::cout << "case 8 (no single copy with the name and size: left for the person) OK\n";
    // 9: the library records no size for the missing file: the name decides.
    {
        const auto issue = only({copyOf("1", "a", "song_1.mp3", 5000), copyOf("2", "b", "song.mp3", 4000)},
                                {copyOf("9", "old", "song.mp3", 0)});
        assert(issue.survivor && issue.survivor->sourceId == "2");
        std::cout << "case 9 (no size recorded for the missing file: the name decides) OK\n";
    }
    // 10: Device Library Plus holds the recorded size in fileSizeBytes.
    {
        const auto plus = [&](const std::string &id, const std::string &folder, std::uint64_t bytes) {
            Track t = copyOf(id, folder, "song.mp3", 0);
            t.fileSizeBytes = bytes;
            return t;
        };
        const auto issue = only({plus("1", "a", 4000), plus("2", "b", 5000)}, {plus("9", "old", 5000)});
        assert(issue.survivor && issue.survivor->sourceId == "2");
        std::cout << "case 10 (a size recorded as the row's file size counts) OK\n";
    }
    // 11: two missing files of one track that point at different copies.
    {
        const auto issue = only({copyOf("1", "a", "song.mp3", 5000), copyOf("2", "b", "other.mp3", 6000)},
                                {gone, copyOf("8", "old", "other.mp3", 6000)});
        assert(issue.kind == LibraryConsistencyIssue::Kind::ChooseCopy);
        std::cout << "case 11 (missing files pointing at different copies: left for the person) OK\n";
    }
    // 12: one file under two rows is one copy.
    {
        const std::vector<Track> healthy{copyOf("1", "a", "song_1.mp3", 5000), copyOf("2", "a", "song_1.mp3", 5000)};
        const auto issue = only(healthy, {gone});
        assert(issue.kind == LibraryConsistencyIssue::Kind::Repairable && issue.survivor->sourceId == "1");
        assert(issue.copies.size() == 1 && issue.copies[0].size() == 2);
        // Spelled two ways, it is the caller's path key that says so.
        Track upper = healthy[1];
        upper.filePath = "/stick/A/song_1.mp3";
        const auto keyed = LibraryConsistencyChecker::check({healthy[0], upper}, {gone}, [](const std::string &path) {
            std::string key = path;
            for (char &c : key) {
                c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            }
            return key;
        });
        assert(keyed.size() == 1 && keyed[0].copies.size() == 1);
        std::cout << "case 12 (one file under two rows is one copy) OK\n";
    }
    // 13: the person's choice is classified like any other copy, and the
    // copy not chosen has no say in it.
    {
        CuePoint drop{CuePoint::Kind::Hot, 1, 5000.0, "#ff0000", "drop"};
        CuePoint other{CuePoint::Kind::Hot, 1, 9000.0, "#00ff00", "other"};
        Track first = copyOf("1", "a", "song_1.mp3", 5000);
        first.cues = {other};
        Track second = copyOf("2", "b", "song_2.mp3", 5000);
        second.cues = {drop};
        Track lost = gone;
        lost.cues = {drop};
        auto issue = only({first, second}, {lost});
        assert(issue.kind == LibraryConsistencyIssue::Kind::ChooseCopy);
        LibraryConsistencyChecker::chooseCopy(issue, 1);
        assert(issue.kind == LibraryConsistencyIssue::Kind::Repairable && issue.survivor->sourceId == "2");
        assert(issue.survivorCues.empty());
        LibraryConsistencyChecker::chooseCopy(issue, 0);
        assert(issue.kind == LibraryConsistencyIssue::Kind::Conflict && issue.survivor->sourceId == "1");
        std::cout << "case 13 (the chosen copy decides between repair and conflict) OK\n";
    }
    // 14: a copy whose file is in doubt (#477). The missing row is held with
    // the reason, whatever the cues say, never Missing. A copy that is surely
    // there and has the missing file's name is taken all the same.
    {
        const std::vector<UnsureTrack> unsure{{copyOf("1", "a", "song_1.mp3", 5000), "in doubt"}};
        const auto check = [&](const std::vector<Track> &healthy, const Track &lost) {
            const auto issues = LibraryConsistencyChecker::check(healthy, {lost}, {}, unsure);
            assert(issues.size() == 1);
            return issues.front();
        };
        auto issue = check({}, gone);
        assert(issue.kind == LibraryConsistencyIssue::Kind::Held && issue.heldBack == "in doubt");
        assert(issue.brokenGroup.size() == 1 && issue.brokenGroup.front().sourceId == gone.sourceId);
        Track withCues = gone;
        withCues.cues = {CuePoint{CuePoint::Kind::Hot, 1, 5000.0, "#ff0000", "drop"}};
        assert(check({}, withCues).kind == LibraryConsistencyIssue::Kind::Held);
        issue = check({copyOf("2", "b", gone.filename, 5000)}, gone);
        assert(issue.kind == LibraryConsistencyIssue::Kind::Repairable && issue.survivor->sourceId == "2");
        // Two that could be it: the person's choice, and the one in doubt is held.
        issue = check({copyOf("2", "b", "song_2.mp3", 5000)}, gone);
        assert(issue.kind == LibraryConsistencyIssue::Kind::ChooseCopy && issue.copies.size() == 2);
        const std::size_t inDoubt = issue.copies[0].front().sourceId == "1" ? 0 : 1;
        LibraryConsistencyChecker::chooseCopy(issue, inDoubt);
        assert(issue.kind == LibraryConsistencyIssue::Kind::Held && issue.heldBack == "in doubt");
        LibraryConsistencyChecker::chooseCopy(issue, 1 - inDoubt);
        assert(issue.kind == LibraryConsistencyIssue::Kind::Repairable && issue.heldBack.empty());
        std::cout << "case 14 (a missing row beside a copy in doubt is held) OK\n";
    }

    std::cout << "All library_consistency_test cases passed.\n";
    return 0;
}
