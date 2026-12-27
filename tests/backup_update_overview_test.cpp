// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// What Update Backup Stick (#348) shows of a comparison, on built ones.

#include "gui/edit/backup_update_overview.hpp"

#include <algorithm>
#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

using namespace seabass;
using domain::NotCompared;
using domain::StickDifference;
using gui::BackupUpdateGroup;
using gui::BackupUpdateOverview;
using gui::BackupUpdateRow;
using Group = BackupUpdateGroup::Kind;
using Kind = StickDifference::Kind;
using Verdict = StickDifference::Verdict;

namespace
{

int failed = 0;

void check(bool ok, const std::string &what)
{
    std::cout << (ok ? "ok: " : "FAILED: ") << what << std::endl;
    failed += ok ? 0 : 1;
}

const std::vector<std::string> Lists = {"Gigs", "Friday"};

struct Made
{
    gui::SticksCompared compared;

    Made()
    {
        compared.main.root = "/main";
        compared.backup.root = "/backup";
        for (gui::StickToCompare *stick : {&compared.main, &compared.backup}) {
            for (const char *name : {"one", "two", "three", "four", "five"}) {
                domain::Track track;
                track.filePath = stick->root + "/Contents/" + name + ".mp3";
                track.title = std::string("Song ") + name;
                track.artist = "Somebody";
                stick->files.push_back(track);
            }
            for (const char *format : {"rekordbox", "onelibrary", "engine"}) {
                domain::ComparedLibrary &library = stick->libraries[format];
                for (const char *name : {"one", "two", "three", "four", "five"}) {
                    domain::ComparedRow row;
                    row.place = place(name);
                    library.rows.push_back(row);
                }
                library.playlists.push_back({Lists, false, {}, false});
            }
        }
    }

    static std::string place(const std::string &name) { return "/contents/" + name + ".mp3"; }

    StickDifference &add(Kind kind, Verdict verdict, const std::string &format, const std::string &name = {})
    {
        StickDifference one;
        one.kind = kind;
        one.verdict = verdict;
        one.format = format;
        if (!name.empty()) {
            one.placeOnA = place(name);
            one.placeOnB = place(name);
        }
        one.key = "key" + std::to_string(compared.comparison.differences.size());
        compared.comparison.differences.push_back(one);
        return compared.comparison.differences.back();
    }

    BackupUpdateOverview shown() const { return gui::backupUpdateOverview(compared); }
};

const BackupUpdateRow *onlyRow(const BackupUpdateOverview &overview, Group kind)
{
    return overview.groups.size() == 1 && overview.groups[0].kind == kind && overview.groups[0].rows.size() == 1
        ? &overview.groups[0].rows[0]
        : nullptr;
}

std::string text(const BackupUpdateRow *row)
{
    std::string all;
    if (row != nullptr) {
        all = row->artist + "|" + row->title;
        for (const std::string &line : row->lines) {
            all += "|" + line;
        }
    }
    return all;
}

domain::CuePoint cue(domain::CuePoint::Kind kind, int pad, double ms)
{
    domain::CuePoint point;
    point.kind = kind;
    point.hotCueNumber = pad;
    point.positionMs = ms;
    return point;
}

}  // namespace

