// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Update Backup Stick (#348): who changed what between the main stick A and
// its backup B. The rule for each kind of item, with a note and without one;
// what the next note holds; and what is never said: that A removed something,
// where nobody can know.

#include "domain/stick_comparison.hpp"

#include <algorithm>
#include <functional>
#include <iostream>
#include <limits>
#include <string>
#include <vector>

using namespace seabass::domain;
using Kind = StickDifference::Kind;
using Verdict = StickDifference::Verdict;
using Reason = NotCompared::Reason;

namespace
{

int failures = 0;

void check(bool ok, const std::string &what)
{
    if (!ok) {
        std::cerr << "FAILED: " << what << "\n";
        ++failures;
    }
}

const std::vector<std::string> KindNames{"track", "rating", "comment", "genre", "hot cue", "memory cue",
                                         "grid", "waveforms", "playlist", "member", "order", "renamed"};
const std::vector<std::string> VerdictNames{"take", "removed", "own", "ask"};

// "comment take, order ask both, ..." in the order they come.
std::string said(const StickComparison &result)
{
    std::string text;
    for (const StickDifference &one : result.differences) {
        text += (text.empty() ? "" : ", ") + KindNames[static_cast<std::size_t>(one.kind)] + " "
            + VerdictNames[static_cast<std::size_t>(one.verdict)] + (one.bothChanged ? " both" : "") + (one.declinedBefore ? " declined" : "")
            + (one.partlyReadOnA ? " partly" : "");
    }
    return text;
}

void expect(const StickComparison &result, const std::string &expected, const std::string &what)
{
    check(said(result) == expected, what + ": expected [" + expected + "], got [" + said(result) + "]");
}

bool leftOut(const StickComparison &result, Reason reason)
{
    for (const NotCompared &one : result.notCompared) {
        if (one.reason == reason) {
            return true;
        }
    }
    return false;
}

CuePoint hot(int pad, double ms, const std::string &name = {})
{
    CuePoint cue;
    cue.kind = CuePoint::Kind::Hot;
    cue.hotCueNumber = pad;
    cue.positionMs = ms;
    cue.comment = name;
    return cue;
}

CuePoint memory(double ms, const std::string &name = {})
{
    CuePoint cue = hot(0, ms, name);
    cue.kind = CuePoint::Kind::Memory;
    return cue;
}

CuePoint loop(CuePoint cue, double endMs)
{
    cue.isLoop = true;
    cue.loopEndMs = endMs;
    return cue;
}

// Two sticks with the same three tracks, one playlist and one folder, in
// one library. Tracks pair by name; A's places are "a/x", B's "b/x".
struct Sticks
{
    ComparedStick a;
    ComparedStick b;
    std::string format;

    explicit Sticks(const std::string &library = "rekordbox")
        : format(library)
    {
        for (ComparedStick *stick : {&a, &b}) {
            const std::string root = stick == &a ? "a/" : "b/";
            ComparedLibrary &one = (*stick)[library];
            for (const char *name : {"one", "two", "three"}) {
                ComparedRow row;
                row.place = root + name;
                row.rating = 3;
                row.comment = "said";
                row.genre = "House";
                row.cues = {hot(1, 1000, "In"), memory(5000), memory(9000)};
                row.grid = "grid";
                row.waveforms = "waves";
                one.rows.push_back(row);
            }
            one.playlists = {{{"Sets"}, true, {}, false}, {{"Sets", "Friday"}, false, {root + "one", root + "two", root + "three"}, false}};
        }
    }

    ComparedLibrary &libA() { return a.at(format); }
    ComparedLibrary &libB() { return b.at(format); }
    ComparedRow &rowA() { return libA().rows[0]; }
    ComparedRow &rowB() { return libB().rows[0]; }
    std::vector<std::string> &listA() { return libA().playlists[1].members; }
    std::vector<std::string> &listB() { return libB().playlists[1].members; }

    TrackPairing pairing;  // added to what the names say
    std::set<std::string> apart;  // names that are not the same track

    TrackPairing paired() const
    {
        TrackPairing result = pairing;
        std::set<std::string> done;
        for (const auto &[f, library] : a) {
            for (const ComparedRow &row : library.rows) {
                const std::string name = row.place.substr(2);
                const std::string other = "b/" + name;
                bool there = false;
                for (const auto &[g, onB] : b) {
                    for (const ComparedRow &candidate : onB.rows) {
                        there = there || candidate.place == other;
                    }
                }
                if (there && !apart.contains(name) && !pairing.leftOutOnA.contains(row.place) && done.insert(name).second) {
                    result.same.push_back({row.place, other});
                }
            }
        }
        return result;
    }

