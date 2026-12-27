// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include <cassert>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <string>
#include <vector>

#include "domain/track.hpp"
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "infrastructure/onelibrary/onelibrary_key.hpp"
#include "infrastructure/onelibrary/sqlcipher_dyn.hpp"
#include "infrastructure/paths/utf8_path.hpp"

#include "scratch_path.hpp"

using namespace seabass::infrastructure::onelibrary;
using namespace seabass::domain;
using seabass::pathFromUtf8;
using seabass::pathToUtf8;
namespace fs = std::filesystem;

namespace
{

// Builds a minimal-but-real exportLibrary.db fixture: SQLCipher-encrypted
// with the real, derived, universal OneLibrary key, containing just
// enough schema (content, cue, hotCueBankList_cue) for OneLibraryCueWriter
// to operate on. Column names/types match a real stick's `.schema` output
// exactly (captured during development, see docs/onelibrary-format.md),
// trimmed to what these tests exercise.
void createFixture(const fs::path &pioneerRoot)
{
    fs::create_directories(pioneerRoot / "rekordbox");
    std::string dbPath = OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneerRoot));

    std::string key = deriveOneLibraryKey();
    SqlCipherLibrary lib;
    SqlCipherDb db(lib, dbPath, /*readOnly=*/false);
    db.exec("PRAGMA key = '" + key + "';");
    db.exec(
        "CREATE TABLE content(content_id integer primary key, title varchar, path varchar, "
        "bpmx100 integer, key_id integer, image_id integer);");
    db.exec(
        "CREATE TABLE cue(cue_id integer primary key, content_id integer, kind integer, "
        "colorTableIndex integer, cueComment varchar, isActiveLoop integer, inUsec integer, "
        "outUsec integer);");
    db.exec("CREATE TABLE hotCueBankList_cue(hotCueBankList_id integer, cue_id integer, sequenceNo integer);");
    db.exec("CREATE TABLE playlist_content(content_id integer, playlist_id integer, sequenceNo integer);");
    db.exec("CREATE TABLE playlist(playlist_id integer primary key, name varchar, playlist_id_parent integer);");
    db.exec("INSERT INTO content (content_id, title, path) VALUES (1, 'Test Track', '/Contents/Test Track.mp3');");
}

std::vector<CuePoint> sampleCues()
{
    CuePoint hot1{CuePoint::Kind::Hot, 1, 1000.0, "#FF0000", "drop"};
    CuePoint hot2{CuePoint::Kind::Hot, 2, 5500.5, "#00FF00", ""};
    CuePoint mem{CuePoint::Kind::Memory, 0, 12345.0, "#0000FF", "breakdown"};
    return {hot1, hot2, mem};
}

// Fresh empty scratch dir with a fixture in it, ready for one test case.
fs::path freshScratch()
{
    fs::path scratch = seabass::testing::scratchRoot() / "seabass_onelibrary_test";
    std::error_code ec;
    fs::remove_all(scratch, ec);
    fs::create_directories(scratch);
    return scratch;
}

