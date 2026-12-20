// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// A "/" in a playlist or folder name (#317): rekordbox allows one, but
// OneLibraryCueWriter addressed playlists by a path joined with "/", and
// renamePlaylist built its read-back path with path.rfind('/'), which hits
// the slash inside the name, so the save failed its post-write
// verification ("Iranian Chillout /Iranian Chillout" is not there).
// Replayed on rekordbox's own starting exportLibrary.db with slash-named
// rows inserted as rekordbox itself writes them (the writer refuses to
// create such a name): rename, membership, create inside, and delete of a
// playlist named "A / B" at the top level and inside a folder, and the
// ambiguity two nodes spelling one path make.

#include <cassert>
#include <cstdint>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

#include "domain/playlist_path.hpp"
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "infrastructure/onelibrary/onelibrary_key.hpp"
#include "infrastructure/onelibrary/sqlcipher_dyn.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "scratch_path.hpp"

namespace fs = std::filesystem;
using seabass::domain::PlaylistPath;
using seabass::infrastructure::onelibrary::OneLibraryCueWriter;
using seabass::infrastructure::onelibrary::SqlCipherDb;
using seabass::infrastructure::onelibrary::SqlCipherLibrary;

namespace
{

// One statement on the stick copy's exportLibrary.db, opened before the
// writer is constructed (a write through a second connection would trip
// the writer's staleness guard).
void execOn(const std::string &pioneerRoot, const std::string &sql)
{
    const std::string db = OneLibraryCueWriter::dbPathFor(pioneerRoot);
    SqlCipherLibrary lib;
    SqlCipherDb conn(lib, db, /*readOnly=*/false);
    conn.exec(seabass::infrastructure::onelibrary::oneLibraryKeyPragma(db));
    conn.exec(sql);
}

const OneLibraryCueWriter::PlaylistNode *nodeWithId(const std::vector<OneLibraryCueWriter::PlaylistNode> &tree,
                                                     int64_t id)
{
    for (const auto &n : tree) {
        if (n.id == id) {
            return &n;
        }
    }
    return nullptr;
}

}  // namespace

