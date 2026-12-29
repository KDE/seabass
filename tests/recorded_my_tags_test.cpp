// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// The My Tags lines of the record's companion (#369,
// src/infrastructure/local/recorded_my_tags.hpp). A tag "recorded" that the
// two libraries never both had would have Sync take a tag off a track, and a
// line lost without a word keeps one there for good.
//
//  1. Round trip through the function the record writers call: names with
//     tab, backslash, ";" and no letters of ours, twins apart, "no tag"
//     apart from "not recorded", the vocabulary in its order, the genres
//     beside them.
//  2. An older Seabass writes the record and its genres: the lines are kept
//     byte for byte and count. Bound, as a genre is, they would be gone.
//  3. Seabass 1.0 writes the record alone: the tags count, the genres do not.
//  4. A save that says nothing of the tags leaves them; a Sync carries what
//     neither side changed, forgets what it is told to, and drops tracks the
//     record has no more.
//  5. A save cut off, or that could not record: the note of it stays, and the
//     lines of before with it; the next Sync takes both away.
//  6. Lines not to be believed.
//  7. What the writer refuses, writing nothing.
//  8. A companion of a newer Seabass is left as it is, and no change begins.
//  9. A file deleted takes its line along, also with the next record alone:
//     imported again at the path, it is not recorded.
// 10. The Sync after a save that was cut off carries nothing it did not agree
//     on, or its own record would make the open ones look settled.
// 11. A file agreed on under another spelling is forgotten, unless the stick
//     has both spellings as two files.
// 12. The names Engine's playlists had when a save began: kept with the note,
//     less those Engine no longer has; a note without them, as an older
//     Seabass writes it, or with some that do not read says none.

#include "infrastructure/local/recorded_my_tags.hpp"

#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

#include "domain/recorded_my_tags.hpp"
#include "domain/rekordbox_baseline.hpp"
#include "infrastructure/hashing/sha256.hpp"
#include "infrastructure/local/deleted_tracks_record.hpp"
#include "infrastructure/local/gzip_text.hpp"
#include "infrastructure/local/rekordbox_baseline_file.hpp"
#include "infrastructure/local/rekordbox_baseline_more_file.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "scratch_path.hpp"

namespace fs = std::filesystem;
using namespace seabass;
using namespace seabass::infrastructure::local;
using domain::MyTagName;
using domain::RecordedMyTag;
using Tags = std::set<MyTagName>;