// Raw byte-level read of the database file, used by case 15 to establish
// that its external modification really did change the file's contents
// even though size and mtime both stayed put -- i.e. that the only signal
// left for the staleness guard is the bytes themselves.
std::string readWholeFile(const fs::path &path)
{
    std::ifstream in(path, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

}  // namespace

int main()
{
    // Case 1: write cues, read them back through an entirely independent
    // second connection (not the writer's own success return), proves
    // a real round-trip, not just "the write call didn't throw".
    {
        fs::path scratch = freshScratch();
        fs::path pioneerRoot = scratch / "PIONEER";
        createFixture(pioneerRoot);
        assert(OneLibraryCueWriter::existsFor(pathToUtf8(pioneerRoot)));

        OneLibraryCueWriter writer(pathToUtf8(pioneerRoot));
        std::string filePath = pathToUtf8(scratch / "Contents" / "Test Track.mp3");
        writer.writeCuesForPath(filePath, sampleCues());

        std::string key = deriveOneLibraryKey();
        SqlCipherLibrary lib;
        SqlCipherDb db(lib, OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneerRoot)), /*readOnly=*/true);
        db.exec("PRAGMA key = '" + key + "';");

        SqlCipherStatement countStmt(db, "SELECT count(*) FROM cue WHERE content_id = 1");
        countStmt.step();
        assert(countStmt.columnInt64(0) == 3);

        SqlCipherStatement hotStmt(
            db, "SELECT inUsec, cueComment FROM cue WHERE content_id = 1 AND kind = 1");
        assert(hotStmt.step());
        assert(hotStmt.columnInt64(0) == 1000000);  // 1000.0ms -> 1,000,000us
        assert(hotStmt.columnText(1) == "drop");

        SqlCipherStatement memStmt(db, "SELECT inUsec FROM cue WHERE content_id = 1 AND kind = 0");
        assert(memStmt.step());
        assert(memStmt.columnInt64(0) == 12345000);  // 12345.0ms -> 12,345,000us

        std::cout << "case 1 (round-trip write/read via an independent reader) OK\n";
    }

    // Case 2: the staleness guard refuses a write if the file changed
    // since this writer was constructed (simulating another process/
    // connection touching it in between).
    {
        fs::path scratch = freshScratch();
        fs::path pioneerRoot = scratch / "PIONEER";
        createFixture(pioneerRoot);
        OneLibraryCueWriter writer(pathToUtf8(pioneerRoot));

        {
            std::string key = deriveOneLibraryKey();
            SqlCipherLibrary lib;
            SqlCipherDb db(lib, OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneerRoot)), /*readOnly=*/false);
            db.exec("PRAGMA key = '" + key + "';");
            db.exec("INSERT INTO content (content_id, title, path) VALUES (2, 'Other', '/Contents/Other.mp3');");
        }

        bool threw = false;
        try {
            writer.writeCuesForPath(pathToUtf8(scratch / "Contents" / "Test Track.mp3"), sampleCues());
        } catch (const std::exception &) {
            threw = true;
        }
        assert(threw);
        std::cout << "case 2 (staleness guard refuses a write after external modification) OK\n";
    }

    // Case 3: writing cues for a path with no matching content.path row
    // fails cleanly, and doesn't corrupt/touch anything else.
    {
        fs::path scratch = freshScratch();
        fs::path pioneerRoot = scratch / "PIONEER";
        createFixture(pioneerRoot);
        OneLibraryCueWriter writer(pathToUtf8(pioneerRoot));

        bool threw = false;
        try {
            writer.writeCuesForPath(pathToUtf8(scratch / "Contents" / "Nonexistent.mp3"), sampleCues());
        } catch (const std::exception &) {
            threw = true;
        }
        assert(threw);

        std::string key = deriveOneLibraryKey();
        SqlCipherLibrary lib;
        SqlCipherDb db(lib, OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneerRoot)), /*readOnly=*/true);
        db.exec("PRAGMA key = '" + key + "';");
        SqlCipherStatement contentCount(db, "SELECT count(*) FROM content");
        contentCount.step();
        assert(contentCount.columnInt64(0) == 1);
        SqlCipherStatement cueCount(db, "SELECT count(*) FROM cue");
        cueCount.step();
        assert(cueCount.columnInt64(0) == 0);

        std::cout << "case 3 (write to unknown path fails cleanly, nothing corrupted) OK\n";
    }

    // Case 4: re-writing cues onto the same track replaces the whole set
    // (matching application::CueWriter's "pass the complete list" contract),
    // rather than appending to the previous write.
    {
        fs::path scratch = freshScratch();
        fs::path pioneerRoot = scratch / "PIONEER";
        createFixture(pioneerRoot);
        std::string filePath = pathToUtf8(scratch / "Contents" / "Test Track.mp3");

        {
            OneLibraryCueWriter writer(pathToUtf8(pioneerRoot));
            writer.writeCuesForPath(filePath, sampleCues());
        }
        {
            OneLibraryCueWriter writer(pathToUtf8(pioneerRoot));
            std::vector<CuePoint> single = {CuePoint{CuePoint::Kind::Hot, 3, 2000.0, "#FFFFFF", "only one now"}};
            writer.writeCuesForPath(filePath, single);
        }

        std::string key = deriveOneLibraryKey();
        SqlCipherLibrary lib;
        SqlCipherDb db(lib, OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneerRoot)), /*readOnly=*/true);
        db.exec("PRAGMA key = '" + key + "';");
        SqlCipherStatement countStmt(db, "SELECT count(*) FROM cue WHERE content_id = 1");
        countStmt.step();
        assert(countStmt.columnInt64(0) == 1);

        std::cout << "case 4 (re-write replaces the whole cue set, not appends) OK\n";
    }

    // Case 5: one writer instance, reused for several sequential
    // writeCuesForPath() calls across different tracks. The staleness
    // baseline must refresh after each successful write, or every call
    // after the first would spuriously refuse itself (see
    // onelibrary_cue_writer.cpp's refresh at the end of
    // writeCuesForPath()). Matches how a save uses this class: one writer
    // per database for the whole save (sharedOneLibraryWriter), one write
    // per staged item.
    {
        fs::path scratch = freshScratch();
        fs::path pioneerRoot = scratch / "PIONEER";
        createFixture(pioneerRoot);
        {
            std::string key = deriveOneLibraryKey();
            SqlCipherLibrary lib;
            SqlCipherDb db(lib, OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneerRoot)), /*readOnly=*/false);
            db.exec("PRAGMA key = '" + key + "';");
            db.exec("INSERT INTO content (content_id, title, path) VALUES (2, 'Second Track', '/Contents/Second Track.mp3');");
        }

        OneLibraryCueWriter writer(pathToUtf8(pioneerRoot));
        writer.writeCuesForPath(pathToUtf8(scratch / "Contents" / "Test Track.mp3"), sampleCues());
        // Would previously throw here (stale baseline from before the
        // first write above) if the baseline weren't refreshed.
        writer.writeCuesForPath(pathToUtf8(scratch / "Contents" / "Second Track.mp3"), sampleCues());

        std::string key = deriveOneLibraryKey();
        SqlCipherLibrary lib;
        SqlCipherDb db(lib, OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneerRoot)), /*readOnly=*/true);
        db.exec("PRAGMA key = '" + key + "';");
        SqlCipherStatement c1(db, "SELECT count(*) FROM cue WHERE content_id = 1");
        c1.step();
        assert(c1.columnInt64(0) == 3);
        SqlCipherStatement c2(db, "SELECT count(*) FROM cue WHERE content_id = 2");
        c2.step();
        assert(c2.columnInt64(0) == 3);

        std::cout << "case 5 (one writer reused across sequential writes to different tracks) OK\n";
    }

    // Case 6: removeTrackByPath() deletes the content row and every
    // dependent row (cue, hotCueBankList_cue, playlist_content). No FK/
    // cascade enforcement exists in this schema (see
    // docs/onelibrary-format.md), so this is exactly the risk a blind
    // single-table DELETE would miss.
    {
        fs::path scratch = freshScratch();
        fs::path pioneerRoot = scratch / "PIONEER";
        createFixture(pioneerRoot);
        std::string filePath = pathToUtf8(scratch / "Contents" / "Test Track.mp3");

        {
            OneLibraryCueWriter writer(pathToUtf8(pioneerRoot));
            writer.writeCuesForPath(filePath, sampleCues());
        }
        {
            std::string key = deriveOneLibraryKey();
            SqlCipherLibrary lib;
            SqlCipherDb db(lib, OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneerRoot)), /*readOnly=*/false);
            db.exec("PRAGMA key = '" + key + "';");
            db.exec("INSERT INTO playlist_content (content_id, playlist_id, sequenceNo) VALUES (1, 99, 0);");
        }

        {
            OneLibraryCueWriter writer(pathToUtf8(pioneerRoot));
            writer.removeTrackByPath(filePath);
        }

        std::string key = deriveOneLibraryKey();
        SqlCipherLibrary lib;
        SqlCipherDb db(lib, OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneerRoot)), /*readOnly=*/true);
        db.exec("PRAGMA key = '" + key + "';");

        SqlCipherStatement contentCount(db, "SELECT count(*) FROM content WHERE content_id = 1");
        contentCount.step();
        assert(contentCount.columnInt64(0) == 0);
        SqlCipherStatement cueCount(db, "SELECT count(*) FROM cue WHERE content_id = 1");
        cueCount.step();
        assert(cueCount.columnInt64(0) == 0);
        SqlCipherStatement playlistCount(db, "SELECT count(*) FROM playlist_content WHERE content_id = 1");
        playlistCount.step();
        assert(playlistCount.columnInt64(0) == 0);
        // hotCueBankList_cue has no content_id column of its own. It's
        // only reachable via cue_id, which is exactly why the DELETE
        // must run before (not after) the cue rows it depends on are
        // gone. Confirm no bank rows reference cue_ids that no longer
        // exist in cue at all (a real orphan, since cue is now empty).
        SqlCipherStatement bankCount(db, "SELECT count(*) FROM hotCueBankList_cue");
        bankCount.step();
        assert(bankCount.columnInt64(0) == 0);

        std::cout << "case 6 (removeTrackByPath deletes content + every dependent row) OK\n";
    }

    // Case 7: removing a path with no matching content.path row fails
    // cleanly, same "nothing corrupted" contract as writeCuesForPath()'s
    // own unknown-path case.
    {
        fs::path scratch = freshScratch();
        fs::path pioneerRoot = scratch / "PIONEER";
        createFixture(pioneerRoot);
        OneLibraryCueWriter writer(pathToUtf8(pioneerRoot));

        bool threw = false;
        try {
            writer.removeTrackByPath(pathToUtf8(scratch / "Contents" / "Nonexistent.mp3"));
        } catch (const std::exception &) {
            threw = true;
        }
        assert(threw);

        std::string key = deriveOneLibraryKey();
        SqlCipherLibrary lib;
        SqlCipherDb db(lib, OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneerRoot)), /*readOnly=*/true);
        db.exec("PRAGMA key = '" + key + "';");
        SqlCipherStatement contentCount(db, "SELECT count(*) FROM content");
        contentCount.step();
        assert(contentCount.columnInt64(0) == 1);

        std::cout << "case 7 (removeTrackByPath on an unknown path fails cleanly) OK\n";
    }

    // Case 8: the staleness guard applies to removeTrackByPath() too -
    // refuses if the file changed since this writer was constructed.
    {
        fs::path scratch = freshScratch();
        fs::path pioneerRoot = scratch / "PIONEER";
        createFixture(pioneerRoot);
        OneLibraryCueWriter writer(pathToUtf8(pioneerRoot));

        {
            std::string key = deriveOneLibraryKey();
            SqlCipherLibrary lib;
            SqlCipherDb db(lib, OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneerRoot)), /*readOnly=*/false);
            db.exec("PRAGMA key = '" + key + "';");
            db.exec("INSERT INTO content (content_id, title, path) VALUES (2, 'Other', '/Contents/Other.mp3');");
        }

        bool threw = false;
        try {
            writer.removeTrackByPath(pathToUtf8(scratch / "Contents" / "Test Track.mp3"));
        } catch (const std::exception &) {
            threw = true;
        }
        assert(threw);
        std::cout << "case 8 (staleness guard refuses removeTrackByPath after external modification) OK\n";
    }

    // Case 9: the writer can be pointed at a relocated copy of the
    // database (e.g. a fast local scratch copy built to avoid slow
    // removable-media I/O) while content-path lookups still resolve
    // against the real stick root, passed explicitly. Regression test
    // for a real bug: sync's whole-file-replace path redirected this
    // writer at a scratch directory without this parameter, so every
    // content.path lookup was computed relative to the scratch
    // directory's own parent (e.g. /tmp) instead of the real stick,
    // silently failing every single write.
    {
        fs::path scratch = freshScratch();
        fs::path pioneerRoot = scratch / "PIONEER";
        createFixture(pioneerRoot);
        std::string realFilePath = pathToUtf8(scratch / "Contents" / "Test Track.mp3");

        fs::path relocated = seabass::testing::scratchRoot() / "seabass_onelibrary_relocated_test";
        std::error_code ec;
        fs::remove_all(relocated, ec);
        fs::create_directories(relocated / "rekordbox");
        fs::copy_file(pathFromUtf8(OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneerRoot))), relocated / "rekordbox" / "exportLibrary.db");

        // Without realStickRoot, this would derive the stick root as
        // relocated's own parent (seabass::testing::scratchRoot()) -- nothing
        // under there matches realFilePath, so the lookup would fail.
        // Passing it explicitly is what this test actually verifies.
        OneLibraryCueWriter writer(pathToUtf8(relocated), pathToUtf8(scratch));
        writer.writeCuesForPath(realFilePath, sampleCues());

        std::string key = deriveOneLibraryKey();
        SqlCipherLibrary lib;
        SqlCipherDb db(lib, OneLibraryCueWriter::dbPathFor(pathToUtf8(relocated)), /*readOnly=*/true);
        db.exec("PRAGMA key = '" + key + "';");
        SqlCipherStatement countStmt(db, "SELECT count(*) FROM cue WHERE content_id = 1");
        countStmt.step();
        assert(countStmt.columnInt64(0) == 3);

        fs::remove_all(relocated, ec);
        std::cout << "case 9 (writer against a relocated db resolves content paths via the real stick root) OK\n";
    }

    // Case 10: removeTrackByPathReplacingWith() moves the doomed row's
    // playlist membership onto the survivor instead of dropping it.
    // Regression test for a real bug: every OneLibrary-mirror call site
    // in this codebase used to call plain removeTrackByPath() even when
    // a survivor was in scope, silently losing playlist membership on
    // every duplicate-cleanup/consistency-repair operation that touched
    // OneLibrary.
    {
        fs::path scratch = freshScratch();
        fs::path pioneerRoot = scratch / "PIONEER";
        createFixture(pioneerRoot);
        std::string doomedPath = pathToUtf8(scratch / "Contents" / "Test Track.mp3");
        std::string survivorPath = pathToUtf8(scratch / "Contents" / "Survivor Track.mp3");

        {
            std::string key = deriveOneLibraryKey();
            SqlCipherLibrary lib;
            SqlCipherDb db(lib, OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneerRoot)), /*readOnly=*/false);
            db.exec("PRAGMA key = '" + key + "';");
            db.exec(
                "INSERT INTO content (content_id, title, path) VALUES (2, 'Survivor', "
                "'/Contents/Survivor Track.mp3');");
            // Doomed track (content_id 1, from createFixture) is in
            // playlist 99. Survivor isn't in any playlist yet.
            db.exec("INSERT INTO playlist_content (content_id, playlist_id, sequenceNo) VALUES (1, 99, 0);");
        }

        {
            OneLibraryCueWriter writer(pathToUtf8(pioneerRoot));
            writer.removeTrackByPathReplacingWith(doomedPath, survivorPath);
        }

        std::string key = deriveOneLibraryKey();
        SqlCipherLibrary lib;
        SqlCipherDb db(lib, OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneerRoot)), /*readOnly=*/true);
        db.exec("PRAGMA key = '" + key + "';");

        SqlCipherStatement doomedGone(db, "SELECT count(*) FROM content WHERE content_id = 1");
        doomedGone.step();
        assert(doomedGone.columnInt64(0) == 0);

        SqlCipherStatement survivorInPlaylist(db, "SELECT count(*) FROM playlist_content WHERE content_id = 2 AND playlist_id = 99");
        survivorInPlaylist.step();
        assert(survivorInPlaylist.columnInt64(0) == 1);

        SqlCipherStatement doomedPlaylistGone(db, "SELECT count(*) FROM playlist_content WHERE content_id = 1");
        doomedPlaylistGone.step();
        assert(doomedPlaylistGone.columnInt64(0) == 0);

        std::cout << "case 10 (removeTrackByPathReplacingWith reassigns playlist membership to the survivor) OK\n";
    }

    // Case 11: the dedup rule -- if the survivor is already in a
    // playlist the doomed track was also in, that membership is just
    // dropped, not duplicated into a second row for the same
    // (playlist, survivor) pair. Matches PdbRowWriter::
    // reassignPlaylistMemberships()'s own rule exactly.
    {
        fs::path scratch = freshScratch();
        fs::path pioneerRoot = scratch / "PIONEER";
        createFixture(pioneerRoot);
        std::string doomedPath = pathToUtf8(scratch / "Contents" / "Test Track.mp3");
        std::string survivorPath = pathToUtf8(scratch / "Contents" / "Survivor Track.mp3");

        {
            std::string key = deriveOneLibraryKey();
            SqlCipherLibrary lib;
            SqlCipherDb db(lib, OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneerRoot)), /*readOnly=*/false);
            db.exec("PRAGMA key = '" + key + "';");
            db.exec(
                "INSERT INTO content (content_id, title, path) VALUES (2, 'Survivor', "
                "'/Contents/Survivor Track.mp3');");
            // Both doomed (content_id 1) and survivor (content_id 2)
            // are already in playlist 99.
            db.exec("INSERT INTO playlist_content (content_id, playlist_id, sequenceNo) VALUES (1, 99, 0);");
            db.exec("INSERT INTO playlist_content (content_id, playlist_id, sequenceNo) VALUES (2, 99, 1);");
        }

        {
            OneLibraryCueWriter writer(pathToUtf8(pioneerRoot));
            writer.removeTrackByPathReplacingWith(doomedPath, survivorPath);
        }

        std::string key = deriveOneLibraryKey();
        SqlCipherLibrary lib;
        SqlCipherDb db(lib, OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneerRoot)), /*readOnly=*/true);
        db.exec("PRAGMA key = '" + key + "';");

        // Exactly one row for (playlist 99, survivor) -- not duplicated.
        SqlCipherStatement survivorInPlaylist(db, "SELECT count(*) FROM playlist_content WHERE content_id = 2 AND playlist_id = 99");
        survivorInPlaylist.step();
        assert(survivorInPlaylist.columnInt64(0) == 1);

        SqlCipherStatement doomedPlaylistGone(db, "SELECT count(*) FROM playlist_content WHERE content_id = 1");
        doomedPlaylistGone.step();
        assert(doomedPlaylistGone.columnInt64(0) == 0);

        std::cout << "case 11 (removeTrackByPathReplacingWith dedups a playlist the survivor is already in) OK\n";
    }

    // Case 12: propagateMissingFieldsForPath copies the donor's raw
    // bpmx100/key_id/image_id values directly onto the target row, read
    // back through an independent connection.
    {
        fs::path scratch = freshScratch();
        fs::path pioneerRoot = scratch / "PIONEER";
        createFixture(pioneerRoot);
        std::string donorPath = pathToUtf8(scratch / "Contents" / "Test Track.mp3");
        std::string targetPath = pathToUtf8(scratch / "Contents" / "Target Track.mp3");

        {
            std::string key = deriveOneLibraryKey();
            SqlCipherLibrary lib;
            SqlCipherDb db(lib, OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneerRoot)), /*readOnly=*/false);
            db.exec("PRAGMA key = '" + key + "';");
            // Donor (content_id 1, from createFixture) gets real values;
            // target (content_id 2) starts with none.
            db.exec("UPDATE content SET bpmx100 = 12800, key_id = 7, image_id = 42 WHERE content_id = 1;");
            db.exec(
                "INSERT INTO content (content_id, title, path) VALUES (2, 'Target', "
                "'/Contents/Target Track.mp3');");
        }

        {
            OneLibraryCueWriter writer(pathToUtf8(pioneerRoot));
            writer.propagateMissingFieldsForPath(donorPath, targetPath, /*copyBpm=*/true, /*copyKey=*/true,
                                                  /*copyArtwork=*/true);
        }

        std::string key = deriveOneLibraryKey();
        SqlCipherLibrary lib;
        SqlCipherDb db(lib, OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneerRoot)), /*readOnly=*/true);
        db.exec("PRAGMA key = '" + key + "';");

        SqlCipherStatement target(db, "SELECT bpmx100, key_id, image_id FROM content WHERE content_id = 2");
        assert(target.step());
        assert(target.columnInt64(0) == 12800);
        assert(target.columnInt64(1) == 7);
        assert(target.columnInt64(2) == 42);

        // Donor row itself is untouched.
        SqlCipherStatement donor(db, "SELECT bpmx100, key_id, image_id FROM content WHERE content_id = 1");
        assert(donor.step());
        assert(donor.columnInt64(0) == 12800);
        assert(donor.columnInt64(1) == 7);
        assert(donor.columnInt64(2) == 42);

        std::cout << "case 12 (propagateMissingFieldsForPath copies bpm/key/artwork from donor onto target) OK\n";
    }

    // Case 13: only one field flagged -- the others stay untouched
    // (NULL) on the target.
    {
        fs::path scratch = freshScratch();
        fs::path pioneerRoot = scratch / "PIONEER";
        createFixture(pioneerRoot);
        std::string donorPath = pathToUtf8(scratch / "Contents" / "Test Track.mp3");
        std::string targetPath = pathToUtf8(scratch / "Contents" / "Target Track.mp3");

        {
            std::string key = deriveOneLibraryKey();
            SqlCipherLibrary lib;
            SqlCipherDb db(lib, OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneerRoot)), /*readOnly=*/false);
            db.exec("PRAGMA key = '" + key + "';");
            db.exec("UPDATE content SET bpmx100 = 12800, key_id = 7, image_id = 42 WHERE content_id = 1;");
            db.exec(
                "INSERT INTO content (content_id, title, path) VALUES (2, 'Target', "
                "'/Contents/Target Track.mp3');");
        }

        {
            OneLibraryCueWriter writer(pathToUtf8(pioneerRoot));
            writer.propagateMissingFieldsForPath(donorPath, targetPath, /*copyBpm=*/false, /*copyKey=*/true,
                                                  /*copyArtwork=*/false);
        }

        std::string key = deriveOneLibraryKey();
        SqlCipherLibrary lib;
        SqlCipherDb db(lib, OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneerRoot)), /*readOnly=*/true);
        db.exec("PRAGMA key = '" + key + "';");

        SqlCipherStatement target(db, "SELECT bpmx100, key_id, image_id FROM content WHERE content_id = 2");
        assert(target.step());
        assert(target.columnIsNull(0));
        assert(target.columnInt64(1) == 7);
        assert(target.columnIsNull(2));

        std::cout << "case 13 (propagateMissingFieldsForPath: only the flagged field is copied) OK\n";
    }

    // Case 14: unknown donor or target path throws, never touches the db.
    {
        fs::path scratch = freshScratch();
        fs::path pioneerRoot = scratch / "PIONEER";
        createFixture(pioneerRoot);
        std::string donorPath = pathToUtf8(scratch / "Contents" / "Test Track.mp3");
        std::string missingPath = pathToUtf8(scratch / "Contents" / "Nonexistent.mp3");

        OneLibraryCueWriter writer(pathToUtf8(pioneerRoot));
        bool threw = false;
        try {
            writer.propagateMissingFieldsForPath(missingPath, donorPath, true, true, true);
        } catch (const std::exception &) {
            threw = true;
        }
        assert(threw);

        threw = false;
        try {
            writer.propagateMissingFieldsForPath(donorPath, missingPath, true, true, true);
        } catch (const std::exception &) {
            threw = true;
        }
        assert(threw);

        std::cout << "case 14 (propagateMissingFieldsForPath: unknown path throws) OK\n";
    }


    // Case 15: the staleness guard against a modification neither half of
    // its cheap size/mtime pre-filter can see -- the shape that defeated
    // both of the guard's earlier implementations.
    //
    // Cases 2 and 8 above already tamper externally, but they don't pin
    // down WHICH part of the guard did the catching: their INSERT bumps
    // the file's mtime, so a metadata-only guard passes them too. Verified
    // rather than assumed -- forcing checkNotStale()'s checksum comparison
    // to false and re-running left both of them still passing.
    //
    // So this case removes every signal except the file's actual bytes:
    //
    //   - The external write is a real SQLCipher UPDATE to a same-length
    //     value, so the page is rewritten in place and file_size() cannot
    //     move. It also leaves a VALID database behind, which matters --
    //     an earlier version of this case flipped a raw byte instead, and
    //     passed for entirely the wrong reason: the corrupted ciphertext
    //     made the writer throw on decryption, not on staleness. A test
    //     that throws for the wrong reason is worse than no test.
    //   - The mtime is then restored to its pre-tamper value, so the
    //     timestamp comparison is blind by construction rather than by
    //     luck. (On Windows it is often blind anyway: an in-process
    //     path-based fs::last_write_time() does not observe a write that
    //     just happened, since the directory entry only refreshes on
    //     handle close/reopen. Restoring it explicitly makes this case
    //     deterministic on every platform instead of relying on that.)
    //
    // Only reading the file's content can catch what's left, which is why
    // the assertion below checks the exception's MESSAGE rather than just
    // that something was thrown. An earlier guard here used
    // `PRAGMA data_version`, blind for its own reason: a per-connection
    // counter that only moves when that same connection observes another
    // connection's commit, so querying it on a freshly-opened connection
    // returns the same value forever.
    //
    // tests/pdb_row_writer_staleness_test.cpp covers the equivalent case
    // on the rekordbox side.
    {
        fs::path scratch = freshScratch();
        fs::path pioneerRoot = scratch / "PIONEER";
        createFixture(pioneerRoot);
        const fs::path dbPath = pathFromUtf8(OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneerRoot)));

        OneLibraryCueWriter writer(pathToUtf8(pioneerRoot));

        const auto originalMtime = fs::last_write_time(dbPath);
        const auto originalSize = fs::file_size(dbPath);
        const std::string originalBytes = readWholeFile(dbPath);

        // "Test Track" -> "Xest Track": same length, so the row and its
        // page keep their size and the file's length cannot change.
        {
            std::string key = deriveOneLibraryKey();
            SqlCipherLibrary lib;
            SqlCipherDb db(lib, pathToUtf8(dbPath), /*readOnly=*/false);
            db.exec("PRAGMA key = '" + key + "';");
            db.exec("UPDATE content SET title = 'Xest Track' WHERE content_id = 1;");
        }
        fs::last_write_time(dbPath, originalMtime);

        const std::string tamperedBytes = readWholeFile(dbPath);
        assert(fs::file_size(dbPath) == originalSize);            // size blind
        assert(fs::last_write_time(dbPath) == originalMtime);     // mtime blind
        assert(tamperedBytes != originalBytes);                   // content genuinely changed

        std::string message;
        try {
            writer.writeCuesForPath(pathToUtf8(scratch / "Contents" / "Test Track.mp3"), sampleCues());
        } catch (const std::exception &e) {
            message = e.what();
        }
        // Checking the message, not merely that something threw: the
        // database is still perfectly readable here, so the only correct
        // reason to refuse is staleness.
        assert(message.find("changed since this writer was opened") != std::string::npos);

        // And the refusal has to be real, not merely reported -- the
        // external change must still be on disk, not overwritten by
        // anything the writer decided to flush anyway.
        assert(readWholeFile(dbPath) == tamperedBytes);

        std::cout << "case 15 (staleness guard refuses an external same-length write with size and mtime unchanged) OK\n";
    }

    // A loop keeps its out point through a write (the reader's side is
    // covered in onelibrary_reader_test), and a cue that keeps its slot
    // and position keeps the colour index the stick had for it, even
    // though the domain model does not carry one.
    {
        fs::path scratch = freshScratch();
        const fs::path pioneerRoot = scratch / "PIONEER";
        createFixture(pioneerRoot);
        std::string filePath = pathToUtf8(scratch / "Contents" / "Test Track.mp3");
        CuePoint loop{CuePoint::Kind::Hot, 2, 1000.0, "#FF0000", "loop"};
        loop.isLoop = true;
        loop.loopEndMs = 3000.0;
        CuePoint point{CuePoint::Kind::Memory, 0, 7000.0, "", ""};
        {
            OneLibraryCueWriter writer(pathToUtf8(pioneerRoot));
            writer.writeCuesForPath(filePath, {loop, point});
        }
        {
            std::string key = deriveOneLibraryKey();
            SqlCipherLibrary lib;
            SqlCipherDb db(lib, OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneerRoot)), /*readOnly=*/false);
            db.exec("PRAGMA key = '" + key + "';");
            SqlCipherStatement check(db, "SELECT kind, isActiveLoop, inUsec, outUsec FROM cue ORDER BY kind");
            assert(check.step());
            assert(check.columnInt64(0) == 0 && check.columnInt64(1) == 0 && check.columnInt64(2) == check.columnInt64(3));
            assert(check.step());
            assert(check.columnInt64(0) == 2 && check.columnInt64(1) == 1 && check.columnInt64(2) == 1000000
                   && check.columnInt64(3) == 3000000);
            // The stick's own colour on the loop, as rekordbox would have set it.
            db.exec("UPDATE cue SET colorTableIndex = 5 WHERE kind = 2;");
        }
        {
            // The same cues written again (an unrelated save touching
            // this track): the loop's colour index survives.
            OneLibraryCueWriter writer(pathToUtf8(pioneerRoot));
            writer.writeCuesForPath(filePath, {loop, point});
            std::string key = deriveOneLibraryKey();
            SqlCipherLibrary lib;
            SqlCipherDb db(lib, OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneerRoot)), /*readOnly=*/true);
            db.exec("PRAGMA key = '" + key + "';");
            SqlCipherStatement check(db, "SELECT colorTableIndex FROM cue WHERE kind = 2");
            assert(check.step() && check.columnInt64(0) == 5);
        }
        std::cout << "case: loops round-trip and a kept cue keeps its colour index OK\n";
    }

    // Case: writePlayCountForPath sets djPlayCount, read back through an
    // independent connection rather than trusted from the write.
    {
        fs::path scratch = freshScratch();
        fs::path pioneerRoot = scratch / "PIONEER";
        createFixture(pioneerRoot);
        {
            SqlCipherLibrary lib;
            SqlCipherDb db(lib, OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneerRoot)), /*readOnly=*/false);
            db.exec("PRAGMA key = '" + deriveOneLibraryKey() + "';");
            // The real schema's column, which the minimal fixture leaves out.
            db.exec("ALTER TABLE content ADD COLUMN djPlayCount integer;");
            db.exec("UPDATE content SET djPlayCount = 3 WHERE content_id = 1;");
        }
        {
            OneLibraryCueWriter writer(pathToUtf8(pioneerRoot));
            writer.writePlayCountForPath(pathToUtf8(scratch / "Contents" / "Test Track.mp3"), 12);
        }
        SqlCipherLibrary lib;
        SqlCipherDb db(lib, OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneerRoot)), /*readOnly=*/true);
        db.exec("PRAGMA key = '" + deriveOneLibraryKey() + "';");
        SqlCipherStatement check(db, "SELECT djPlayCount FROM content WHERE content_id = 1");
        assert(check.step() && check.columnInt64(0) == 12);
        std::cout << "case: writePlayCountForPath sets djPlayCount OK\n";
    }

    // One file under two content rows, as a real exportLibrary.db has it
    // (193 files on RV2). Clean Up removed one of the doomed file's rows
    // and then failed its own verification, because that counted rows by
    // path: the doomed path still had one, the survivor's had two. The
    // removal had already been committed. By id, the named row goes and
    // nothing else does; by path, every row at the doomed path goes.
    {
        fs::path scratch = freshScratch();
        fs::path pioneerRoot = scratch / "PIONEER";
        createFixture(pioneerRoot);
        auto seed = [&]() {
            SqlCipherLibrary lib;
            SqlCipherDb db(lib, OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneerRoot)), /*readOnly=*/false);
            db.exec("PRAGMA key = '" + deriveOneLibraryKey() + "';");
            db.exec("DELETE FROM content; DELETE FROM playlist_content;");
            db.exec("INSERT INTO content (content_id, title, path) VALUES "
                    "(1, 'Doomed', '/Contents/Test Track.mp3'), (3, 'Doomed', '/Contents/Test Track.mp3'), "
                    "(2, 'Survivor', '/Contents/Survivor Track.mp3'), (4, 'Survivor', '/Contents/Survivor Track.mp3');");
            db.exec("INSERT INTO playlist_content (content_id, playlist_id, sequenceNo) VALUES (3, 99, 0);");
        };
        auto remaining = [&]() {
            SqlCipherLibrary lib;
            SqlCipherDb db(lib, OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneerRoot)), /*readOnly=*/true);
            db.exec("PRAGMA key = '" + deriveOneLibraryKey() + "';");
            std::vector<int64_t> ids;
            SqlCipherStatement rows(db, "SELECT content_id FROM content ORDER BY content_id");
            while (rows.step()) {
                ids.push_back(rows.columnInt64(0));
            }
            SqlCipherStatement moved(db, "SELECT count(*) FROM playlist_content WHERE content_id = 2 AND playlist_id = 99");
            moved.step();
            return std::make_pair(ids, moved.columnInt64(0));
        };

        seed();
        {
            OneLibraryCueWriter writer(pathToUtf8(pioneerRoot));
            writer.removeTrackByIdReplacingWith(3, 2);  // by path this threw "survivor content row missing"
        }
        auto [afterId, movedById] = remaining();
        assert((afterId == std::vector<int64_t>{1, 2, 4}));
        assert(movedById == 1);

        seed();
        {
            OneLibraryCueWriter writer(pathToUtf8(pioneerRoot));
            writer.removeTrackByPathReplacingWith(pathToUtf8(scratch / "Contents" / "Test Track.mp3"),
                                                  pathToUtf8(scratch / "Contents" / "Survivor Track.mp3"));
        }
        auto [afterPath, movedByPath] = remaining();
        assert((afterPath == std::vector<int64_t>{2, 4}));
        assert(movedByPath == 1);

        bool threw = false;
        try {
            OneLibraryCueWriter writer(pathToUtf8(pioneerRoot));
            writer.removeTrackByIdReplacingWith(2, 2);
        } catch (const std::exception &) {
            threw = true;
        }
        assert(threw);
        std::cout << "case: a file listed under two content rows is removed by id, and wholly by path OK\n";
    }

    // One file under two content rows, and every write by path. The reader
    // shows whichever row it meets, so each write has to reach both rows --
    // until this, only the first got it and the file's cues, rating, play
    // count and fields depended on which row was read. A donor listed twice
    // gives the value from whichever of its rows has one.
    {
        fs::path scratch = freshScratch();
        fs::path pioneerRoot = scratch / "PIONEER";
        createFixture(pioneerRoot);
        const std::string dbPath = OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneerRoot));
        {
            SqlCipherLibrary lib;
            SqlCipherDb db(lib, dbPath, /*readOnly=*/false);
            db.exec("PRAGMA key = '" + deriveOneLibraryKey() + "';");
            db.exec("ALTER TABLE content ADD COLUMN rating integer;");
            db.exec("ALTER TABLE content ADD COLUMN djComment varchar;");
            db.exec("ALTER TABLE content ADD COLUMN djPlayCount integer;");
            db.exec("INSERT INTO content (content_id, title, path) VALUES (5, 'Test Track', '/Contents/Test Track.mp3');");
            db.exec("INSERT INTO content (content_id, title, path, bpmx100) VALUES "
                    "(6, 'Donor', '/Contents/Donor.mp3', NULL), (7, 'Donor', '/Contents/Donor.mp3', 12800);");
        }
        const std::string track = pathToUtf8(scratch / "Contents" / "Test Track.mp3");
        const std::string donor = pathToUtf8(scratch / "Contents" / "Donor.mp3");
        auto value = [&](const std::string &sql) {
            SqlCipherLibrary lib;
            SqlCipherDb db(lib, dbPath, /*readOnly=*/true);
            db.exec("PRAGMA key = '" + deriveOneLibraryKey() + "';");
            SqlCipherStatement statement(db, sql);
            statement.step();
            return statement.columnInt64(0);
        };

        OneLibraryCueWriter writer(pathToUtf8(pioneerRoot));
        writer.writeCuesForPath(track, sampleCues());
        assert(value("SELECT count(*) FROM cue WHERE content_id = 1") == static_cast<int64_t>(sampleCues().size()));
        assert(value("SELECT count(*) FROM cue WHERE content_id = 5") == static_cast<int64_t>(sampleCues().size()));

        writer.writeAnnotationForPath(track, 4, std::string("keeper"));
        assert(value("SELECT count(*) FROM content WHERE rating = 4 AND djComment = 'keeper'") == 2);

        writer.writePlayCountForPath(track, 7);
        assert(value("SELECT count(*) FROM content WHERE djPlayCount = 7") == 2);

        writer.propagateMissingFieldsForPath(donor, track, /*copyBpm=*/true, /*copyKey=*/false, /*copyArtwork=*/false);
        assert(value("SELECT count(*) FROM content WHERE content_id IN (1, 5) AND bpmx100 = 12800") == 2);

        writer.removeTrackByPath(track);
        assert(value("SELECT count(*) FROM content WHERE path = '/Contents/Test Track.mp3'") == 0);
        assert(value("SELECT count(*) FROM cue") == 0);
        std::cout << "case: every write by path reaches each row listing the file OK\n";
    }

    // A content row whose path differs from the file's only in letter
    // case. SHAKEDOWN_8's exportLibrary.db lists
    // "/Contents/Akki (De)/Midnight/..." while the folder on the stick,
    // and in export.pdb and Engine, is "Contents/AKKI (DE)/Midnight/".
    // FAT32 and exFAT are case-insensitive, so both name one file, and the
    // writer must find the row the way the stick finds the file: a Clean
    // Up Stray Cues save stopped at 202 of 283 on "no content row" here.
    // A row in the exact spelling wins over one in another case, and two
    // rows in two other spellings are not guessed between.
    {
        fs::path scratch = freshScratch();
        fs::path pioneerRoot = scratch / "PIONEER";
        createFixture(pioneerRoot);
        const std::string dbPath = OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneerRoot));
        {
            SqlCipherLibrary lib;
            SqlCipherDb db(lib, dbPath, /*readOnly=*/false);
            db.exec("PRAGMA key = '" + deriveOneLibraryKey() + "';");
            db.exec("INSERT INTO content (content_id, title, path) VALUES "
                    "(17, 'Midnight', '/Contents/Akki (De)/Midnight/AKKI (DE) - Midnight.mp3'), "
                    "(20, 'Same', '/Contents/Same.mp3'), (21, 'Same', '/Contents/SAME.mp3'), "
                    "(30, 'Twice', '/Contents/Twice.mp3'), (31, 'Twice', '/Contents/TWICE.mp3'), "
                    "(40, 'Olmuhle', '/Contents/\xC3\x89mile/\xC3\x96lm\xC3\xBChle.mp3');");
        }
        auto value = [&](const std::string &sql) {
            SqlCipherLibrary lib;
            SqlCipherDb db(lib, dbPath, /*readOnly=*/true);
            db.exec("PRAGMA key = '" + deriveOneLibraryKey() + "';");
            SqlCipherStatement statement(db, sql);
            statement.step();
            return statement.columnInt64(0);
        };
        const int64_t cueCount = static_cast<int64_t>(sampleCues().size());

        const std::string akki = pathToUtf8(scratch / "Contents" / "AKKI (DE)" / "Midnight" / "AKKI (DE) - Midnight.mp3");
        OneLibraryCueWriter writer(pathToUtf8(pioneerRoot));
        writer.writeCuesForPath(akki, sampleCues());
        assert(writer.hasTrackAtPath(akki));
        assert(value("SELECT count(*) FROM cue WHERE content_id = 17") == cueCount);
        assert(writer.contentIdsForFile(akki) == std::vector<int64_t>{17});

        // Exact spelling first: only row 20, not its upper-case twin.
        writer.writeCuesForPath(pathToUtf8(scratch / "Contents" / "Same.mp3"), sampleCues());
        assert(value("SELECT count(*) FROM cue WHERE content_id = 20") == cueCount);
        assert(value("SELECT count(*) FROM cue WHERE content_id = 21") == 0);

        // Two other spellings: no guess, the row is missing as before.
        const std::string twice = pathToUtf8(scratch / "Contents" / "twice.mp3");
        assert(!writer.hasTrackAtPath(twice));
        bool refused = false;
        try {
            writer.writeCuesForPath(twice, sampleCues());
        } catch (const OneLibraryRowMissing &) {
            refused = true;
        }
        assert(refused);
        assert(value("SELECT count(*) FROM cue WHERE content_id IN (30, 31)") == 0);

        // exFAT folds case beyond ASCII too.
        // Through pathFromUtf8: a narrow literal appended to a path is read
        // in the ANSI code page on Windows, and asked for "Ã©MILE".
        const std::string olmuhle =
            pathToUtf8(scratch / "Contents" / pathFromUtf8("\xC3\xA9MILE") / pathFromUtf8("\xC3\xB6LM\xC3\x9CHLE.mp3"));
        assert(writer.hasTrackAtPath(olmuhle));
        writer.writeCuesForPath(olmuhle, sampleCues());
        assert(value("SELECT count(*) FROM cue WHERE content_id = 40") == cueCount);

        writer.removeTrackByPath(akki);
        assert(value("SELECT count(*) FROM content WHERE content_id = 17") == 0);
        assert(value("SELECT count(*) FROM cue WHERE content_id = 17") == 0);
        assert(!writer.hasTrackAtPath(akki));
        std::cout << "case: a content row is found whatever its letter case OK\n";
    }

    // Two files whose names differ only in how an accent is stored (#479),
    // and only the second is listed: asked about the first there is no row,
    // so its cues do not go to the other track.
    {
        fs::path scratch = freshScratch();
        fs::path pioneerRoot = scratch / "PIONEER";
        createFixture(pioneerRoot);
        const std::string dbPath = OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneerRoot));
        const std::string composed = "Caf\xC3\xA9.mp3";
        const std::string decomposed = "Cafe\xCC\x81.mp3";
        {
            SqlCipherLibrary lib;
            SqlCipherDb db(lib, dbPath, /*readOnly=*/false);
            db.exec("PRAGMA key = '" + deriveOneLibraryKey() + "';");
            db.exec("INSERT INTO content (content_id, title, path) VALUES (50, 'Other', '/Contents/" + decomposed + "');");
        }
        const auto cuesOfRow = [&] {
            SqlCipherLibrary lib;
            SqlCipherDb db(lib, dbPath, /*readOnly=*/true);
            db.exec("PRAGMA key = '" + deriveOneLibraryKey() + "';");
            SqlCipherStatement statement(db, "SELECT count(*) FROM cue WHERE content_id = 50");
            statement.step();
            return statement.columnInt64(0);
        };
        const fs::path asked = scratch / "Contents" / pathFromUtf8(composed);
        const fs::path listed = scratch / "Contents" / pathFromUtf8(decomposed);
        fs::create_directories(asked.parent_path());
        std::ofstream(asked, std::ios::binary) << "one";
        const bool oneFile = fs::exists(listed);  // a Mac's own disk: both names are this file
        OneLibraryCueWriter writer(pathToUtf8(pioneerRoot));
        assert(writer.contentIdsForFile(pathToUtf8(asked)) == std::vector<int64_t>{50} && "one file there: its row");
        if (!oneFile) {
            // One file that opens by both names, as on a FAT or exFAT stick:
            // here a hard link stands for that.
            std::error_code linkEc;
            fs::create_hard_link(asked, listed, linkEc);
            if (!linkEc) {
                assert(writer.contentIdsForFile(pathToUtf8(asked)) == std::vector<int64_t>{50} && "one file: its row");
                fs::remove(listed);
            }
            std::ofstream(listed, std::ios::binary) << "another";
            assert(!writer.hasTrackAtPath(pathToUtf8(asked)));
            assert(writer.whyNotMirrored().find("almost this name") != std::string::npos);
            bool refused = false;
            try {
                writer.writeCuesForPath(pathToUtf8(asked), sampleCues());
            } catch (const OneLibraryRowMissing &) {
                refused = true;
            }
            assert(refused && cuesOfRow() == 0);
            assert(writer.hasTrackAtPath(pathToUtf8(listed)) && "asked about itself it is found");
#ifndef _WIN32
            // One that cannot be looked at (a link to itself) may be another.
            fs::remove(asked);
            fs::create_symlink(asked.filename(), asked);
            assert(!writer.hasTrackAtPath(pathToUtf8(asked)));
#endif
        }
        writer.writeCuesForPath(pathToUtf8(listed), sampleCues());
        assert(cuesOfRow() == static_cast<int64_t>(sampleCues().size()));
        std::cout << "case: a row of another file with almost the same name is not taken OK\n";
    }

    // Issue #100: a cue comment that still carries rekordbox's trailing NUL
    // ("1.1Bars\0", from a metadata backup an older Seabass made) is stored
    // without it. Checked on the column's bytes: a C-string read of the
    // text would stop at the NUL and could not see it.
    {
        fs::path scratch = freshScratch();
        fs::path pioneerRoot = scratch / "PIONEER";
        createFixture(pioneerRoot);
        OneLibraryCueWriter writer(pathToUtf8(pioneerRoot));
        CuePoint padded{CuePoint::Kind::Hot, 1, 1000.0, "", std::string("1.1Bars\0", 8)};
        writer.writeCuesForPath(pathToUtf8(scratch / "Contents" / "Test Track.mp3"), {padded});

        SqlCipherLibrary lib;
        SqlCipherDb db(lib, OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneerRoot)), /*readOnly=*/true);
        db.exec("PRAGMA key = '" + deriveOneLibraryKey() + "';");
        SqlCipherStatement stmt(db, "SELECT hex(CAST(cueComment AS BLOB)) FROM cue WHERE content_id = 1");
        assert(stmt.step());
        const std::string stored = stmt.columnText(0);
        if (stored != "312E3142617273") {
            std::cerr << "FAIL: OneLibrary stored the comment as bytes " << stored << ", not \"1.1Bars\"\n";
            return 1;
        }
        std::cout << "case: a cue comment's trailing NUL is not written into OneLibrary OK\n";
    }

    // #139: a removal takes the track's play history, My Tag rows and
    // recommendation pairs with it, and restates numberOfContents; a
    // duplicate replaced hands its history and tags to the survivor. On a
    // copy of the anonymized rekordbox export, whose property row already
    // says 1664 over 1644 content rows after twenty removals by an older
    // Seabass.
    {
        fs::path scratch = freshScratch();
        fs::path pioneerRoot = scratch / "PIONEER";
        fs::create_directories(pioneerRoot / "rekordbox");
        const fs::path fixtureDb = pathFromUtf8(SEABASS_SOURCE_DIR) / "tests" / "fixtures" / "anonymized_library"
            / "rekordbox" / "rekordbox";
        for (const char *name : {"exportLibrary.db", "exportLibrary.db-wal"}) {
            fs::copy_file(fixtureDb / name, pioneerRoot / "rekordbox" / name);
        }
        const std::string dbPath = OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneerRoot));
        auto value = [&](const std::string &sql) {
            SqlCipherLibrary lib;
            SqlCipherDb db(lib, dbPath, /*readOnly=*/true);
            db.exec("PRAGMA key = '" + deriveOneLibraryKey() + "';");
            SqlCipherStatement statement(db, sql);
            statement.step();
            return statement.columnInt64(0);
        };
        assert(value("SELECT count(*) FROM content") == 1644);
        assert(value("SELECT numberOfContents FROM property") == 1664);
        {
            SqlCipherLibrary lib;
            SqlCipherDb db(lib, dbPath, /*readOnly=*/false);
            db.exec("PRAGMA key = '" + deriveOneLibraryKey() + "';");
            // Track 1 played twice and track 3 once; tag 1 on tracks 1 and
            // 2, tag 2 on track 1 only; pairs 1-3, 3-1 and 2-3.
            db.exec("INSERT INTO history_content (history_id, content_id, sequenceNo) "
                    "VALUES (1, 1, 1), (1, 2, 2), (1, 1, 3), (1, 3, 4);");
            db.exec("INSERT INTO myTag_content (myTag_id, content_id) VALUES (1, 1), (1, 2), (2, 1);");
            db.exec("INSERT INTO recommendedLike (content_id_1, content_id_2, rating, createdDate) "
                    "VALUES (1, 3, 1, 0), (3, 1, 1, 0), (2, 3, 1, 0);");
        }
        const std::string one = pathToUtf8(scratch / "Contents" / "cc8be4.mp3");
        const std::string two = pathToUtf8(scratch / "Contents" / "48601.mp3");
        const std::string three = pathToUtf8(scratch / "Contents" / "a0221d.mp3");
        {
            OneLibraryCueWriter writer(pathToUtf8(pioneerRoot));
            writer.removeTrackByPathReplacingWith(one, two);
        }
        assert(value("SELECT count(*) FROM history_content WHERE content_id = 1") == 0);
        assert(value("SELECT count(*) FROM history_content WHERE content_id = 2") == 3 && "both plays moved over");
        assert(value("SELECT count(*) FROM myTag_content WHERE content_id = 1") == 0);
        assert(value("SELECT count(*) FROM myTag_content WHERE content_id = 2 AND myTag_id = 1") == 1
               && "a tag the survivor had is not given twice");
        assert(value("SELECT count(*) FROM myTag_content WHERE content_id = 2 AND myTag_id = 2") == 1);
        assert(value("SELECT count(*) FROM recommendedLike WHERE 1 IN (content_id_1, content_id_2)") == 0);
        assert(value("SELECT count(*) FROM recommendedLike") == 1);
        assert(value("SELECT numberOfContents FROM property") == 1643);
        {
            OneLibraryCueWriter writer(pathToUtf8(pioneerRoot));
            writer.removeTrackByPath(three);
        }
        assert(value("SELECT count(*) FROM history_content WHERE content_id = 3") == 0);
        assert(value("SELECT count(*) FROM history_content") == 3);
        assert(value("SELECT count(*) FROM recommendedLike") == 0);
        assert(value("SELECT count(*) FROM content") == 1642);
        assert(value("SELECT numberOfContents FROM property") == 1642);
        std::cout << "case: a removal takes history, My Tag and recommendation rows along, and restates "
                     "numberOfContents OK\n";
    }

    std::cout << "All onelibrary_cue_writer_test cases passed.\n";
    return 0;
}
