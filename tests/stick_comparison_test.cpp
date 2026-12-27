// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Update Backup Stick (#348): who changed what between the main stick A and
// its backup B. The rule for each kind of item, with a note and without one;
// what the next note holds; and what is never said: that A removed something,
// where nobody can know.

#include "domain/stick_comparison.hpp"

#include <functional>
#include <iostream>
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
            + VerdictNames[static_cast<std::size_t>(one.verdict)] + (one.bothChanged ? " both" : "") + (one.declinedBefore ? " declined" : "");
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
        expect(sticks.compare(), "", "without a note, a decoder's shift is none either");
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
        check(said(result).find("track") == std::string::npos, "a row of A with no path: B's track may be it, not deleted");
        check(leftOut(result, Reason::TrackNotTold), "and that is told");
        Sticks other;
        other.libB().someRowsUnplaced = true;
        dropFrom(other, false);
        check(said(other.compare()).find("track") == std::string::npos, "a row of B with no path: not new either");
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

    // Keys tell the items apart.
    std::set<std::string> keys;
    for (const StickDifference &one : before.differences) {
        check(keys.insert(one.key).second, "a key of its own for each");
    }
}

}  // namespace

int main()
{
    values();
    cues();
    tracks();
    libraries();
    playlists();
    nextNote();
    if (failures != 0) {
        std::cerr << failures << " checks failed\n";
        return 1;
    }
    std::cout << "stick_comparison_test passed\n";
    return 0;
}