int main()
{
    check(Made().shown().nothingToDo(), "no difference, no group");

    {
        Made made;
        for (const char *format : {"engine", "rekordbox", "onelibrary"}) {
            StickDifference &one = made.add(Kind::Track, Verdict::TakeFromA, format, "one");
            one.placeOnB.clear();
        }
        const auto shown = made.shown();
        const BackupUpdateRow *row = onlyRow(shown, Group::NewTracks);
        check(row && row->ticked && row->keys.size() == 3
                  && row->libraries == std::vector<std::string>{"rekordbox", "onelibrary", "engine"}
                  && text(row) == "Somebody|Song one",
              "a new track in three libraries is one row, ticked: " + text(row));
        made.compared.comparison.differences[1].declinedBefore = true;
        const auto declined = made.shown();
        row = onlyRow(declined, Group::NewTracks);
        check(row && !row->ticked && row->declinedBefore, "declined the last time, it is there and not ticked");
    }
    {
        Made made;
        for (const char *format : {"rekordbox", "engine"}) {
            made.compared.main.libraries[format].rows[0].comment = "new";
            made.compared.main.libraries[format].rows[0].rating = 1;
            made.compared.backup.libraries[format].rows[0].rating = 4;
            made.add(Kind::Comment, Verdict::TakeFromA, format, "one");
            made.add(Kind::Rating, Verdict::TakeFromA, format, "one");
        }
        const auto shown = made.shown();
        const BackupUpdateRow *row = onlyRow(shown, Group::Details);
        check(row
                  && text(row)
                      == "Somebody|Song one|Comment: \"new\" on the main stick, none on the backup stick|Rating: 1 star on the main "
                         "stick, 4 stars on the backup stick",
              "a track's details are one row, each said once: " + text(row));
    }
    {
        Made made;
        StickDifference &hot = made.add(Kind::HotCue, Verdict::TakeFromA, "engine", "one");
        hot.cueOnA = cue(domain::CuePoint::Kind::Hot, 2, 187440.0);
        hot.cueOnB = cue(domain::CuePoint::Kind::Hot, 2, 59960.0);
        hot.cueOnB->comment = "drop";
        StickDifference &memory = made.add(Kind::MemoryCue, Verdict::TakeFromA, "engine", "one");
        memory.cueOnA = cue(domain::CuePoint::Kind::Memory, 0, 1000.0);
        memory.cueOnA->isLoop = true;
        memory.cueOnA->loopEndMs = 5000.0;
        const auto shown = made.shown();
        const BackupUpdateRow *row = onlyRow(shown, Group::Cues);
        check(row
                  && text(row)
                      == "Somebody|Song one|Hot cue 2: at 3:07.4 on the main stick, at 1:00.0 (drop) on the backup stick|Memory cue "
                         "loop at 0:01.0 to 0:05.0: only on the main stick",
              "cues are said with their place: " + text(row));
    }
    {
        // Two questions and one plain change about one track.
        Made made;
        made.add(Kind::Grid, Verdict::Ask, "rekordbox", "one");
        made.add(Kind::Comment, Verdict::Ask, "rekordbox", "one");
        made.add(Kind::Waveforms, Verdict::TakeFromA, "rekordbox", "one");
        const auto shown = made.shown();
        check(shown.groups.size() == 2 && shown.groups[0].kind == Group::Ask && shown.groups[0].rows.size() == 2
                  && !shown.groups[0].rows[0].ticked && !shown.groups[0].rows[1].ticked && shown.groups[1].kind == Group::Analysis
                  && shown.groups[1].rows[0].ticked && text(&shown.groups[1].rows[0]) == "Somebody|Song one|Other waveforms",
              "questions come first, one for each thing, and take nothing else with them");
    }
    for (const bool onMain : {true, false}) {
        Made made;
        domain::ComparedRow &with = (onMain ? made.compared.backup : made.compared.main).libraries["engine"].rows[0];
        domain::ComparedRow &without = (onMain ? made.compared.main : made.compared.backup).libraries["engine"].rows[0];
        with.grid = with.waveforms = "digest";
        without.grid = without.waveforms = "";
        made.add(Kind::Grid, Verdict::TakeFromA, "engine", "one");
        made.add(Kind::Waveforms, Verdict::TakeFromA, "engine", "one");
        const auto shown = made.shown();
        const std::string stick = onMain ? "main stick" : "backup stick";
        const std::string said = text(onlyRow(shown, Group::Analysis));
        check(said == "Somebody|Song one|No beat grid on the " + stick + "|No waveforms on the " + stick,
              "a stick without an analysis is said to have none: " + said);
    }
    {
        Made made;
        for (const char *format : {"rekordbox", "engine"}) {
            for (const char *name : {"one", "two", "three", "four"}) {
                made.compared.main.libraries[format].playlists[0].members.push_back(Made::place(name));
                StickDifference &one = made.add(Kind::Member, Verdict::TakeFromA, format, name);
                one.titles = Lists;
            }
            made.compared.backup.libraries[format].playlists[0].members.push_back(Made::place("five"));
            made.add(Kind::Order, Verdict::TakeFromA, format).titles = Lists;
            made.add(Kind::Member, Verdict::RemovedOnA, format, "five").titles = Lists;
        }
        const auto shown = made.shown();
        check(shown.groups.size() == 2 && shown.groups[0].kind == Group::Playlists && shown.groups[0].rows.size() == 1
                  && text(&shown.groups[0].rows[0])
                      == "|Gigs / Friday|4 tracks only on the main stick: Somebody: Song four, Somebody: Song one, Somebody: Song "
                         "three and 1 more|Another order of the tracks",
              "a playlist is one row, with its tracks: " + text(&shown.groups[0].rows[0]));
        check(shown.groups.size() == 2 && shown.groups[1].kind == Group::Removed && !shown.groups[1].rows[0].ticked
                  && text(&shown.groups[1].rows[0]) == "|Gigs / Friday|1 track only on the backup stick: Somebody: Song five",
              "what is gone from the main stick is a row of its own, not ticked: " + text(&shown.groups.back().rows[0]));
    }
    {
        Made made;
        made.compared.main.libraries["engine"].playlists[0].members = {Made::place("one")};
        made.add(Kind::Playlist, Verdict::TakeFromA, "engine").titles = Lists;
        StickDifference &renamed = made.add(Kind::PlaylistRenamed, Verdict::Ask, "engine");
        renamed.titles = {"Saturday"};
        renamed.titlesOnB = Lists;
        const auto shown = made.shown();
        check(shown.groups.size() == 2 && text(&shown.groups[0].rows[0]) == "|Saturday|Called \"Gigs / Friday\" on the backup stick"
                  && text(&shown.groups[1].rows[0]) == "|Gigs / Friday|1 track",
              "a new playlist says how much is in it, a renamed one what it was called");
    }
    {
        Made made;
        made.compared.main.files[0].title.clear();
        made.add(Kind::Track, Verdict::RemovedOnA, "engine", "two").placeOnA.clear();
        made.add(Kind::Track, Verdict::BackupsOwn, "engine", "three").placeOnA.clear();
        StickDifference &partly = made.add(Kind::Track, Verdict::TakeFromA, "engine", "one");
        partly.partlyReadOnA = true;
        partly.placeOnB.clear();
        const auto shown = made.shown();
        check(shown.groups.size() == 3 && shown.groups[1].kind == Group::Removed && shown.groups[2].kind == Group::BackupsOwn
                  && text(&shown.groups[1].rows[0]) == "Somebody|Song two"
                  && text(&shown.groups[2].rows[0]) == "Somebody|Song three|Only on the backup stick" && !shown.groups[2].rows[0].ticked,
              "a track only on the backup stick has its name from there");
        check(text(&shown.groups[0].rows[0]) == "|one.mp3|The main stick's could not be read in full.",
              "one without a title is called by its file, and what was not read in full is said: "
                  + text(&shown.groups[0].rows[0]));
    }
    // Where no heading says which stick has it, the row does.
    for (const Verdict verdict : {Verdict::Ask, Verdict::BackupsOwn, Verdict::TakeFromA, Verdict::RemovedOnA}) {
        for (const bool onMain : {true, false}) {
            Made made;
            gui::StickToCompare &other = onMain ? made.compared.backup : made.compared.main;
            other.libraries["engine"].rows.clear();
            other.libraries["engine"].playlists.clear();
            StickDifference &track = made.add(Kind::Track, verdict, "engine", "one");
            (onMain ? track.placeOnB : track.placeOnA).clear();
            made.add(Kind::Playlist, verdict, "engine").titles = Lists;
            const auto shown = made.shown();
            std::string said;
            for (const auto &group : shown.groups) {
                for (const BackupUpdateRow &row : group.rows) {
                    said += text(&row) + ";";
                }
            }
            const bool say = verdict == Verdict::Ask || verdict == Verdict::BackupsOwn;
            const std::string stick = onMain ? "main stick" : "backup stick";
            check(said
                      == "Somebody|Song one" + (say ? "|Only on the " + stick : std::string()) + ";|Gigs / Friday|0 tracks"
                          + (say ? ", only on the " + stick : std::string()) + ";",
                  "which stick has it: " + said);
        }
    }
    {
        // The file is on both, and one library of the main stick lacks it.
        Made made;
        made.compared.main.libraries["engine"].rows.clear();
        made.add(Kind::Track, Verdict::RemovedOnA, "engine", "one");
        const auto shown = made.shown();
        const std::string said = text(onlyRow(shown, Group::Removed));
        check(said.starts_with("Somebody|Song one|In the Engine") && said.ends_with("library only on the backup stick"), said);
    }
    {
        Made made;
        for (const char *format : {"rekordbox", "engine"}) {
            made.compared.comparison.toldOnly.push_back(
                {domain::ToldOnly::What::Title, format, Made::place("one"), Made::place("one"), "New", "Old"});
        }
        made.compared.comparison.toldOnly.push_back(
            {domain::ToldOnly::What::Key, "engine", Made::place("one"), Made::place("one"), "", "Fm"});
        const auto shown = made.shown();
        const BackupUpdateRow *row = onlyRow(shown, Group::ToldOnly);
        check(row && !row->ticked && row->keys.empty() && !shown.nothingToDo()
                  && row->libraries == std::vector<std::string>{"rekordbox", "engine"}
                  && text(row)
                      == "Somebody|Song one|Title: \"New\" on the main stick, \"Old\" on the backup stick|Key: none on the main "
                         "stick, \"Fm\" on the backup stick",
              "what an update cannot bring in line is told, never ticked: " + text(row));
    }
    {
        Made made;
        made.compared.main.libraries["engine"].playlists[0].members = {Made::place("one")};
        StickDifference &one = made.add(Kind::Playlist, Verdict::TakeFromA, "engine");
        one.titles = Lists;
        one.partlyReadOnA = true;
        const auto shown = made.shown();
        check(text(onlyRow(shown, Group::Playlists)) == "|Gigs / Friday|1 track|Some of its tracks are left out.",
              "a playlist taken in part says so: " + text(onlyRow(shown, Group::Playlists)));
    }
    {
        // What the row's cover and its play key need.
        Made made;
        for (gui::StickToCompare *stick : {&made.compared.main, &made.compared.backup}) {
            const std::string of = stick == &made.compared.main ? "main " : "backup ";
            for (std::size_t i = 0; i < stick->files.size(); ++i) {
                stick->files[i].format = "engine";
                stick->files[i].sourceId = of + std::to_string(i);
                stick->files[i].artworkPath = of + "cover " + std::to_string(i / 2);
            }
            stick->libraries["engine"].rows[0].cues = {cue(domain::CuePoint::Kind::Hot, 1, 1000.0)};
        }
        made.add(Kind::Comment, Verdict::TakeFromA, "rekordbox", "one");
        made.add(Kind::Track, Verdict::RemovedOnA, "engine", "two").placeOnA.clear();
        for (const char *name : {"one", "two", "three", "four", "five"}) {
            made.compared.main.libraries["engine"].playlists[0].members.push_back(Made::place(name));
        }
        made.add(Kind::Order, Verdict::TakeFromA, "engine").titles = Lists;
        auto shown = made.shown();
        check(shown.groups.size() == 3, "three groups");
        const BackupUpdateRow &list = shown.groups[0].rows[0];
        check(list.covers == std::vector<std::string>{"main cover 0", "main cover 1", "main cover 2"}, "a playlist's covers, each once");
        const BackupUpdateRow &both = shown.groups[1].rows[0];
        check(both.onMain && both.sourceId == "main 0" && both.format == "engine" && both.artworkPath == "main cover 0"
                  && both.filePath == "/main/Contents/one.mp3" && both.cues.size() == 1,
              "a track on both is played from the main stick");
        const BackupUpdateRow &gone = shown.groups[2].rows[0];
        check(!gone.onMain && gone.sourceId == "backup 1" && gone.filePath == "/backup/Contents/two.mp3", "one only on the backup from there");
        made.compared.main.inDoubt[Made::place("one")] = "its file is not on the stick";
        shown = made.shown();
        check(shown.groups[1].rows[0].filePath.empty(), "and one whose file is in doubt not at all");
    }
    {
        // Tracks of the backup stick alone, in no order.
        Made made;
        made.compared.backup.files[1].artist = "Anybody";
        for (const char *name : {"two", "five", "one"}) {
            made.add(Kind::Track, Verdict::RemovedOnA, "engine", name).placeOnA.clear();
        }
        const auto shown = made.shown();
        const auto &rows = shown.groups[0].rows;
        check(shown.groups.size() == 1 && rows.size() == 3 && text(&rows[0]) == "Anybody|Song two"
                  && text(&rows[1]) == "Somebody|Song five" && text(&rows[2]) == "Somebody|Song one",
              "each is a row of its own, by artist and title");
        check(rows[0].libraries == std::vector<std::string>{"engine"}, "and only the library it is in is named");
    }
    {
        Made made;
        made.compared.backup.inDoubt[Made::place("two")] = "its file is not on the stick";
        NotCompared one;
        one.reason = NotCompared::Reason::FileInDoubt;
        one.format = "engine";
        one.placeOnB = Made::place("two");
        made.compared.comparison.notCompared.push_back(one);
        const auto shown = made.shown();
        check(shown.notCompared.size() == 1 && shown.notCompared[0].text == "On the backup stick: its file is not on the stick"
                  && shown.notCompared[0].names == std::vector<std::string>{"Somebody: Song two"},
              "a doubt about the backup stick's file is said of it");
    }
    {
        Made made;
        made.compared.paired.whyLeftOut[Made::place("one")] = "the same name, but another size";
        made.compared.paired.whyLeftOut[Made::place("five")] = "a streaming track, which is no file to copy";
        made.compared.main.files[4].streamingSource = "Beatport";
        made.compared.main.inDoubt[Made::place("two")] = "its file is not on the stick";
        const auto say = [&made](NotCompared::Reason reason, const std::string &format, const std::string &name) {
            NotCompared one;
            one.reason = reason;
            one.format = format;
            one.placeOnA = name.empty() ? std::string() : Made::place(name);
            made.compared.comparison.notCompared.push_back(one);
        };
        say(NotCompared::Reason::FileInDoubt, "engine", "two");
        say(NotCompared::Reason::FileInDoubt, "rekordbox", "two");
        say(NotCompared::Reason::LibraryUnreadable, "onelibrary", "");
        const auto shown = made.shown();
        check(shown.notCompared.size() == 4
                  && shown.notCompared[0].text == "Streaming tracks have no file on the stick, so an update leaves them out."
                  && shown.notCompared[0].names == std::vector<std::string>{"Somebody: Song five"}
                  && shown.notCompared[1].names == std::vector<std::string>{"Somebody: Song one (the same name, but another size)"}
                  && shown.notCompared[2].text == "The OneLibrary library cannot be read on one of the sticks, so nothing in it is compared."
                  && shown.notCompared[2].names.empty() && shown.notCompared[3].text == "On the main stick: its file is not on the stick"
                  && shown.notCompared[3].names == std::vector<std::string>{"Somebody: Song two"},
              "what is not compared is said once, with why");
        const auto &count = shown.notComparedCount;
        check(count.tracks == 3 && count.playlists == 0 && count.libraries == 1 && !count.more,
              "the tracks are counted, each once, and not the reasons");
        check(!shown.hasNote && shown.noteTrouble.empty(), "no note is no trouble");
        made.compared.noteTrouble = "zlib code -3";
        check(made.shown().noteTrouble == "What the backup stick knows of its last update cannot be read.", "a damaged one is");
        made.compared.noteNewer = true;
        check(made.shown().noteTrouble.starts_with("A newer version of Seabass"), "and one of a later Seabass is another");
        made.compared.note.emplace();
        check(made.shown().hasNote, "a note that holds is said");
    }
    {
        // One track by its place on either stick, two of one name, and a
        // playlist in two libraries.
        Made made;
        made.compared.paired.pairing.same.push_back({Made::place("one"), Made::place("elsewhere")});
        made.compared.main.files[1].title = "Song one";
        const auto say = [&made](NotCompared::Reason reason, const std::string &onA, const std::string &onB,
                                 const std::string &format, const std::vector<std::string> &titles = {}) {
            made.compared.comparison.notCompared.push_back({reason, format, onA, onB, titles});
        };
        say(NotCompared::Reason::CuesUnread, Made::place("one"), Made::place("elsewhere"), "engine");
        say(NotCompared::Reason::CuesUnread, Made::place("two"), Made::place("two"), "engine");
        say(NotCompared::Reason::GridUnread, "", Made::place("elsewhere"), "engine");
        say(NotCompared::Reason::StreamingTracks, "", "", "engine", {"Set", "Friday"});
        say(NotCompared::Reason::StreamingTracks, "", "", "onelibrary", {"Set", "Friday"});
        auto shown = made.shown();
        check(shown.notComparedCount.tracks == 2 && shown.notComparedCount.playlists == 1
                  && shown.notComparedCount.libraries == 0 && !shown.notComparedCount.more,
              "a track is one, whichever stick names it");
        check(shown.notCompared.size() == 4 && shown.notCompared[0].names.size() == 2 && !shown.notCompared[0].ofPlaylists
                  && shown.notCompared[2].ofPlaylists,
              "two tracks of one name are two");
        say(NotCompared::Reason::RowsUnplaced, "", "", "engine");
        shown = made.shown();
        check(shown.notComparedCount.more && shown.notComparedCount.libraries == 0,
              "tracks nobody can count make it more than the number, and their library is compared");
    }
    for (int reason = 0; reason <= static_cast<int>(NotCompared::Reason::StreamingTracks); ++reason) {
        Made made;
        NotCompared one;
        one.reason = static_cast<NotCompared::Reason>(reason);
        one.format = "engine";
        made.compared.comparison.notCompared.push_back(one);
        const auto shown = made.shown();
        check(shown.notCompared.size() == 1 && !shown.notCompared[0].text.empty()
                  && shown.notCompared[0].text.find("--") == std::string::npos,
              "every reason has words: " + (shown.notCompared.empty() ? std::string() : shown.notCompared[0].text));
    }
    return failed == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
