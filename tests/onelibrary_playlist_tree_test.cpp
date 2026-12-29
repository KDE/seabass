// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// OneLibraryCueWriter's playlist tree (#62): the steps rekordbox 7.2.18 took
// on a stick (create Q1, a long Unicode name first in the level, a folder
// holding a playlist, reorder Q1, delete Q1, delete the folder), replayed
// on rekordbox's own starting exportLibrary.db. After each step the tree
// and every playlist's content must be what rekordbox's database held
// (tests/fixtures/onelibrary_playlist_tree/expected.tsv, read from its
// snapshots: path, sequenceNo, folder, content ids). Two differences are
// deliberate: reordering Q1 leaves Q1 where it is (rekordbox also moved
// it to the top of the level), and deleting a playlist leaves its tracks
// (rekordbox deleted those no other playlist held). Step 4b puts the top
// level into a new order and back (#384, reorderPlaylistLevel).

#include <algorithm>
#include <cassert>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <memory>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "infrastructure/onelibrary/onelibrary_key.hpp"
#include "infrastructure/onelibrary/sqlcipher_dyn.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "scratch_path.hpp"

namespace fs = std::filesystem;
using seabass::infrastructure::onelibrary::OneLibraryCueWriter;

namespace
{

const std::string LongName = "T\xc3\xabst \xc3\x9cn\xc3\xaf" "code Playlist with a name long enough that it cannot be a short device "
                             "string, which tops out at one hundred and twenty six bytes";

// The step's lines as expected.tsv spells them, from the writer's tree.
std::vector<std::string> describe(OneLibraryCueWriter &w)
{
    const auto tree = w.playlistTree();
    std::map<int64_t, OneLibraryCueWriter::PlaylistNode> byId;
    for (const auto &n : tree) {
        byId[n.id] = n;
    }
    std::map<std::string, std::string> lines;
    for (const auto &n : tree) {
        std::string path = n.name;
        for (int64_t p = n.parentId; p != 0; p = byId.at(p).parentId) {
            path = byId.at(p).name + "/" + path;
        }
        std::string content;
        int64_t expectedSequence = 1;
        for (const auto &[c, sequence] : w.playlistContent(path)) {
            assert(sequence == expectedSequence++ && "sequenceNo runs 1, 2, 3... with no gap");
            content += (content.empty() ? "" : ",") + std::to_string(c);
        }
        lines[path] = path + "\t" + std::to_string(n.sequenceNo) + "\t" + (n.isFolder ? "1" : "0") + "\t" + content;
    }
    assert(w.playlistContentRowsWithoutPlaylist() == 0 && "no content left for a deleted playlist");
    std::vector<std::string> out;
    for (const auto &[path, line] : lines) {
        out.push_back(line);
    }
    return out;
}

std::map<int, std::vector<std::string>> expectedSteps(const fs::path &file)
{
    std::map<int, std::vector<std::string>> steps;
    std::ifstream in(file);
    std::string line;
    int step = 0;
    while (std::getline(in, line)) {
        // A Windows checkout with core.autocrlf hands the file over with
        // CRLF line endings.
        if (!line.empty() && line.back() == '\r') {
            line.pop_back();
        }
        if (line.rfind("step ", 0) == 0) {
            step = std::stoi(line.substr(5));
        } else if (!line.empty()) {
            steps[step].push_back(line);
        }
    }
    return steps;
}

bool same(const std::vector<std::string> &mine, const std::vector<std::string> &theirs, int step)
{
    if (mine == theirs) {
        return true;
    }
    std::cerr << "step " << step << " differs\n  seabass:\n";
    for (const auto &l : mine) {
        std::cerr << "    " << l << "\n";
    }
    std::cerr << "  rekordbox:\n";
    for (const auto &l : theirs) {
        std::cerr << "    " << l << "\n";
    }
    return false;
}

}  // namespace