namespace
{

void require(bool ok, const std::string &what)
{
    if (!ok) {
        std::cerr << "FAIL: " << what << "\n";
        std::exit(1);
    }
}

const auto NoHook = [](const std::string &) {};

const std::string One = "Contents/One.mp3";
const std::string Two = "Contents/Two.mp3";
const std::string Composed = "Contents/Caf\xC3\xA9.mp3";
const std::string Decomposed = "Contents/Cafe\xCC\x81.mp3";
const MyTagName House{"Genre", "House"};
const MyTagName Odd{"Mood\twide", "a;b\\c\nd"};

fs::path companionOf(const fs::path &root)
{
    return infrastructure::paths::stickRekordboxBaselineMore(root);
}

std::string bytesOf(const fs::path &file)
{
    std::ifstream in(file, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
}

std::string keyOf(const std::string &path)
{
    // Twins share a plain key and have one of their own in the record.
    return path == Decomposed ? "contents/caf\xC3\xA9.mp3#2" : path == Composed ? "contents/caf\xC3\xA9.mp3"
         : path == One        ? "contents/one.mp3"
                              : "contents/two.mp3";
}

void writeRecord(const fs::path &root, std::uint64_t sequence, const std::vector<std::string> &paths)
{
    domain::RekordboxBaseline record;
    record.pdbSequence = sequence;
    record.engineUuid = "uuid";
    record.recordedAtUnix = 1700000000 + static_cast<std::int64_t>(sequence);
    record.writer = "Seabass test";
    for (const std::string &path : paths) {
        domain::BaselineTrack track;
        track.pathKey = keyOf(path);
        track.stickRelativePath = path;
        track.bpm = 120.0;
        track.durationMs = 1000;
        record.tracks.push_back(track);
    }
    std::string error;
    require(writeRekordboxBaseline(root, record, NoHook, &error), "the record: " + error);
}

// A save that writes the record and then what the shared function writes.
void save(const fs::path &root, std::uint64_t sequence, const std::vector<std::string> &paths,
          const std::map<GenreTrack, std::string> &genres, const TagsAfterCommit *tags)
{
    const CountedGenres counted = countedGenres(root);
    writeRecord(root, sequence, paths);
    GenresAfterCommit after;
    after.agreed = genres;
    std::string error;
    require(rewriteRecordedGenres(root, counted, after, NoHook, &error, nullptr, tags), "the save: " + error);
}

std::vector<std::string> rawTagLines(const fs::path &root)
{
    std::vector<std::string> raw;
    for (const BaselineMoreLine &line : readRekordboxBaselineMore(root).lines) {
        if (line.kind == "m" || line.kind == "v" || line.kind == "w") {
            raw.push_back(line.raw);
        }
    }
    return raw;
}

std::optional<Tags> tagsOf(const fs::path &root, const std::string &path)
{
    const domain::RecordedMyTags recorded = recordedMyTags(root);
    const auto at = recorded.tagsOf.find(path);
    return at == recorded.tagsOf.end() ? std::nullopt : std::optional<Tags>(at->second);
}

void plant(const fs::path &root, int version, const std::string &lines)
{
    const std::string body = "seabass-rekordbox-baseline-more\t" + std::to_string(version) + "\t\tSeabass\n" + lines;
    std::string problem;
    const auto packed = gzipBytes(
        body + "#sha256\t" + infrastructure::hashing::toHex(infrastructure::hashing::Sha256::of(body)) + "\n", &problem);
    require(packed.has_value(), problem);
    fs::create_directories(companionOf(root).parent_path());
    std::ofstream(companionOf(root), std::ios::binary | std::ios::trunc) << *packed;
}

fs::path freshStick(const std::string &name)
{
    const fs::path root = testing::scratchRoot() / "recorded_my_tags_test" / name;
    fs::remove_all(root);
    fs::create_directories(root);
    return root;
}

const std::vector<RecordedMyTag> Vocabulary = {
    {true, 1, {"Genre", ""}, std::nullopt, std::nullopt},
    {false, 1, House, 1374247041u, 1374247041u},
    {false, 1, {"Genre", "Never"}, std::nullopt, 7u},
    {true, 4, {Odd.category, ""}, std::nullopt, std::nullopt},
    {false, 4, Odd, 4000000000u, std::nullopt},
};

TagsAfterCommit wholeSync()
{
    TagsAfterCommit after;
    after.agreed = {{One, {House, Odd}}, {Two, {}}, {Composed, {House}}, {Decomposed, {Odd}}};
    after.vocabulary = Vocabulary;
    return after;
}

}  // namespace

int main()
{
    const std::vector<std::string> all = {One, Two, Composed, Decomposed};
    const GenreTrack oneTrack{keyOf(One), One};
    std::string error;

    {
        const fs::path root = freshStick("round trip");
        require(!recordedMyTags(root).recorded, "1: nothing recorded on a stick without a companion");
        const TagsAfterCommit after = wholeSync();
        save(root, 1, all, {{oneTrack, "Techno"}}, &after);
        const domain::RecordedMyTags recorded = recordedMyTags(root);
        require(recorded.recorded && !recorded.interrupted, "1: recorded");
        require(recorded.tagsOf == after.agreed, "1: every file's tags read back, twins apart, none as none");
        require(recorded.vocabulary == Vocabulary, "1: and the vocabulary");
        require(!tagsOf(root, "contents/one.mp3"), "1: another spelling of a path is not recorded");
        require(recordedGenres(readRekordboxBaselineMore(root)).genreOf(oneTrack.first, One) == "Techno",
                "1: the genres in the same write");
    }

    {
        const fs::path root = freshStick("older");
        const TagsAfterCommit after = wholeSync();
        save(root, 1, all, {{oneTrack, "Techno"}}, &after);
        const auto before = rawTagLines(root);
        require(before.size() == 4 + Vocabulary.size(), "2: a line for each track and each word");
        // As a Seabass that knows genres and no tags does.
        save(root, 2, all, {{oneTrack, "House"}}, nullptr);
        require(rawTagLines(root) == before, "2: kept byte for byte over its new record");
        require(recordedMyTags(root).tagsOf == after.agreed, "2: and they count");

        writeRecord(root, 3, all);
        const BaselineMoreReading reading = readRekordboxBaselineMore(root);
        require(!recordedGenres(reading).recorded, "3: 1.0 moved the record from under the genres");
        require(recordedMyTags(reading).tagsOf == after.agreed && recordedMyTags(reading).vocabulary == Vocabulary,
                "3: not from under the tags");
    }

    {
        const fs::path root = freshStick("carried");
        const TagsAfterCommit first = wholeSync();
        save(root, 1, all, {}, &first);
        TagsAfterCommit second;
        second.agreed = {{One, {House}}};
        second.forgotten = {Composed};
        save(root, 2, {One, Two, Composed}, {}, &second);
        require(tagsOf(root, One) == Tags{House}, "4: what is agreed now");
        require(tagsOf(root, Two) == Tags{}, "4: carried");
        require(!tagsOf(root, Composed), "4: forgotten");
        require(!tagsOf(root, Decomposed), "4: not in the record any more");
        require(recordedMyTags(root).vocabulary == Vocabulary, "4: a vocabulary that did not read leaves the one before");
        TagsAfterCommit third;
        third.vocabulary = std::vector<RecordedMyTag>{Vocabulary[0]};
        save(root, 3, {One, Two}, {}, &third);
        require(recordedMyTags(root).vocabulary == *third.vocabulary, "4: a new one takes its place");
    }

    {
        const fs::path root = freshStick("cut off");
        const TagsAfterCommit first = wholeSync();
        save(root, 1, all, {}, &first);
        int hooks = 0;
        const auto counting = [&](const std::string &) { ++hooks; };
        require(noteTagsBeingWritten(root, {}, counting, &error) && hooks == 1, "5: noted, backed up first: " + error);
        require(noteTagsBeingWritten(root, {}, counting, &error) && hooks == 1, "5: noted once");
        domain::RecordedMyTags recorded = recordedMyTags(root);
        require(recorded.interrupted && recorded.tagsOf == first.agreed, "5: cut off here, it says so");
        // Its record landed, and an ordinary save came after.
        save(root, 2, all, {}, nullptr);
        require(recordedMyTags(root).interrupted, "5: no other save takes the note away");

        TagsAfterCommit second;
        second.agreed = {{One, {}}};
        const std::string before = bytesOf(companionOf(root));
        const auto full = [](const std::string &) { throw std::runtime_error("the stick is full"); };
        require(!rewriteRecordedGenres(root, countedGenres(root), {}, full, &error, nullptr, &second)
                    && error.find("the stick is full") != std::string::npos,
                "5: a save that cannot record says why");
        require(bytesOf(companionOf(root)) == before && recordedMyTags(root).interrupted, "5: and changes nothing");

        save(root, 3, all, {}, &second);
        recorded = recordedMyTags(root);
        require(!recorded.interrupted && tagsOf(root, One) == Tags{}, "5: a Sync that finishes takes it away");
    }

    {
        const fs::path root = freshStick("lines");
        plant(root, 1,
              "m\tf\tcontents/one.mp3\tContents/One.mp3\t1\tGenre\tHouse\ta later field\n"
              "m\tf\tk\tContents/no-count.mp3\n"
              "m\tf\tk\tContents/word.mp3\tx\n"
              "m\tf\tk\tContents/minus.mp3\t-1\n"
              "m\tf\tk\tContents/short.mp3\t2\tGenre\tHouse\tGenre\n"
              "m\tf\tk\tContents/huge.mp3\t18446744073709551615\tGenre\tHouse\n"
              "m\tf\tk\n"
              "m\tf\tk\tContents/twice.mp3\t0\n"
              "m\tf\tk2\tContents/twice.mp3\t1\tGenre\tHouse\n"
              "m\tf\tk3\tContents/twice.mp3\t0\n"
              "m\tb\tk\tContents/bound.mp3\t0\n"
              "v\tf\t\tc\t1\tGenre\n"
              "v\tf\t\tt\t1\tGenre\tHouse\t5\tx\tlater\n"
              "v\tf\t\tt\t1\tGenre\tShort\n"
              "v\tf\t\tq\t1\tGenre\tKind\t1\t1\n"
              "v\tf\t\tc\tx\tGenre\n");
        const domain::RecordedMyTags recorded = recordedMyTags(root);
        require(recorded.tagsOf == std::map<std::string, Tags>{{One, {House}}}, "6: only the line that says it all");
        require(recorded.vocabulary
                    == std::vector<RecordedMyTag>{{true, 1, {"Genre", ""}, std::nullopt, std::nullopt},
                                                  {false, 1, House, 5u, std::nullopt}},
                "6: the words that can be read");
    }

    {
        const fs::path root = freshStick("refused");
        writeRecord(root, 1, all);
        int hooks = 0;
        const auto counting = [&](const std::string &) { ++hooks; };
        for (const std::string kind : {"m", "v", "w"}) {
            require(!writeRekordboxBaselineMoreKind(root, kind, {{kind, true, "k", {One, "0"}, {}}}, counting, &error),
                    "7: a bound line of " + kind);
        }
        require(!writeRekordboxBaselineMoreKinds(root, {{"m", {}}, {"m", {}}}, counting, &error), "7: a kind twice");
        require(!writeRekordboxBaselineMoreKinds(root, {{"g", {}}, {"m", {{"v", false, "", {}, {}}}}}, counting, &error),
                "7: a line under another kind");
        require(hooks == 0 && !fs::exists(companionOf(root)), "7: nothing written");
    }

    {
        const fs::path root = freshStick("newer");
        plant(root, 2, "m\tf\tk\tContents/One.mp3\t0\n");
        const std::string before = bytesOf(companionOf(root));
        require(!recordedMyTags(root).recorded, "8: nothing read of it");
        require(!noteTagsBeingWritten(root, {}, NoHook, &error) && !error.empty(), "8: no change of the tags begins");
        writeRecord(root, 1, all);
        const TagsAfterCommit after = wholeSync();
        std::string note;
        require(rewriteRecordedGenres(root, countedGenres(root), {}, NoHook, &error, &note, &after) && !note.empty(),
                "8: left alone, with a note: " + error);
        require(bytesOf(companionOf(root)) == before, "8: the file is as it was");
    }

    {
        const fs::path root = freshStick("deleted");
        const TagsAfterCommit after = wholeSync();
        save(root, 1, all, {}, &after);
        require(noteTracksDeleted(root, {{"2026-12-29", "A", "B", 1.0, One}}, NoHook, &error), "9: " + error);
        require(!tagsOf(root, One) && tagsOf(root, Two) == Tags{} && tagsOf(root, Decomposed) == Tags{Odd},
                "9: its line went, the others stay");
        // Two is gone by another hand: an ordinary save records without it.
        save(root, 2, {One, Composed, Decomposed}, {{oneTrack, "Techno"}}, nullptr);
        save(root, 3, all, {{oneTrack, "Techno"}}, nullptr);
        require(!tagsOf(root, One) && !tagsOf(root, Two), "9: both back at their paths, neither recorded");
        require(tagsOf(root, Composed) == Tags{House} && recordedMyTags(root).vocabulary == Vocabulary,
                "9: the rest is as it was");
        require(!readRekordboxBaselineMore(root).kindRecorded("m"), "9: a companion alone does not say the tags are recorded");
    }

    {
        const fs::path root = freshStick("open after a cut");
        const TagsAfterCommit first = wholeSync();
        save(root, 1, all, {}, &first);
        require(noteTagsBeingWritten(root, {}, NoHook, &error), "10: " + error);
        TagsAfterCommit second;
        second.agreed = {{One, {House}}};
        second.afterInterrupted = recordedMyTags(root).interrupted;
        second.stillOpen = true;
        save(root, 2, all, {}, &second);
        require(tagsOf(root, One) == Tags{House} && !tagsOf(root, Two) && recordedMyTags(root).interrupted,
                "10: something still to be answered: w stays");
        second.stillOpen = false;
        save(root, 3, all, {}, &second);
        require(tagsOf(root, One) == Tags{House} && !tagsOf(root, Two) && !tagsOf(root, Composed),
                "10: what is still open is not recorded");
        require(!recordedMyTags(root).interrupted && recordedMyTags(root).vocabulary == Vocabulary, "10: and w is gone");
    }

    {
        const fs::path root = freshStick("spelled");
        const TagsAfterCommit first = wholeSync();
        save(root, 1, all, {}, &first);
        TagsAfterCommit second;
        second.agreed = {{"Contents/ONE.mp3", {}}, {Composed, {}}};
        second.apartPaths = {Composed, Decomposed};
        save(root, 2, all, {}, &second);
        require(!tagsOf(root, One), "11: agreed as ONE.mp3, so what One.mp3 had may no longer hold");
        require(tagsOf(root, Composed) == Tags{} && tagsOf(root, Decomposed) == Tags{Odd}, "11: the twin keeps its own");
        TagsAfterCommit third;
        third.agreed = {{Composed, {House}}};
        save(root, 3, all, {}, &third);
        require(!tagsOf(root, Decomposed), "11: not told apart, the other spelling is forgotten");
        require(tagsOf(root, Two) == Tags{}, "11: a file nobody spoke of is carried");
    }

    {
        using Names = std::map<std::int64_t, MyTagName>;
        const fs::path root = freshStick("names");
        const TagsAfterCommit first = wholeSync();
        save(root, 1, all, {}, &first);
        const Names names{{7, {"Genre", ""}}, {8, House}, {12, Odd}};
        int hooks = 0;
        const auto counting = [&](const std::string &) { ++hooks; };
        require(noteTagsBeingWritten(root, names, counting, &error) && recordedMyTags(root).playlists == names, "12: " + error);
        // The next save, once the names were changed and one was made.
        require(noteTagsBeingWritten(root, {{7, {"Genre", ""}}, {8, Odd}, {12, House}, {13, {"Genre", "New"}}}, counting, &error)
                    && hooks == 1 && recordedMyTags(root).playlists == names,
                "12: the names of the record stay");
        require(noteTagsBeingWritten(root, {{8, Odd}}, counting, &error) && hooks == 2
                    && recordedMyTags(root).playlists == Names{{8, House}} && recordedMyTags(root).interrupted,
                "12: not those of playlists Engine no longer has");
        TagsAfterCommit second;
        second.agreed = first.agreed;
        second.afterInterrupted = true;
        second.stillOpen = true;
        second.playlists = {{8, Odd}};
        save(root, 2, all, {}, &second);
        require(recordedMyTags(root).playlists == Names{{8, Odd}}, "12: something left open: the names beside the new record");
        save(root, 3, all, {}, nullptr);
        require(recordedMyTags(root).playlists == Names{{8, Odd}}, "12: kept by any other save");
        second.stillOpen = false;
        save(root, 4, all, {}, &second);
        require(!recordedMyTags(root).interrupted && !recordedMyTags(root).playlists, "12: gone with the note");

        for (const std::string line : {"w\tf\t\n", "w\tf\t\tx\n", "w\tf\t\t2\t8\tGenre\tHouse\n", "w\tf\t\t1\ty\tGenre\tHouse\n",
                                       "w\tf\t\t2\t8\tGenre\tHouse\t8\tGenre\tTechno\n",
                                       "w\tf\t\t0\nw\tf\t\t0\n"}) {
            plant(root, 1, line);
            require(recordedMyTags(root).interrupted && !recordedMyTags(root).playlists, "12: no names in " + line);
            const std::string before = bytesOf(companionOf(root));
            require(noteTagsBeingWritten(root, names, counting, &error) && bytesOf(companionOf(root)) == before,
                    "12: nor are they made up later: " + line);
        }
        plant(root, 1, "w\tf\t\t1\t8\tGenre\tHouse\ta later field\n");
        require(recordedMyTags(root).playlists == Names{{8, House}}, "12: a later Seabass's field is passed over");
    }

    std::cout << "recorded_my_tags_test: all passed\n";
    return 0;
}