int main(int argc, char **argv)
{
    if (argc < 2) {
        std::cerr << "usage: onelibrary_slash_name_playlists_test <tests/fixtures/onelibrary_playlist_tree>\n";
        return 2;
    }
    const fs::path ref = seabass::pathFromUtf8(argv[1]);
    const fs::path stick = seabass::testing::scratchRoot() / "seabass_onelibrary_slash_name_playlists_test";
    fs::remove_all(stick);
    // A copy first: SQLite rewrites -wal and -shm beside whatever it opens.
    fs::create_directories(stick / "PIONEER" / "rekordbox");
    for (const char *name : {"exportLibrary.db", "exportLibrary.db-wal"}) {
        fs::copy_file(ref / "0-base" / "PIONEER" / "rekordbox" / name, stick / "PIONEER" / "rekordbox" / name);
    }
    const std::string pioneer = seabass::pathToUtf8(stick / "PIONEER");
    const auto file = [&](const char *artist, const char *album, const char *name) {
        return seabass::pathToUtf8(stick / "Contents" / artist / album / name);
    };
    const std::string a01 = file("Tone Artist 01", "Tone Album 01", "a01.mp3");

    // Playlists and folders as rekordbox writes them when a name holds a
    // "/": "A / B" at the top level and inside the folder "F", a folder
    // "X / Y", and the ambiguous pair "C / D" at the top level with " D"
    // inside the folder "C ", which spell the same path.
    execOn(pioneer,
           "INSERT INTO playlist (playlist_id, sequenceNo, name, image_id, attribute, playlist_id_parent) VALUES "
           "(1, 0, 'A / B', NULL, 0, 0), "
           "(2, 1, 'F', NULL, 1, 0), "
           "(3, 0, 'A / B', NULL, 0, 2), "
           "(4, 2, 'X / Y', NULL, 1, 0), "
           "(5, 3, 'C / D', NULL, 0, 0), "
           "(6, 4, 'C ', NULL, 1, 0), "
           "(7, 0, ' D', NULL, 0, 6), "
           "(8, 5, 'Twin', NULL, 0, 0), "
           "(9, 6, 'Twin', NULL, 0, 0)");

    // Held by pointer so it can be closed before the scratch stick is
    // removed: Windows will not delete a database something has open.
    auto writer = std::make_unique<OneLibraryCueWriter>(pioneer);
    OneLibraryCueWriter &w = *writer;

    // The spelled-path ambiguity is visible to the caller that refuses to
    // edit by path when more than one node spells it.
    assert(w.playlistCountAtPath("A / B") == 1);
    assert(w.playlistCountAtPath("F/A / B") == 1);
    assert(w.playlistCountAtPath("C / D") == 2);
    std::cout << "the ambiguous spelling is counted as two playlists OK\n";

    // Membership in a slash-named playlist, at the top level and in a folder.
    assert(w.addToPlaylist("A / B", a01));
    assert(w.playlistContent("A / B").size() == 1);
    assert(w.addToPlaylist("F/A / B", a01));
    assert(w.removeFromPlaylist("A / B", a01));
    assert(w.playlistContent("A / B").empty());
    assert(!w.removeFromPlaylist("A / B", a01));
    std::cout << "membership in slash-named playlists OK\n";

    // 1. Renaming the top-level "A / B": the read-back must find the row by
    // its id, not by a path cut at the last '/', which here is inside the
    // name.
    assert(w.renamePlaylist("A / B", "Renamed"));
    {
        const auto tree = w.playlistTree();
        const auto *n = nodeWithId(tree, 1);
        assert(n && n->name == "Renamed" && n->parentId == 0);
        assert(w.playlistCountAtPath("Renamed") == 1);
        assert(w.playlistCountAtPath("A / B") == 0);
    }
    std::cout << "renaming a top-level playlist whose name holds a '/' OK\n";

    // 2. Renaming the one inside the folder: "F/A / B" to "F/Inside".
    assert(w.renamePlaylist("F/A / B", "Inside"));
    {
        const auto tree = w.playlistTree();
        const auto *n = nodeWithId(tree, 3);
        assert(n && n->name == "Inside" && n->parentId == 2);
        assert(w.playlistCountAtPath("F/Inside") == 1);
        assert(w.playlistCountAtPath("F/A / B") == 0);
    }
    std::cout << "renaming a playlist inside a folder, its name holding a '/' OK\n";

    // 3. Creating inside a folder whose name holds a "/".
    const int64_t child = w.createPlaylist("X / Y", "Child", false);
    {
        const auto tree = w.playlistTree();
        const auto *n = nodeWithId(tree, child);
        assert(n && n->name == "Child" && n->parentId == 4);
        assert(w.playlistCountAtPath("X / Y/Child") == 1);
    }
    std::cout << "creating inside a folder whose name holds a '/' OK\n";

    // 4. Deleting "C / D": two nodes spell it (ids 5 and 7), so which one
    // is meant is not known: the writer refuses and deletes neither.
    {
        bool refused = false;
        try {
            w.deletePlaylist("C / D");
        } catch (const std::runtime_error &) {
            refused = true;
        }
        assert(refused);
        const auto tree = w.playlistTree();
        assert(nodeWithId(tree, 5) != nullptr);
        assert(nodeWithId(tree, 7) != nullptr);
    }
    assert(w.playlistCountAtPath("C / D") == 2);
    std::cout << "deleting by a path two playlists spell is refused, neither deleted OK\n";

    // 4b. Adding to or removing from "C / D" is refused the same way, and
    // neither of the two playlists gains or loses a row (#325).
    {
        for (const bool adding : {true, false}) {
            bool refused = false;
            try {
                adding ? w.addToPlaylist("C / D", a01) : w.removeFromPlaylist("C / D", a01);
            } catch (const std::runtime_error &) {
                refused = true;
            }
            assert(refused);
        }
        assert(w.playlistContent("C / D").empty());
    }
    std::cout << "adding to a path two playlists spell is refused, neither changed OK\n";

    // 5. Deleting the playlist inside the folder.
    assert(w.deletePlaylist("F/Inside") == 1);
    {
        const auto tree = w.playlistTree();
        assert(nodeWithId(tree, 3) == nullptr);
    }
    std::cout << "deleting a playlist inside a folder OK\n";

    // 6. A rename to a name that holds a "/" stays refused, and changes
    // nothing: the spelled path cannot tell that name from a folder path.
    {
        bool refused = false;
        try {
            w.renamePlaylist("Renamed", "E / F");
        } catch (const std::invalid_argument &) {
            refused = true;
        }
        assert(refused);
        const auto tree = w.playlistTree();
        const auto *n = nodeWithId(tree, 1);
        assert(n && n->name == "Renamed");
    }
    std::cout << "a rename to a name holding a '/' stays refused OK\n";

    // 6b. A rename by a path two nodes spell ("C / D" at the top and " D"
    // in the folder "C ") is refused, naming both, and renames neither:
    // it used to rename the one with the lowest id.
    {
        std::string what;
        try {
            w.renamePlaylist("C / D", "Other");
        } catch (const std::runtime_error &e) {
            what = e.what();
        }
        assert(!what.empty() && "refused");
        assert(what.find("\"C / D\" at the top level") != std::string::npos);
        assert(what.find("\" D\" in \"C \"") != std::string::npos);
        const auto tree = w.playlistTree();
        const auto *top = nodeWithId(tree, 5);
        const auto *inner = nodeWithId(tree, 7);
        assert(top && top->name == "C / D" && inner && inner->name == " D");
    }
    std::cout << "a rename by a path two playlists spell is refused, naming both, neither renamed OK\n";

    // 7. The default guard stays (#347): createPlaylist by a parent path
    // refuses a title holding a "/", and nothing is made; only
    // createPlaylistUnder, which finds the parent by its id, takes one.
    {
        const auto before = w.playlistTree().size();
        bool refused = false;
        try {
            w.createPlaylist("", "a/b", false);
        } catch (const std::invalid_argument &) {
            refused = true;
        }
        assert(refused);
        assert(w.playlistTree().size() == before);
        const int64_t whole = w.createPlaylistUnder(0, "a/b", false);
        const auto tree = w.playlistTree();
        const auto *n = nodeWithId(tree, whole);
        assert(n && n->name == "a/b" && n->parentId == 0);
    }
    std::cout << "createPlaylist by path refuses a '/', createPlaylistUnder takes it OK\n";

    // 8. Addressed by titles (#324), a title may hold a "/": "AC/DC" at the
    // top level and inside the folder "AC", beside "DC" in that folder,
    // which the joined path "AC/DC" would also spell. Each create, rename
    // to and rename from changes only the node its titles address.
    {
        const auto at = [](std::vector<std::string> titles) { return *PlaylistPath::of(std::move(titles)); };
        const int64_t folder = w.createPlaylist(at({"AC"}), true);
        const int64_t dc = w.createPlaylist(at({"AC", "DC"}), false);
        const int64_t top = w.createPlaylist(at({"AC/DC"}), false);
        const int64_t inside = w.createPlaylist(at({"AC", "AC/DC"}), false);
        const auto check = [&](int64_t id, int64_t parent, const std::string &name) {
            const auto tree = w.playlistTree();
            const auto *n = nodeWithId(tree, id);
            assert(n && n->parentId == parent && n->name == name);
        };
        check(folder, 0, "AC");
        check(dc, folder, "DC");
        check(top, 0, "AC/DC");
        check(inside, folder, "AC/DC");

        assert(w.renamePlaylist(at({"AC/DC"}), "Back/In Black"));
        check(top, 0, "Back/In Black");
        check(inside, folder, "AC/DC");
        check(dc, folder, "DC");
        assert(w.renamePlaylist(at({"Back/In Black"}), "AC/DC"));
        check(top, 0, "AC/DC");

        assert(w.renamePlaylist(at({"AC", "AC/DC"}), "Inside"));
        check(inside, folder, "Inside");
        check(top, 0, "AC/DC");
        check(dc, folder, "DC");
        assert(w.renamePlaylist(at({"AC", "DC"}), "D/C"));
        check(dc, folder, "D/C");
        check(inside, folder, "Inside");

        // A name the level has already is refused, and nothing changes.
        bool refused = false;
        try {
            w.renamePlaylist(at({"AC", "D/C"}), "Inside");
        } catch (const std::invalid_argument &) {
            refused = true;
        }
        assert(refused);
        check(dc, folder, "D/C");

        // The joined path two nodes spell is one node by its titles.
        assert(w.renamePlaylist(at({"C / D"}), "Top C D"));
        check(5, 0, "Top C D");
        check(7, 6, " D");

        // Two nodes of one title at one level: which is meant is not
        // known, so the writer refuses and renames neither.
        refused = false;
        try {
            w.renamePlaylist(at({"Twin"}), "One");
        } catch (const std::invalid_argument &) {
            refused = true;
        }
        assert(refused);
        check(8, 0, "Twin");
        check(9, 0, "Twin");

        // A path that is not there, and a folder that is not there.
        refused = false;
        try {
            w.renamePlaylist(at({"AC", "Nothing"}), "Something");
        } catch (const std::runtime_error &) {
            refused = true;
        }
        assert(refused);
        const auto before = w.playlistTree().size();
        refused = false;
        try {
            w.createPlaylist(at({"No Folder", "AC/DC"}), false);
        } catch (const std::invalid_argument &) {
            refused = true;
        }
        assert(refused);
        assert(w.playlistTree().size() == before);
    }
    std::cout << "create and rename by titles, a title holding a '/', only the one addressed changes OK\n";

    writer.reset();
    std::error_code ignored;
    fs::remove_all(stick, ignored);
    std::cout << "onelibrary_slash_name_playlists_test: all steps passed\n";
    return 0;
}