int main(int argc, char **argv)
{
    if (argc < 2) {
        std::cerr << "usage: onelibrary_playlist_tree_test <tests/fixtures/onelibrary_playlist_tree>\n";
        return 2;
    }
    const fs::path ref = seabass::pathFromUtf8(argv[1]);
    const auto expected = expectedSteps(ref / "expected.tsv");
    assert(expected.size() == 6);
    const fs::path stick = seabass::testing::scratchRoot() / "seabass_onelibrary_playlist_tree_test";
    fs::remove_all(stick);
    // The log is what this library is for. Whoever opens the fixture itself
    // empties it: tools/clean-library-fixtures.py makes it again.
    assert(fs::file_size(ref / "0-base" / "PIONEER" / "rekordbox" / "exportLibrary.db-wal") == 32 + 3 * (24 + 4096));
    // A copy first: SQLite rewrites -wal and -shm beside whatever it opens.
    fs::create_directories(stick / "PIONEER" / "rekordbox");
    for (const char *name : {"exportLibrary.db", "exportLibrary.db-wal"}) {
        fs::copy_file(ref / "0-base" / "PIONEER" / "rekordbox" / name, stick / "PIONEER" / "rekordbox" / name);
    }
    const auto file = [&](const char *artist, const char *album, const char *name) {
        return seabass::pathToUtf8(stick / "Contents" / artist / album / name);
    };
    // Held by pointer so it can be closed before the scratch stick is
    // removed: Windows will not delete a database something has open.
    auto writer = std::make_unique<OneLibraryCueWriter>(seabass::pathToUtf8(stick / "PIONEER"));
    OneLibraryCueWriter &w = *writer;

    // 1. Q1 with a01..a05.
    assert(w.createPlaylist("", "Q1", false) == 1);
    for (const auto &f : {file("Tone Artist 01", "Tone Album 01", "a01.mp3"), file("Tone Artist 02", "Tone Album 02", "a02.mp3"),
                          file("Tone Artist 03", "Tone Album 03", "a03.mp3"), file("Tone Artist 04", "Tone Album 04", "a04.mp3"),
                          file("Tone Artist 05", "Tone Album 01", "a05.mp3")}) {
        assert(w.addToPlaylist("Q1", f));
    }
    assert(same(describe(w), expected.at(1), 1));
    std::cout << "step 1 (the first playlist) OK\n";

    // 2. The long Unicode name, first in the level.
    assert(w.createPlaylist("", LongName, false, 0) == 2);
    for (const auto &f : {file("Tone Artist 01", "Tone Album 02", "a06.mp3"), file("Tone Artist 02", "Tone Album 03", "a07.mp3"),
                          file("Tone Artist 03", "Tone Album 04", "a08.mp3")}) {
        assert(w.addToPlaylist(LongName, f));
    }
    assert(same(describe(w), expected.at(2), 2));
    std::cout << "step 2 (a long Unicode name, first in its level) OK\n";

    // 3. A folder holding a playlist; a name its level has, and a parent
    //    that is not a folder, are refused.
    assert(w.createPlaylist("", "F1", true, 0) == 3);
    assert(w.createPlaylist("F1", "F1A", false) == 4);
    assert(w.addToPlaylist("F1/F1A", file("Nouvel Artiste", "Nouvel Album", "b01.mp3")));
    assert(w.addToPlaylist("F1/F1A", file("Tone Artist 01", "Tone Album 01", "c01.mp3")));
    for (const auto &[parent, name] : std::vector<std::pair<std::string, std::string>>{{"", "Q1"}, {"Q1", "inside"}, {"", "a/b"}}) {
        bool refused = false;
        try {
            w.createPlaylist(parent, name, false);
        } catch (const std::invalid_argument &) {
            refused = true;
        }
        assert(refused);
    }
    // A folder takes no tracks, by its path as by its id (#361): refused,
    // and no entry written against it (the comparison below covers both).
    for (const bool byId : {false, true}) {
        bool refused = false;
        try {
            const std::string f = file("Nouvel Artiste", "Nouvel Album", "b01.mp3");
            (void)(byId ? w.addToPlaylistById(3, f) : w.addToPlaylist("F1", f));
        } catch (const std::runtime_error &e) {
            refused = std::string(e.what()).find("\"F1\" is a folder") != std::string::npos;
        }
        assert(refused && "a folder takes no tracks");
        assert(w.playlistContentById(3).empty() && "nothing written against the folder");
    }
    assert(same(describe(w), expected.at(3), 3));
    std::cout << "step 3 (a folder with a playlist; duplicates and non-folders refused) OK\n";

    // 4. a05 to the top of Q1: Q1's content as rekordbox's. The tree is
    //    not compared: rekordbox also moved Q1 to the top of its level.
    const std::vector<std::string> q1 = {file("Tone Artist 05", "Tone Album 01", "a05.mp3"), file("Tone Artist 01", "Tone Album 01", "a01.mp3"),
                                         file("Tone Artist 02", "Tone Album 02", "a02.mp3"), file("Tone Artist 03", "Tone Album 03", "a03.mp3"),
                                         file("Tone Artist 04", "Tone Album 04", "a04.mp3")};
    assert(w.reorderPlaylist("Q1", q1));
    assert(!w.reorderPlaylist("Q1", q1));
    {
        bool refused = false;
        try {
            w.reorderPlaylist("Q1", {q1[0], q1[1]});
        } catch (const std::invalid_argument &) {
            refused = true;
        }
        assert(refused);
        std::string q1Line;
        for (const auto &l : expected.at(4)) {
            if (l.rfind("Q1\t", 0) == 0) {
                q1Line = l.substr(l.rfind('\t') + 1);
            }
        }
        std::string mine;
        for (const auto &[c, sequence] : w.playlistContent("Q1")) {
            mine += (mine.empty() ? "" : ",") + std::to_string(c);
        }
        assert(!q1Line.empty() && mine == q1Line);
    }
    std::cout << "step 4 (reordering, as rekordbox did) OK\n";

    // 4b. The top level put into a new order and back (#384):
    //     reorderPlaylistLevel numbers the level from 0 in the order asked,
    //     paths, folders and content as they were; the same order again
    //     writes nothing; anything but exactly the level is refused.
    {
        const auto topLevel = [&] {
            std::vector<std::pair<int64_t, int64_t>> sorted;
            for (const auto &n : w.playlistTree()) {
                if (n.parentId == 0) {
                    sorted.emplace_back(n.sequenceNo, n.id);
                }
            }
            std::sort(sorted.begin(), sorted.end());
            std::vector<int64_t> ids;
            for (size_t i = 0; i < sorted.size(); ++i) {
                assert(sorted[i].first == static_cast<int64_t>(i) && "sequenceNo runs 0..n-1");
                ids.push_back(sorted[i].second);
            }
            return ids;
        };
        // describe() without the sequence numbers, sorted.
        const auto shape = [&] {
            std::vector<std::string> lines;
            for (const auto &l : describe(w)) {
                const size_t a = l.find('\t');
                const size_t b = l.find('\t', a + 1);
                lines.push_back(l.substr(0, a) + l.substr(b));
            }
            std::sort(lines.begin(), lines.end());
            return lines;
        };
        const std::vector<int64_t> original = topLevel();
        assert(original.size() == 3);
        const auto before = shape();
        const auto described = describe(w);
        std::vector<int64_t> reversed(original.rbegin(), original.rend());
        assert(w.reorderPlaylistLevel(0, reversed) && "a new order is written");
        assert(topLevel() == reversed && "the level reads back in the new order");
        assert(shape() == before && "paths, folders and content as they were");
        assert(!w.reorderPlaylistLevel(0, reversed) && "the order is that already");
        for (const std::vector<int64_t> &wrong : {std::vector<int64_t>{reversed[0], reversed[1]},
                                                  std::vector<int64_t>{reversed[0], reversed[1], reversed[2], 999},
                                                  std::vector<int64_t>{reversed[0], reversed[0], reversed[1]}}) {
            bool refused = false;
            try {
                w.reorderPlaylistLevel(0, wrong);
            } catch (const std::invalid_argument &) {
                refused = true;
            }
            assert(refused && "an order that is not exactly the level is refused");
        }
        assert(topLevel() == reversed && "a refused order changes nothing");
        assert(w.reorderPlaylistLevel(0, original));
        assert(describe(w) == described && "back in the old order, as it was");
    }
    std::cout << "step 4b (a level put into a new order) OK\n";

    // 5. Deleting Q1; its tracks stay.
    assert(w.deletePlaylist("Q1") == 1);
    assert(w.deletePlaylist("Q1") == 0);
    assert(same(describe(w), expected.at(5), 5));
    std::cout << "step 5 (deleting a playlist) OK\n";

    // 6. Deleting F1 takes F1A and its content.
    assert(w.deletePlaylist("F1") == 2);
    assert(same(describe(w), expected.at(6), 6));
    std::cout << "step 6 (deleting a folder with its playlist) OK\n";

    // 7. Removing an entry numbers the rest from 1 again.
    assert(w.removeFromPlaylist(LongName, file("Tone Artist 02", "Tone Album 03", "a07.mp3")));
    {
        const auto lines = describe(w);
        assert(lines.size() == 1 && lines[0] == LongName + "\t0\t0\t6,8");
    }
    std::cout << "step 7 (a removal leaves no gap) OK\n";

    // 8. Two playlists spelling "G/Twin" (the folder G's "Twin" and a
    //    top-level title, #324): by the path neither is touched; by its id
    //    one loses the track and the other keeps it (#392).
    {
        const std::string track = file("Tone Artist 02", "Tone Album 03", "a07.mp3");
        w.createPlaylist("", "G", true);
        w.createPlaylist("G", "Twin", false);
        const std::int64_t title = w.createPlaylistUnder(0, "G/Twin", false);
        std::int64_t inFolder = 0;
        std::int64_t folder = 0;
        for (const auto &n : w.playlistTree()) {
            folder = n.name == "G" && n.isFolder ? n.id : folder;
        }
        for (const auto &n : w.playlistTree()) {
            inFolder = n.name == "Twin" && n.parentId == folder ? n.id : inFolder;
        }
        assert(inFolder != 0 && title != 0);
        assert(w.addToPlaylistById(inFolder, track) && w.addToPlaylistById(title, track));
        bool refused = false;
        try {
            (void)w.removeFromPlaylist("G/Twin", track);
        } catch (const std::runtime_error &) {
            refused = true;
        }
        assert(refused && "two playlists spell the path: neither by the path");
        assert(w.removeFromPlaylistById(inFolder, track));
        assert(w.playlistContentById(inFolder).empty() && w.playlistContentById(title).size() == 1);
        assert(!w.removeFromPlaylistById(inFolder, track) && "already gone");
    }
    std::cout << "step 8 (a removal by id between two of one path) OK\n";

    // 9. A track deleted from the library leaves no gap in any playlist it
    //    was in, and every other entry in its order.
    {
        const std::string a01 = file("Tone Artist 01", "Tone Album 01", "a01.mp3");
        const std::string a02 = file("Tone Artist 02", "Tone Album 02", "a02.mp3");
        const std::string a03 = file("Tone Artist 03", "Tone Album 03", "a03.mp3");
        const std::int64_t first = w.createPlaylist("", "First", false);
        const std::int64_t second = w.createPlaylist("", "Second", false);
        for (const auto &f : {a01, a02, a03}) {
            assert(w.addToPlaylistById(first, f));
        }
        for (const auto &f : {a02, a03, a01}) {
            assert(w.addToPlaylistById(second, f));
        }
        const auto before = w.playlistContentById(first);
        assert(before.size() == 3);
        const std::int64_t id1 = before[0].first;
        const std::int64_t id2 = before[1].first;
        const std::int64_t id3 = before[2].first;
        w.removeTracksByContentIds({id2});
        using Rows = std::vector<std::pair<int64_t, int64_t>>;
        assert((w.playlistContentById(first) == Rows{{id1, 1}, {id3, 2}}));
        assert((w.playlistContentById(second) == Rows{{id3, 1}, {id1, 2}}));
    }
    std::cout << "step 9 (a deleted track leaves no gap in its playlists) OK\n";

    // 10. Only the entries whose number changes are written: those behind
    //     the deleted track, and those of a playlist that had a gap and a
    //     number twice. A playlist without the track keeps what it has.
    {
        namespace ol = seabass::infrastructure::onelibrary;
        const std::string a01 = file("Tone Artist 01", "Tone Album 01", "a01.mp3");
        const std::string a03 = file("Tone Artist 03", "Tone Album 03", "a03.mp3");
        const std::string a07 = file("Tone Artist 02", "Tone Album 03", "a07.mp3");
        const std::string a08 = file("Tone Artist 03", "Tone Album 04", "a08.mp3");
        const std::int64_t whole = w.createPlaylist("", "Whole", false);
        const std::int64_t gaps = w.createPlaylist("", "Gaps", false);
        const std::int64_t without = w.createPlaylist("", "Without", false);
        for (const auto &f : {a01, a03, a07, a08}) {
            assert(w.addToPlaylistById(whole, f) && w.addToPlaylistById(gaps, f));
        }
        assert(w.addToPlaylistById(without, a01) && w.addToPlaylistById(without, a03));
        const auto ids = w.playlistContentById(whole);
        assert(ids.size() == 4);
        writer.reset();
        const std::string database = OneLibraryCueWriter::dbPathFor(seabass::pathToUtf8(stick / "PIONEER"));
        const auto onDatabase = [&](const std::vector<std::string> &statements, const std::string &question = "SELECT 0") {
            ol::SqlCipherLibrary lib;
            ol::SqlCipherDb db(lib, database, /*readOnly=*/false);
            db.exec(ol::oneLibraryKeyPragma(database));
            for (const std::string &statement : statements) {
                db.exec(statement);
            }
            ol::SqlCipherStatement ask(db, question);
            const bool answered = ask.step();
            assert(answered);
            (void)answered;
            return ask.columnInt64(0);
        };
        const auto number = [](std::int64_t playlist, std::int64_t content, int is) {
            return "UPDATE playlist_content SET sequenceNo = " + std::to_string(is) + " WHERE playlist_id = " + std::to_string(playlist)
                + " AND content_id = " + std::to_string(content);
        };
        onDatabase({number(gaps, ids[0].first, 2), number(gaps, ids[1].first, 2), number(gaps, ids[2].first, 7),
                    number(gaps, ids[3].first, 9), number(without, ids[0].first, 4), number(without, ids[1].first, 4),
                    "CREATE TABLE written (playlist INTEGER)",
                    "CREATE TRIGGER noteWritten AFTER UPDATE ON playlist_content BEGIN INSERT INTO written VALUES (new.playlist_id); END"});
        writer = std::make_unique<OneLibraryCueWriter>(seabass::pathToUtf8(stick / "PIONEER"));
        writer->removeTracksByContentIds({ids[2].first});
        using Rows = std::vector<std::pair<int64_t, int64_t>>;
        const Rows numbered{{ids[0].first, 1}, {ids[1].first, 2}, {ids[3].first, 3}};
        assert(writer->playlistContentById(whole) == numbered);
        assert(writer->playlistContentById(gaps) == numbered);
        assert((writer->playlistContentById(without) == Rows{{ids[0].first, 4}, {ids[1].first, 4}}));
        writer.reset();
        const auto written = [&](const std::string &where) {
            return onDatabase({}, "SELECT count(*) FROM written" + where);
        };
        assert(written(" WHERE playlist = " + std::to_string(whole)) == 1 && "the one behind the deleted track");
        assert(written(" WHERE playlist = " + std::to_string(gaps)) == 2 && "the first and the last, not the one at 2");
        assert(written("") == 3 && "and nothing else");
    }
    std::cout << "step 10 (only the numbers that change are written) OK\n";

    writer.reset();
    std::error_code ignored;
    fs::remove_all(stick, ignored);
    std::cout << "onelibrary_playlist_tree_test: all steps passed\n";
    return 0;
}