    StickComparison compare(const SticksInCommon *note = nullptr, const std::set<std::string> &declined = {}) const
    {
        const TrackPairing pairs = paired();
        return compareSticks(a, b, pairs, note, declined);
    }
};

// After an update: both alike, and the note that says so.
SticksInCommon level(const Sticks &sticks)
{
    const StickComparison result = sticks.compare();
    expect(result, "", "two sticks alike have no difference");
    check(result.notCompared.empty(), "and nothing is left out");
    return result.inCommon;
}

// The same comparison against the note it made itself says the same.
void sameAgain(const Sticks &sticks, const StickComparison &result, const std::string &what)
{
    expect(sticks.compare(&result.inCommon), said(result), what + ", and again the next time");
}

using Edit = std::function<void(ComparedRow &)>;

// One kind of value of a track: `edit` and `other` change it to two
// different things, `clear` takes it away.
void valueRules(const std::string &format, const std::string &kind, const Edit &edit, const Edit &other, const Edit &clear)
{
    const std::string what = format + " " + kind;
    const SticksInCommon note = level(Sticks(format));
    const auto run = [&](const std::string &name, const Edit &onA, const Edit &onB, const std::string &withNote, const std::string &without) {
        Sticks sticks(format);
        if (onA) {
            onA(sticks.rowA());
        }
        if (onB) {
            onB(sticks.rowB());
        }
        const auto line = [&](const std::string &verdict) { return verdict.empty() ? "" : kind + " " + verdict; };
        const StickComparison known = sticks.compare(&note);
        expect(known, line(withNote), what + ", " + name);
        sameAgain(sticks, known, what + ", " + name);
        const StickComparison unknown = sticks.compare();
        expect(unknown, line(without), what + ", " + name + ", without a note");
        sameAgain(sticks, unknown, what + ", " + name + ", without a note");
        for (const StickDifference &one : known.differences) {
            check(one.placeOnA == "a/one" && one.placeOnB == "b/one" && one.format == format, what + " names the track");
            check(one.ticked() == (withNote == "take"), what + ", " + name + ": only A's change is ticked");
        }
    };
    run("A changed it", edit, {}, "take", "ask");
    run("B changed it", {}, edit, "own", "ask");
    run("both, differently", edit, other, "ask both", "ask");
    run("both, alike", edit, edit, "", "");
    run("A took it away", clear, {}, "removed", "own");
    run("B took it away", {}, clear, "own", "take");
    run("A took it away, B changed it", clear, edit, "ask both", "own");
    run("A changed it, B took it away", edit, clear, "ask both", "take");
    run("both took it away", clear, clear, "", "");
}

void values()
{
    for (const std::string format : {"rekordbox", "onelibrary", "engine"}) {
        valueRules(format, "rating", [](ComparedRow &row) { row.rating = 5; }, [](ComparedRow &row) { row.rating = 1; },
                   [](ComparedRow &row) { row.rating.reset(); });
        valueRules(format, "comment", [](ComparedRow &row) { row.comment = "x"; }, [](ComparedRow &row) { row.comment = "y"; },
                   [](ComparedRow &row) { row.comment.clear(); });
        valueRules(format, "genre", [](ComparedRow &row) { row.genre = "x"; }, [](ComparedRow &row) { row.genre = "y"; },
                   [](ComparedRow &row) { row.genre.clear(); });
        valueRules(format, "grid", [](ComparedRow &row) { row.grid = "x"; }, [](ComparedRow &row) { row.grid = "y"; },
                   [](ComparedRow &row) { row.grid = ""; });
        valueRules(format, "waveforms", [](ComparedRow &row) { row.waveforms = "x"; }, [](ComparedRow &row) { row.waveforms = "y"; },
                   [](ComparedRow &row) { row.waveforms = ""; });
        valueRules(format, "hot cue", [](ComparedRow &row) { row.cues[0].positionMs = 1500; }, [](ComparedRow &row) { row.cues[0].comment = "Drop"; },
                   [](ComparedRow &row) { row.cues.erase(row.cues.begin()); });
        // Renamed or nudged: still the cue at that place.
        valueRules(format, "memory cue", [](ComparedRow &row) { row.cues[1].comment = "x"; }, [](ComparedRow &row) { row.cues[1].comment = "y"; },
                   [](ComparedRow &row) { row.cues.erase(row.cues.begin() + 1); });
    }
    // Not looked at, or not readable: nothing is said, and what the note has stays.
    Sticks sticks;
    const SticksInCommon note = level(sticks);
    sticks.rowA().grid.reset();
    sticks.rowB().waveforms.reset();
    const StickComparison result = sticks.compare(&note);
    expect(result, "", "a grid that was not looked at");
    const SticksInCommon::Row &kept = result.inCommon.tracks.at("b/one").rows.at("rekordbox");
    check(kept.grid == "grid" && kept.waveforms == "waves", "the note keeps what it had of it");
}

void cues()
{
    const SticksInCommon note = level(Sticks());
    {
        // The test that matters most: a cue set on B at a gig.
        Sticks sticks;
        sticks.rowB().cues.push_back(hot(2, 60000, "Gig"));
        sticks.rowB().cues.push_back(memory(61000));
        expect(sticks.compare(&note), "hot cue own, memory cue own", "cues B got since");
        expect(sticks.compare(), "hot cue own, memory cue own", "cues only B has, without a note");
        sticks.rowA().cues.push_back(hot(3, 90000));
        const StickComparison result = sticks.compare(&note);
        expect(result, "hot cue own, hot cue take, memory cue own", "and one A got");
        check(!result.differences[1].cueOnB && result.differences[1].cueOnA && result.differences[1].cueOnA->hotCueNumber == 3,
              "the cue is with it");
    }
    {
        Sticks sticks;
        sticks.rowA().cues[1].positionMs += 1.5;
        sticks.rowA().cues[0].positionMs -= 1.5;
        sticks.rowA().cues[0].color = "#ff0000";
        expect(sticks.compare(&note), "", "a rounding, and a colour, are no change");
        sticks.rowA().cues[1].positionMs = 5052;
        const StickComparison apart = sticks.compare();
        expect(apart, "", "without a note, a decoder's shift is no difference");
        check(leftOut(apart, Reason::CuesApart), "but it is told: the DJ may have moved it");
        check(leftOut(sticks.compare(&apart.inCommon), Reason::CuesApart), "the next time too");
        check(!leftOut(sticks.compare(&note), Reason::CuesApart), "with a note there is nothing to wonder");
        expect(sticks.compare(&note), "memory cue take", "with one it is known that A moved it");
        const auto next = sticks.compare().inCommon;
        check(next.tracks.at("b/one").rows.at("rekordbox").cues.size() == 2, "but the shifted cue is not noted as alike");
        sticks.rowA().cues[1].comment = "Here";
        expect(sticks.compare(), "memory cue ask", "another name is a difference");
        // B's 5000 was noted; A's has moved away from both.
        sticks.rowA().cues[1] = memory(7000);
        expect(sticks.compare(&note), "memory cue take, memory cue removed", "a memory cue moved far is one more and one less");
    }
    {
        Sticks sticks;
        sticks.rowA().cues[0].comment = std::string("In\0\0", 4);
        expect(sticks.compare(&note), "", "NULs after a name are no change");
    }
    {
        // Two memory cues close together pair with their own.
        Sticks sticks;
        sticks.rowA().cues = {memory(1000, "a"), memory(1040, "b")};
        sticks.rowB().cues = {memory(1040, "b"), memory(1000, "a")};
        expect(sticks.compare(), "", "two cues near each other, in another order");
        sticks.rowA().cues = {memory(1000, "a"), memory(1000, "b")};
        sticks.rowB().cues = {memory(1000, "b"), memory(1000, "a")};
        expect(sticks.compare(), "", "two at one place pair by name");
    }
    {
        Sticks sticks;
        sticks.rowA().cues[0] = loop(sticks.rowA().cues[0], 2000);
        expect(sticks.compare(&note), "hot cue take", "a cue made a loop, in rekordbox the same pad");
        Sticks engine("engine");
        engine.rowA().cues.push_back(loop(hot(1, 1000), 2000));
        engine.rowB().cues.push_back(loop(hot(1, 1000), 2000));
        const StickComparison both = engine.compare();
        expect(both, "", "Engine has a cue and a loop of one number");
        engine.rowA().cues.back().loopEndMs = 3000;
        expect(engine.compare(&both.inCommon), "hot cue take", "and the loop is compared for itself");
        sticks.rowA().cues.push_back(hot(1, 7000));
        const StickComparison twice = sticks.compare(&note);
        expect(twice, "", "two on one pad in rekordbox: nothing is said");
        check(leftOut(twice, Reason::TwoCuesOnAPad), "and it is told");
    }
    // Cues nobody can vouch for are no cues taken away.
    for (const bool onA : {true, false}) {
        for (const bool guessed : {true, false}) {
            Sticks sticks;
            ComparedRow &row = onA ? sticks.rowA() : sticks.rowB();
            if (guessed) {
                row.cues[0].guessedRateOf = "x.mp3";
                row.cues[0].positionMs = 1100;
            } else {
                row.cues.clear();
                row.cuesUnread = true;
            }
            for (const SticksInCommon *with : {&note, static_cast<const SticksInCommon *>(nullptr)}) {
                const StickComparison result = sticks.compare(with);
                expect(result, "", "cues not known");
                check(leftOut(result, Reason::CuesUnread), "cues not known are told");
            }
            check(sticks.compare(&note).inCommon.tracks.at("b/one").rows.at("rekordbox").cues.size() == 3, "the note keeps the cues it had");
        }
    }
}

void tracks()
{
    const SticksInCommon note = level(Sticks());
    const auto dropFrom = [](Sticks &sticks, bool a) {
        ComparedLibrary &library = a ? sticks.libA() : sticks.libB();
        library.rows.erase(library.rows.begin());
        library.playlists[1].members.erase(library.playlists[1].members.begin());
    };
    {
        Sticks sticks;
        dropFrom(sticks, true);
        const StickComparison result = sticks.compare(&note);
        expect(result, "track removed, member removed", "A deleted a track");
        check(!result.differences[0].ticked(), "a removal is not ticked");
        sameAgain(sticks, result, "A deleted a track");
        expect(sticks.compare(), "track own, member own", "without a note it is B's");
        sticks.rowB().comment = "played it";
        expect(sticks.compare(&note), "track ask, member removed", "B worked on a track A deleted");
        sticks.rowB().comment = "said";
        sticks.rowB().cues.push_back(hot(4, 4));
        expect(sticks.compare(&note), "track ask, member removed", "a new cue is work too");
        sticks.rowB().cues.pop_back();
        sticks.libB().playlists.push_back({{"Gig"}, false, {"b/one"}, false});
        expect(sticks.compare(&note), "track ask, member removed, playlist own", "and so is a new playlist with it");
    }
    {
        Sticks sticks;
        dropFrom(sticks, false);
        const StickComparison result = sticks.compare(&note);
        expect(result, "track own, member own", "B deleted a track");
        sameAgain(sticks, result, "B deleted a track");
        const StickComparison unknown = sticks.compare();
        expect(unknown, "track take, member take", "without a note A has one more");
        check(unknown.differences[0].ticked(), "which is ticked");
        sameAgain(sticks, unknown, "A has one more");
    }
    {
        Sticks sticks;
        dropFrom(sticks, true);
        dropFrom(sticks, false);
        const StickComparison result = sticks.compare(&note);
        expect(result, "", "deleted on both");
        check(!result.inCommon.tracks.contains("b/one"), "and gone from the note");
        expect(Sticks().compare(&result.inCommon), "", "back on both: nothing");
        Sticks back;
        dropFrom(back, false);
        expect(back.compare(&result.inCommon), "track take, member take", "back on A only: new, not B's deletion");
    }
    {
        // Unsure which is which: neither gone nor new.
        Sticks sticks;
        sticks.pairing.leftOutOnA = {"a/one"};
        sticks.pairing.leftOutOnB = {"b/one"};
        for (const SticksInCommon *with : {&note, static_cast<const SticksInCommon *>(nullptr)}) {
            expect(sticks.compare(with), "", "a track that can't be told apart");
        }
        const StickComparison result = sticks.compare(&note);
        check(result.inCommon.tracks.contains("b/one"), "the note keeps it");
        expect(Sticks().compare(&result.inCommon), "", "and the next time it is told, all is well");
    }
    {
        // Another version of the file at the same place.
        Sticks sticks;
        sticks.apart = {"one"};
        const StickComparison result = sticks.compare(&note);
        expect(result, "track ask, track ask, member ask, member ask", "another version under the old name");
    }
    {
        Sticks sticks;
        sticks.libA().someRowsUnplaced = true;
        dropFrom(sticks, true);
        const StickComparison result = sticks.compare(&note);
        expect(result, "", "a row of A with no path: B's track may be it, neither it nor its place in a playlist is gone");
        check(result.inCommon.playlists.at("rekordbox").at({"Sets", "Friday"}).members.size() == 3, "the note keeps its place");
        check(leftOut(result, Reason::TrackNotTold), "and that is told");
        Sticks other;
        other.libB().someRowsUnplaced = true;
        dropFrom(other, false);
        expect(other.compare(), "", "a row of B with no path: not new either, nor in the playlist");
        expect(other.compare(&note), "", "nor with a note");
    }
    {
        Sticks sticks;
        sticks.libB().rows.push_back(sticks.rowB());
        sticks.libB().rows.back().comment = "the second";
        const StickComparison result = sticks.compare(&note);
        expect(result, "", "two entries for one file");
        check(leftOut(result, Reason::TwoRows), "are told");
        sameAgain(sticks, result, "two entries for one file");
    }
    {
        // Moved on B: the same track, and the note follows it.
        Sticks sticks;
        sticks.rowB().place = "b/moved";
        sticks.listB()[0] = "b/moved";
        sticks.pairing.same = {{"a/one", "b/moved"}};
        sticks.rowA().comment = "new";
        const StickComparison result = sticks.compare(&note);
        expect(result, "comment take", "a file moved on B keeps its entry");
        check(result.inCommon.tracks.contains("b/moved") && !result.inCommon.tracks.contains("b/one"), "under its new place");
    }
}

void libraries()
{
    const SticksInCommon note = level(Sticks());
    for (const bool onA : {true, false}) {
        Sticks sticks;
        ComparedLibrary &library = onA ? sticks.libA() : sticks.libB();
        library = {};
        library.unreadable = true;
        const StickComparison result = sticks.compare(&note);
        expect(result, "", "a library that can't be read");
        check(leftOut(result, Reason::LibraryUnreadable), "is named");
        check(result.inCommon.tracks.size() == 3 && result.inCommon.playlists.at("rekordbox").size() == 2, "and the note keeps all of it");
        expect(Sticks().compare(&result.inCommon), "", "so the next time nothing is wrong");

        Sticks gone;
        (onA ? gone.a : gone.b).clear();
        const StickComparison without = gone.compare(&note);
        expect(without, "", "a stick without the library");
        check(leftOut(without, onA ? Reason::LibraryOnlyOnB : Reason::LibraryOnlyOnA), "is told");
    }
    // Each library for itself.
    Sticks two;
    Sticks engine("engine");
    two.a["engine"] = engine.libA();
    two.b["engine"] = engine.libB();
    const SticksInCommon both = level(two);
    two.a["engine"].rows[0].comment = "x";
    two.b["rekordbox"].rows[1].rating = 1;
    const StickComparison result = two.compare(&both);
    expect(result, "comment take, rating own", "a change in each library");
    check(result.differences[0].format == "engine" && result.differences[1].format == "rekordbox", "said of the right one");
    two.b["engine"].rows.erase(two.b["engine"].rows.begin());
    two.b["engine"].playlists[1].members.erase(two.b["engine"].playlists[1].members.begin());
    const StickComparison missing = two.compare();
    check(missing.differences[0].kind == Kind::Track && missing.differences[0].placeOnB == "b/one",
          "a track B has in the other library only is not a new file");
}

// What could not be read is neither new nor gone.
void unread()
{
    const SticksInCommon note = level(Sticks());
    for (const bool onA : {true, false}) {
        const std::string side = onA ? " on A" : " on B";
        Sticks genre;
        ComparedRow &row = onA ? genre.rowA() : genre.rowB();
        row.genre.clear();
        row.genreUnread = true;
        for (const SticksInCommon *with : {&note, static_cast<const SticksInCommon *>(nullptr)}) {
            const StickComparison result = genre.compare(with);
            expect(result, "", "a genre not read" + side);
            check(leftOut(result, Reason::GenreUnread), "is told" + side);
            check(result.inCommon.tracks.at("b/one").rows.at("rekordbox").genre == (with ? "House" : ""), "the note keeps what it had" + side);
        }

        Sticks tree;
        ComparedLibrary &library = onA ? tree.libA() : tree.libB();
        library.playlists.clear();
        library.playlistsUnread = true;
        tree.rowA().rating = 5;
        for (const SticksInCommon *with : {&note, static_cast<const SticksInCommon *>(nullptr)}) {
            const StickComparison result = tree.compare(with);
            expect(result, with ? "rating take" : "rating ask", "playlists not read" + side + ": the tracks are compared all the same");
            check(leftOut(result, Reason::PlaylistsUnread), "and it is told" + side);
            if (with) {
                check(result.inCommon.playlists.at("rekordbox").size() == 2, "the note keeps the playlists" + side);
            }
        }

        Sticks cue;
        (onA ? cue.rowA() : cue.rowB()).cues[1].positionMs = std::numeric_limits<double>::infinity();
        const StickComparison result = cue.compare(&note);
        expect(result, "", "a cue at no place" + side);
        check(leftOut(result, Reason::CuesUnread), "counts as not read" + side);
    }

    // Gone from A, and B's cannot be vouched for: a question.
    const auto gone = [&](const std::function<void(Sticks &)> &onB, const std::string &expected, const std::string &what) {
        Sticks sticks;
        sticks.libA().rows.erase(sticks.libA().rows.begin());
        sticks.listA().erase(sticks.listA().begin());
        onB(sticks);
        expect(sticks.compare(&note), expected, what);
    };
    const std::string plain = "track removed, member removed";
    const std::string asks = "track ask, member removed";
    gone([](Sticks &) {}, plain, "gone from A, B's as noted");
    gone([](Sticks &s) { s.rowB().grid.reset(); }, asks, "B's grid not looked at");
    gone([](Sticks &s) { s.rowB().waveforms.reset(); }, asks, "B's waveforms not looked at");
    gone([](Sticks &s) { s.rowB().genre.clear(); s.rowB().genreUnread = true; }, asks, "B's genre not read");
    gone([](Sticks &s) { s.libB().playlists.push_back({{"Gig"}, false, {}, true}); }, asks + ", playlist own", "it may be in a playlist of B's not read in full");
    gone([](Sticks &s) { s.libB().playlists[1].membersUnread = true; }, "track removed", "the playlist the note has it in says nothing new");
    gone([](Sticks &s) { s.libB().playlistsUnread = true; s.libB().playlists.clear(); }, "track ask", "nor may B's playlists be known at all");
}

// Whether the entry in the note is of the file that is there now.
void otherFiles()
{
    const auto sized = [](Sticks &sticks, std::uint64_t onA, std::uint64_t onB) {
        sticks.pairing.sizesOnA = {{"a/one", onA}, {"a/two", 20}};
        sticks.pairing.sizesOnB = {{"b/one", onB}, {"b/two", 20}};
    };
    Sticks first;
    sized(first, 10, 10);
    const SticksInCommon note = level(first);
    check(note.tracks.at("b/one").sizeOnA == 10 && note.tracks.at("b/one").sizeOnB == 10 && note.tracks.at("b/three").sizeOnA == 0,
          "the note has the sizes");
    const auto run = [&](std::uint64_t onA, std::uint64_t onB, const std::string &expected, const std::string &what) {
        Sticks sticks;
        sized(sticks, onA, onB);
        sticks.rowA().rating = 5;
        const StickComparison result = sticks.compare(&note);
        expect(result, expected, what);
        return result;
    };
    run(10, 10, "rating take", "the same file");
    const StickComparison replaced = run(11, 11, "rating ask", "another song at the place on both: the note does not speak of it");
    const SticksInCommon::Track &now = replaced.inCommon.tracks.at("b/one");
    check(now.sizeOnA == 11 && !now.rows.at("rekordbox").rating && now.rows.at("rekordbox").comment == "said", "and is begun anew");
    run(11, 10, "rating take", "tags written on A: still the file");
    run(0, 11, "rating take", "a size not known says nothing");
    run(11, 0, "rating take", "on either stick");

    // Replaced on the one stick that still has it.
    Sticks gone;
    sized(gone, 10, 12);
    gone.libA().rows.erase(gone.libA().rows.begin());
    gone.listA().erase(gone.listA().begin());
    expect(gone.compare(&note), "track ask, member removed", "gone from A, and another file on B");
}

// B took it out, and A has worked on it since.
void deletedOnB()
{
    const SticksInCommon note = level(Sticks());
    const auto run = [&](const std::function<void(Sticks &)> &onA, const std::string &expected, const std::string &what) {
        Sticks sticks;
        sticks.libB().rows.erase(sticks.libB().rows.begin());
        sticks.listB().erase(sticks.listB().begin());
        onA(sticks);
        const StickComparison result = sticks.compare(&note);
        expect(result, expected, what);
        sameAgain(sticks, result, what);
    };
    run([](Sticks &) {}, "track own, member own", "A's as noted");
    run([](Sticks &s) { s.rowA().cues.push_back(hot(4, 4)); }, "track ask, member own", "A set a cue since");
    run([](Sticks &s) { s.rowA().rating = 5; }, "track ask, member own", "A rated it since");
    run([](Sticks &s) { s.libA().playlists.push_back({{"New"}, false, {"a/one", "a/two"}, false}); }, "track ask, playlist take, member own",
        "A put it into a new playlist");
    // A playlist both have: its place there does not come unasked.
    Sticks both;
    both.libA().playlists.push_back({{"Later"}, false, {"a/two"}, false});
    both.libB().playlists.push_back({{"Later"}, false, {"b/two"}, false});
    const SticksInCommon later = level(both);
    both.libB().rows.erase(both.libB().rows.begin());
    both.listB().erase(both.listB().begin());
    both.libA().playlists[2].members.push_back("a/one");
    const StickComparison again = both.compare(&later);
    expect(again, "track ask, member ask, member own", "nor into one both have");
    for (const StickDifference &one : again.differences) {
        check(!one.ticked(), "none of it is ticked");
    }

    const auto list = [&](const std::function<void(Sticks &)> &onA, const std::string &expected, const std::string &what) {
        Sticks sticks;
        sticks.libB().playlists.pop_back();
        onA(sticks);
        const StickComparison result = sticks.compare(&note);
        expect(result, expected, what);
        sameAgain(sticks, result, what);
    };
    list([](Sticks &) {}, "playlist own", "a playlist deleted on B");
    list([](Sticks &s) { s.listA().pop_back(); }, "playlist ask", "A took a track out of it since");
    list([](Sticks &s) { std::swap(s.listA()[0], s.listA()[1]); }, "playlist ask", "A reordered it since");
    list([](Sticks &s) { s.libA().playlists[1].membersUnread = true; }, "playlist ask partly", "A's not read in full");
}

// Gone from A, with others below it on B.
void folders()
{
    const SticksInCommon note = level(Sticks());
    const auto run = [&](const std::function<void(Sticks &)> &onB, const std::string &expected, const std::string &what) {
        Sticks sticks;
        sticks.libA().playlists.clear();
        onB(sticks);
        const StickComparison result = sticks.compare(&note);
        expect(result, expected, what);
        sameAgain(sticks, result, what);
    };
    run([](Sticks &) {}, "playlist removed, playlist removed", "a folder with all in it");
    run([](Sticks &s) { s.libB().playlists.push_back({{"Sets", "Gig"}, false, {"b/two"}, false}); },
        "playlist ask, playlist removed, playlist own", "B has a playlist of its own in it");
    run([](Sticks &s) { s.libB().playlists.push_back({{"Sets", "2026", "Gig"}, false, {"b/two"}, false}); },
        "playlist ask, playlist own, playlist removed", "or deeper down");
    run([](Sticks &s) { s.listB().pop_back(); }, "playlist ask, playlist ask", "B changed the one in it");
    run([](Sticks &s) { s.libB().playlists.push_back({{"Sets2"}, false, {"b/two"}, false}); },
        "playlist removed, playlist removed, playlist own", "one beside it does not matter");
    // Engine: a playlist below a playlist.
    Sticks engine("engine");
    engine.libA().playlists[0] = engine.libB().playlists[0] = {{"Sets"}, false, {}, false};
    const SticksInCommon known = level(engine);
    engine.libA().playlists.clear();
    expect(engine.compare(&known), "playlist removed, playlist removed", "Engine's, both as noted");
    engine.listB().pop_back();
    expect(engine.compare(&known), "playlist ask, playlist ask", "a playlist with another below it");
}

// A copy of a track is unsure of the one the track itself is.
void sureAndUnsure()
{
    Sticks sticks;
    ComparedRow copy = sticks.rowA();
    copy.place = "a/copy";
    sticks.libA().rows.push_back(copy);
    const SticksInCommon note = level(Sticks());
    sticks.pairing.leftOutOnA = {"a/copy"};
    sticks.pairing.leftOutOnB = {"b/one"};
    for (const SticksInCommon *with : {&note, static_cast<const SticksInCommon *>(nullptr)}) {
        expect(sticks.compare(with), "", "in the playlist on both, though another is unsure of it");
    }
    sticks.rowA().comment = "new";
    expect(sticks.compare(&note), "comment take", "and it is compared");
}

// A pair one side of which is in doubt is not compared, and its track is not
// taken for one that only one stick has. The note keeps what it had.
void doubtBeatsAPair()
{
    const SticksInCommon note = level(Sticks());
    for (const bool onA : {true, false}) {
        Sticks sticks;
        (onA ? sticks.pairing.inDoubtOnA : sticks.pairing.inDoubtOnB) = {onA ? "a/one" : "b/one"};
        sticks.rowA().comment = "new";
        sticks.rowA().cues.clear();
        std::swap(sticks.listA()[1], sticks.listA()[2]);
        for (const SticksInCommon *with : {&note, static_cast<const SticksInCommon *>(nullptr)}) {
            const StickComparison result = sticks.compare(with);
            expect(result, with ? "order take" : "order ask", std::string("in doubt on ") + (onA ? "A" : "B"));
            check(result.notCompared.size() == 1 && result.notCompared[0].reason == Reason::FileInDoubt
                      && result.notCompared[0].placeOnA == "a/one" && result.notCompared[0].placeOnB == "b/one",
                  "and it is told once, with both places");
            const auto kept = result.inCommon.tracks.find("b/one");
            check(with ? kept != result.inCommon.tracks.end() && kept->second.rows.at("rekordbox").comment == "said"
                       : kept == result.inCommon.tracks.end(),
                  "the note has what it had of it");
        }
        // The file moved on B, says the pair, and is another size on both: the
        // note does not follow either.
        sticks = Sticks();
        sticks.rowB().place = "b/moved";
        std::replace(sticks.listB().begin(), sticks.listB().end(), std::string("b/one"), std::string("b/moved"));
        sticks.pairing.same = {{"a/one", "b/moved"}};
        (onA ? sticks.pairing.inDoubtOnA : sticks.pairing.inDoubtOnB) = {onA ? "a/one" : "b/moved"};
        const StickComparison moved = sticks.compare(&note);
        expect(moved, "", "a doubtful pair says nothing of a move");
        check(moved.inCommon.tracks.contains("b/one") && !moved.inCommon.tracks.contains("b/moved"), "and the note keeps the place");
        SticksInCommon sized = note;
        sized.tracks.at("b/one").sizeOnA = sized.tracks.at("b/one").sizeOnB = 5;
        sticks = Sticks();
        sticks.pairing.sizesOnA = {{"a/one", 6}};
        sticks.pairing.sizesOnB = {{"b/one", 6}};
        (onA ? sticks.pairing.inDoubtOnA : sticks.pairing.inDoubtOnB) = {onA ? "a/one" : "b/one"};
        check(sticks.compare(&sized).inCommon.tracks.contains("b/one"), "nor of another file");
        // On one stick only.
        sticks = Sticks();
        ComparedLibrary &other = onA ? sticks.libB() : sticks.libA();
        other.rows.erase(other.rows.begin());
        other.playlists[1].members.erase(other.playlists[1].members.begin());
        (onA ? sticks.pairing.inDoubtOnA : sticks.pairing.inDoubtOnB) = {onA ? "a/one" : "b/one"};
        const StickComparison alone = sticks.compare(&note);
        expect(alone, "", "one in doubt on one stick only is neither new nor gone");
        check(alone.notCompared.size() == 1 && alone.notCompared[0].reason == Reason::FileInDoubt
                  && alone.notCompared[0].placeOnA == (onA ? "a/one" : "") && alone.notCompared[0].placeOnB == (onA ? "" : "b/one"),
              "and it is told");
    }
}

// Something new on A of which a part could not be read: taken, with the
// flag, and what could not be read is told.
void newAndPartlyRead()
{
    const auto run = [](const Edit &edit, std::optional<Reason> reason, const std::string &what) {
        Sticks sticks;
        sticks.libB().rows.erase(sticks.libB().rows.begin());
        sticks.libB().playlists[1].members.erase(sticks.libB().playlists[1].members.begin());
        edit(sticks.rowA());
        const StickComparison result = sticks.compare();
        expect(result, reason ? "track take partly, member take" : "track take, member take", what);
        check(result.notCompared.size() == (reason ? 1u : 0u), what + ": told once");
        if (reason && result.notCompared.size() == 1) {
            const NotCompared &told = result.notCompared.front();
            check(told.reason == *reason && told.placeOnA == "a/one" && told.placeOnB.empty(), what + ": what, and of which track");
        }
    };
    run([](ComparedRow &) {}, std::nullopt, "all of it read");
    run([](ComparedRow &row) { row.cuesUnread = true; }, Reason::CuesUnread, "its cues not read");
    run([](ComparedRow &row) { row.genreUnread = true; }, Reason::GenreUnread, "its genre not read");
    run([](ComparedRow &row) { row.gridUnread = true; }, Reason::GridUnread, "its grid not read");
    run([](ComparedRow &row) { row.waveformsUnread = true; }, Reason::WaveformsUnread, "its waveforms not read");
    for (const bool grid : {true, false}) {
        Sticks sticks;
        sticks.libB().rows.erase(sticks.libB().rows.begin());
        sticks.libB().playlists[1].members.erase(sticks.libB().playlists[1].members.begin());
        (grid ? sticks.rowA().grid : sticks.rowA().waveforms).reset();
        const StickComparison result = sticks.compare();
        expect(result, "track take partly, member take", "its analysis not looked at");
        check(result.notCompared.empty(), "which is not told");
    }

    Sticks sticks;
    sticks.libB().playlists.pop_back();
    sticks.libA().playlists[1].membersUnread = true;
    StickComparison result = sticks.compare();
    expect(result, "playlist take partly", "a playlist not read in full");
    check(leftOut(result, Reason::MembersUnread), "and it is told");
    sticks.libA().playlists[1].membersUnread = false;
    sticks.pairing.inDoubtOnA = {"a/two"};
    expect(sticks.compare(), "playlist take partly", "a playlist with a track in doubt");
}

// A grid or waveforms not readable on either stick: told, not compared, and
// the note keeps its own. Not looked at says nothing.
void analysisNotRead()
{
    const SticksInCommon note = level(Sticks());
    for (const bool onA : {true, false}) {
        for (const bool grid : {true, false}) {
            const std::string what = std::string(grid ? "a grid" : "waveforms") + " not read on " + (onA ? "A" : "B");
            Sticks sticks;
            sticks.rowA().grid = sticks.rowA().waveforms = "new";
            ComparedRow &row = onA ? sticks.rowA() : sticks.rowB();
            (grid ? row.gridUnread : row.waveformsUnread) = true;
            const StickComparison result = sticks.compare(&note);
            expect(result, grid ? "waveforms take" : "grid take", what);
            check(result.notCompared.size() == 1 && leftOut(result, grid ? Reason::GridUnread : Reason::WaveformsUnread), what + ": told");
            const auto &kept = result.inCommon.tracks.at("b/one").rows.at("rekordbox");
            check(kept.grid == "grid" && kept.waveforms == "waves", what + ": the note keeps its own");
            (grid ? row.gridUnread : row.waveformsUnread) = false;
            (grid ? row.grid : row.waveforms).reset();
            check(sticks.compare(&note).notCompared.empty(), what + ": not looked at is not told");
            // Gone from A, and B's may have been changed since.
            if (!onA) {
                Sticks gone;
                gone.libA().rows.erase(gone.libA().rows.begin());
                gone.listA().erase(gone.listA().begin());
                (grid ? gone.rowB().gridUnread : gone.rowB().waveformsUnread) = true;
                expect(gone.compare(&note), "track ask, member removed", what + ", the track gone from A");
            }
        }
    }
}

void playlists()
{
    const SticksInCommon note = level(Sticks());
    const std::vector<std::string> friday{"Sets", "Friday"};
    const auto erasePlaylist = [](ComparedLibrary &library) { library.playlists.pop_back(); };
    {
        Sticks sticks;
        erasePlaylist(sticks.libA());
        const StickComparison result = sticks.compare(&note);
        expect(result, "playlist removed", "A deleted a playlist");
        sameAgain(sticks, result, "A deleted a playlist");
        expect(sticks.compare(), "playlist own", "without a note it is B's");
        std::swap(sticks.listB()[0], sticks.listB()[1]);
        expect(sticks.compare(&note), "playlist ask", "B reordered a playlist A deleted");
    }
    {
        Sticks sticks;
        erasePlaylist(sticks.libB());
        expect(sticks.compare(&note), "playlist own", "B deleted a playlist");
        const StickComparison result = sticks.compare();
        expect(result, "playlist take", "without a note A has one more");
        check(result.differences[0].titles == friday, "and it is named");
        erasePlaylist(sticks.libA());
        check(!sticks.compare(&note).inCommon.playlists.at("rekordbox").contains(friday), "gone from both: gone from the note");
    }
    {
        Sticks sticks;
        sticks.libA().playlists[1].titles = {"Saturday"};
        const StickComparison result = sticks.compare(&note);
        expect(result, "renamed ask", "a playlist renamed on A is asked about as that");
        check(result.differences[0].titles == std::vector<std::string>{"Saturday"} && result.differences[0].titlesOnB == friday, "with both names");
        sameAgain(sticks, result, "a playlist renamed on A");
        expect(sticks.compare(), "playlist take, playlist own", "without a note nobody knows");
        sticks.libA().playlists.push_back({{"Sunday"}, false, sticks.listA(), false});
        expect(sticks.compare(&note), "playlist take, playlist take, playlist removed", "two that could be it: no rename");
    }
    {
        Sticks sticks;
        sticks.listA().erase(sticks.listA().begin() + 1);
        expect(sticks.compare(&note), "member removed", "A took a track out");
        expect(sticks.compare(), "member own", "without a note it is B's");
        sticks.listB().erase(sticks.listB().begin() + 2);
        const StickComparison result = sticks.compare(&note);
        expect(result, "member own, member removed", "and B another");
        check(result.differences[1].placeOnA == "a/two" && result.differences[1].placeOnB == "b/two", "with its place on each");
        sameAgain(sticks, result, "each took one out");
    }
    {
        Sticks sticks;
        std::swap(sticks.listA()[0], sticks.listA()[2]);
        const StickComparison result = sticks.compare(&note);
        expect(result, "order take", "A changed the order");
        sameAgain(sticks, result, "A changed the order");
        const StickComparison unknown = sticks.compare();
        expect(unknown, "order ask", "without a note that is a question");
        sameAgain(sticks, unknown, "an order nobody knows of");
        sticks.listB() = {"b/two", "b/one", "b/three"};
        expect(sticks.compare(&note), "order ask both", "both changed it");
        Sticks other;
        std::swap(other.listB()[0], other.listB()[2]);
        expect(other.compare(&note), "order own", "B changed it");
    }
    {
        // A track in it twice.
        Sticks sticks;
        sticks.listA().push_back("a/one");
        sticks.listB().push_back("b/one");
        expect(sticks.compare(&note), "", "one track twice, on both");
        sticks.listB().pop_back();
        expect(sticks.compare(&note), "order ask", "twice on one of them is a question");
    }
    {
        Sticks sticks;
        sticks.libA().playlists[1].membersUnread = true;
        sticks.listA().clear();
        const StickComparison result = sticks.compare(&note);
        expect(result, "", "a playlist not read in full has lost nothing");
        check(leftOut(result, Reason::MembersUnread), "and is told");
        expect(Sticks().compare(&result.inCommon), "", "the note keeps its tracks");
        Sticks folder;
        folder.libA().playlists[1].folder = true;
        check(leftOut(folder.compare(&note), Reason::FolderAndPlaylist), "a folder against a playlist");
        Sticks twice;
        twice.libA().playlists.push_back(twice.libA().playlists[1]);
        twice.libA().playlists.back().members.clear();
        const StickComparison two = twice.compare(&note);
        expect(two, "", "two of one name");
        check(leftOut(two, Reason::TwoPlaylists), "are told");
    }
}

// Point 2 of the plan: only what is really alike after the save goes in.
void nextNote()
{
    const SticksInCommon note = level(Sticks());
    // Edits on A in every group, all taken: B is as A, and nothing is left.
    Sticks sticks;
    sticks.rowA().comment = "x";
    sticks.rowA().rating = 5;
    sticks.rowA().genre.clear();
    sticks.rowA().cues.push_back(hot(5, 5));
    sticks.listA().pop_back();
    sticks.libA().playlists.push_back({{"New"}, false, {"a/two"}, false});
    const StickComparison before = sticks.compare(&note);
    expect(before, "rating take, comment take, genre removed, hot cue take, playlist take, member removed", "an evening's work");
    Sticks after = sticks;
    after.rowB().comment = "x";
    after.rowB().rating = 5;
    after.rowB().genre.clear();
    after.rowB().cues.push_back(hot(5, 5));
    after.listB().pop_back();
    after.libB().playlists.push_back({{"New"}, false, {"b/two"}, false});
    const StickComparison taken = after.compare(&note);
    expect(taken, "", "all taken: nothing left");
    expect(after.compare(&taken.inCommon), "", "update twice: nothing to do");
    after.rowB().comment = "gig";
    expect(after.compare(&taken.inCommon), "comment own", "and what B gets then is B's");

    // One of them left as it was, or failed: it comes again as A's.
    Sticks part = sticks;
    part.rowB().comment = "x";
    expect(part.compare(&note), "rating take, genre removed, hot cue take, playlist take, member removed", "one taken, the rest stays");
    sameAgain(part, part.compare(&note), "the rest");

    // Alike without anybody having offered it.
    Sticks alike;
    alike.rowA().comment = alike.rowB().comment = "both wrote this";
    const StickComparison found = alike.compare(&note);
    alike.rowB().comment = "said";
    expect(alike.compare(&found.inCommon), "comment own", "an item both changed alike is noted");

    // Declined: unticked, until A has something else.
    Sticks no;
    no.rowA().comment = "typo";
    const std::string key = no.compare(&note).differences[0].key;
    const StickComparison refused = no.compare(&note, {key});
    check(refused.inCommon.declined.size() == 1, "a no is noted");
    const StickComparison later = no.compare(&refused.inCommon);
    expect(later, "comment take declined", "it comes again as declined");
    check(!later.differences[0].ticked(), "and unticked");
    expect(no.compare(&later.inCommon), "comment take declined", "every time");
    no.rowA().comment = "better";
    const StickComparison changed = no.compare(&later.inCommon);
    expect(changed, "comment take", "until A changes it");
    check(changed.inCommon.declined.empty(), "then the no is forgotten");
    Sticks unread;
    unread.libA() = {};
    unread.libA().unreadable = true;
    check(unread.compare(&refused.inCommon).inCommon.declined.size() == 1, "a library not read keeps it");

    // A no outlives a time when the item could not be looked at.
    const auto keeps = [&](const Edit &edit, const std::function<void(Sticks &)> &onList, const std::function<void(Sticks &)> &blind,
                           const std::string &expected, const std::string &what) {
        Sticks sticks;
        if (edit) {
            edit(sticks.rowA());
        }
        if (onList) {
            onList(sticks);
        }
        const StickComparison first = sticks.compare(&note);
        std::set<std::string> all;
        for (const StickDifference &one : first.differences) {
            all.insert(one.key);
        }
        const SticksInCommon said = sticks.compare(&note, all).inCommon;
        Sticks hidden = sticks;
        blind(hidden);
        const StickComparison between = hidden.compare(&said);
        for (const StickDifference &one : between.differences) {
            check(!one.ticked(), what + ": nothing is ticked meanwhile");
        }
        expect(sticks.compare(&between.inCommon), expected, what);
    };
    const Edit cue = [](ComparedRow &row) { row.cues.push_back(hot(5, 5)); };
    const auto member = [](Sticks &s) {
        s.libA().playlists.push_back({{"More"}, false, {"a/one"}, false});
    };
    keeps(cue, {}, [](Sticks &s) { s.rowB().cuesUnread = true; }, "hot cue take declined", "cues not read");
    keeps(cue, {}, [](Sticks &s) { s.rowA().cues.push_back(hot(5, 9)); }, "hot cue take declined", "two on a pad");
    keeps(cue, {}, [](Sticks &s) { s.libB().rows.push_back(s.rowB()); }, "hot cue take declined", "two rows");
    keeps(cue, {}, [](Sticks &s) { s.pairing.leftOutOnA = {"a/one"}; s.pairing.leftOutOnB = {"b/one"}; }, "hot cue take declined",
          "a track left out");
    keeps([](ComparedRow &row) { row.genre = "x"; }, {}, [](Sticks &s) { s.rowB().genreUnread = true; }, "genre take declined", "a genre not read");
    keeps([](ComparedRow &row) { row.grid = "x"; }, {}, [](Sticks &s) { s.rowB().grid.reset(); }, "grid take declined", "a grid not looked at");
    keeps([](ComparedRow &row) { row.waveforms = "x"; }, {}, [](Sticks &s) { s.rowA().waveforms.reset(); }, "waveforms take declined",
          "waveforms not looked at");
    keeps({}, member, [](Sticks &s) { s.libB().playlistsUnread = true; }, "playlist take declined", "playlists not read");
    keeps({}, member, [](Sticks &s) { s.libA().playlists.push_back(s.libA().playlists.back()); }, "playlist take declined", "two playlists of a name");
    keeps({}, member, [](Sticks &s) { s.libA().playlists.back().membersUnread = true; s.libA().playlists.back().members.clear(); },
          "playlist take declined", "a playlist not read in full");
    keeps({}, [](Sticks &s) { std::swap(s.listA()[0], s.listA()[2]); }, [](Sticks &s) { s.libB().playlists[1].membersUnread = true; },
          "order take declined", "an order in one not read in full");
    keeps({}, [](Sticks &s) { std::swap(s.listA()[0], s.listA()[2]); },
          [](Sticks &s) { s.pairing.leftOutOnA = {"a/two"}; s.pairing.leftOutOnB = {"b/two"}; }, "order ask declined",
          "an order with a track left out, whose place is not known after that");
    keeps({}, [](Sticks &s) {
        s.libA().rows.push_back(s.rowA());
        s.libA().rows.back().place = "a/four";
        s.listA().push_back("a/four");
    }, [](Sticks &s) { s.libB().someRowsUnplaced = true; }, "track take declined, member take declined", "a new track, and rows with no path");
    keeps({}, [](Sticks &s) {
        s.libA().rows.push_back(s.rowA());
        s.libA().rows.back().place = "a/four";
    }, [](Sticks &s) {
        s.libA().rows.pop_back();
        s.libA().someRowsUnplaced = true;
    }, "track take declined", "a new track whose own path could not be read");
    Sticks alikeNow;
    check(alikeNow.compare(&refused.inCommon).inCommon.declined.empty(), "an item compared and alike keeps none");

    // Keys tell the items apart.
    std::set<std::string> keys;
    for (const StickDifference &one : before.differences) {
        check(keys.insert(one.key).second, "a key of its own for each");
    }
}

std::string toldOf(const StickComparison &result)
{
    static const std::vector<std::string> names{"title", "artist", "album", "key"};
    std::string text;
    for (const ToldOnly &one : result.toldOnly) {
        text += (text.empty() ? "" : ", ") + names[static_cast<std::size_t>(one.what)] + " " + one.onA + "/" + one.onB + " " + one.placeOnB;
    }
    return text;
}

// What an update cannot bring in line yet is told, and never passes for alike.
void toldOnly()
{
    Sticks sticks;
    sticks.rowA().title = "New";
    sticks.rowB().title = "Old";
    sticks.rowA().key = "Fm";
    StickComparison result = sticks.compare();
    expect(result, "", "no change an update would make");
    check(toldOf(result) == "title New/Old b/one, key Fm/ b/one", "another title and key are told: " + toldOf(result));
    check(result.notCompared.empty(), "and they were compared");
    sticks.rowB().namesUnread = true;
    result = sticks.compare();
    check(toldOf(result) == "title New/Old b/one" && leftOut(result, Reason::NamesUnread), "a key that was not read is no other key");
    sticks = Sticks();
    sticks.rowA().artist = "A";
    sticks.rowA().album = "B";
    check(toldOf(sticks.compare()) == "artist A/ b/one, album B/ b/one", "artist and album too");
    check(toldOf(Sticks().compare()).empty(), "none when alike");
}

// Two sticks alike but for rows without a place are not called alike.
void unplacedRows()
{
    for (const bool onA : {true, false}) {
        Sticks sticks;
        (onA ? sticks.libA() : sticks.libB()).someRowsUnplaced = true;
        const StickComparison result = sticks.compare();
        expect(result, "", "all else is alike");
        check(result.notCompared.size() == 1 && leftOut(result, Reason::RowsUnplaced), "rows without a place are told, once");
    }
}

// A streaming track is left out of its playlist, and the rest compared.
void streamingInAPlaylist()
{
    const SticksInCommon note = Sticks().compare().inCommon;
    for (const bool onA : {true, false}) {
        Sticks sticks;
        (onA ? sticks.libA() : sticks.libB()).playlists[1].someStreaming = true;
        StickComparison result = sticks.compare(&note);
        expect(result, "", "alike but for a streaming track");
        check(result.notCompared.size() == 1 && leftOut(result, Reason::StreamingTracks), "which is told");
        sticks.listB().pop_back();
        expect(sticks.compare(), "member take", "a track missing beside it is found");

        // Gone from one stick: whether the streaming track was in it the
        // last time is not known.
        Sticks gone;
        (onA ? gone.libA() : gone.libB()).playlists[1].someStreaming = true;
        (onA ? gone.libB() : gone.libA()).playlists.pop_back();
        result = gone.compare(&note);
        expect(result, onA ? "playlist ask partly" : "playlist ask", "a playlist gone from the other stick is asked about");
        check(leftOut(result, Reason::StreamingTracks), "and its streaming track told");
    }
    Sticks fresh;
    fresh.libA().playlists.push_back({{"New"}, false, {"a/one"}, false, true});
    expect(fresh.compare(), "playlist take partly", "a new one is taken without it, and that is said");
}

}  // namespace

int main()
{
    values();
    cues();
    tracks();
    libraries();
    unread();
    otherFiles();
    deletedOnB();
    folders();
    sureAndUnsure();
    doubtBeatsAPair();
    newAndPartlyRead();
    analysisNotRead();
    playlists();
    nextNote();
    toldOnly();
    unplacedRows();
    streamingInAPlaylist();
    if (failures != 0) {
        std::cerr << failures << " checks failed\n";
        return 1;
    }
    std::cout << "stick_comparison_test passed\n";
    return 0;
}
