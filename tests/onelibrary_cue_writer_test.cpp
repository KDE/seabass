// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#include <map>
#include <cassert>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

#include "domain/track.hpp"
#include "infrastructure/paths/file_times.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "infrastructure/onelibrary/onelibrary_key.hpp"
#include "infrastructure/onelibrary/sqlcipher_dyn.hpp"
#include "infrastructure/paths/utf8_path.hpp"

#include "read_stops.hpp"
#include "scratch_path.hpp"
#include "unlookable.hpp"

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

    SqlCipherLibrary lib;
    SqlCipherDb db(lib, dbPath, /*readOnly=*/false);
    db.exec(seabass::infrastructure::onelibrary::oneLibraryKeyPragma(dbPath));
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

// Runs one statement on the fixture's database.
void execOn(const fs::path &pioneerRoot, const std::string &sql)
{
    const std::string dbPath = OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneerRoot));
    SqlCipherLibrary lib;
    SqlCipherDb db(lib, dbPath, /*readOnly=*/false);
    db.exec(oneLibraryKeyPragma(dbPath));
    db.exec(sql);
}

// Every value a query returns, a line a row, through a connection of its own.
std::string rowsOf(const fs::path &pioneerRoot, const std::string &sql, int columns)
{
    const std::string dbPath = OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneerRoot));
    SqlCipherLibrary lib;
    SqlCipherDb db(lib, dbPath, /*readOnly=*/true);
    db.exec(oneLibraryKeyPragma(dbPath));
    SqlCipherStatement read(db, sql);
    std::string rows;
    while (read.step()) {
        for (int column = 0; column < columns; ++column) {
            rows += read.columnText(column) + (column + 1 < columns ? "|" : "\n");
        }
    }
    return rows;
}

// One name in two forms the path key takes for one (#473): the accent in
// one code point, and in two. ext4, exFAT and FAT32 keep both files side
// by side; macOS takes them for one.
const std::string CafeComposed = "Caf\xC3\xA9";
const std::string CafeDecomposed = "Cafe\xCC\x81";

// The fixture with the columns ratings, comments and playlists need, and
// without its one row.
void createTwinFixture(const fs::path &pioneerRoot)
{
    createFixture(pioneerRoot);
    execOn(pioneerRoot, "ALTER TABLE content ADD COLUMN rating integer;");
    execOn(pioneerRoot, "ALTER TABLE content ADD COLUMN djComment varchar;");
    execOn(pioneerRoot, "ALTER TABLE playlist ADD COLUMN attribute integer;");
    execOn(pioneerRoot, "ALTER TABLE playlist ADD COLUMN sequenceNo integer;");
    execOn(pioneerRoot, "DELETE FROM content;");
}

bool putFile(const fs::path &file, const std::string &bytes)
{
    fs::create_directories(file.parent_path());
    std::ofstream(file, std::ios::binary) << bytes;
    return fs::is_regular_file(file);
}

// Whether `folder`'s disk keeps the two forms of an accent apart.
bool tellsAccentFormsApart(const fs::path &folder)
{
    const fs::path one = folder / pathFromUtf8("probe" + CafeComposed);
    putFile(one, "x");
    const bool apart = !fs::exists(folder / pathFromUtf8("probe" + CafeDecomposed));
    fs::remove(one);
    return apart;
}

// Two files under one path key, OneLibrary listing one of them (#473): a
// write for the other is told there is no row, and the listed one's row,
// cues and playlists stay as they are. Returns how many checks failed.
int writesForTheUnlistedTwin()
{
    int failures = 0;
    const auto check = [&](bool ok, const std::string &what) {
        if (!ok) {
            std::cerr << "FAIL: unlisted twin: " << what << "\n";
            ++failures;
        }
    };
    for (const bool composedIsListed : {false, true}) {
        const fs::path scratch = freshScratch();
        const fs::path pioneerRoot = scratch / "PIONEER";
        if (!tellsAccentFormsApart(scratch)) {
            std::cout << "SKIPPED on a disk that takes both forms of an accent for one name: writes for an unlisted twin\n";
            return 0;
        }
        const std::string listed = composedIsListed ? CafeComposed : CafeDecomposed;
        const std::string other = composedIsListed ? CafeDecomposed : CafeComposed;
        createTwinFixture(pioneerRoot);
        execOn(pioneerRoot, "INSERT INTO content (content_id, title, path, rating, djComment) VALUES "
                            "(1, 'Listed', '/Contents/" + listed + ".mp3', 2, 'mine'), "
                            "(2, 'Kept', '/Contents/kept.mp3', 0, '');");
        execOn(pioneerRoot, "INSERT INTO cue (cue_id, content_id, kind, isActiveLoop, inUsec, outUsec) VALUES "
                            "(1, 1, 1, 0, 7000000, 0);");
        execOn(pioneerRoot, "INSERT INTO playlist (playlist_id, name, playlist_id_parent, attribute, sequenceNo) VALUES "
                            "(5, 'Empty', 0, 0, 0), (6, 'Holding', 0, 0, 1);");
        execOn(pioneerRoot, "INSERT INTO playlist_content (playlist_id, content_id, sequenceNo) VALUES (6, 1, 1);");
        const fs::path contents = scratch / "Contents";
        const std::string listedFile = pathToUtf8(contents / pathFromUtf8(listed + ".mp3"));
        const std::string otherFile = pathToUtf8(contents / pathFromUtf8(other + ".mp3"));
        const std::string keptFile = pathToUtf8(contents / "kept.mp3");
        check(putFile(pathFromUtf8(listedFile), "the listed one") && putFile(pathFromUtf8(otherFile), "the other one")
                  && putFile(pathFromUtf8(keptFile), "kept"),
              "the files are made");

        const auto everything = [&] {
            return rowsOf(pioneerRoot, "SELECT content_id, path, rating, djComment FROM content ORDER BY content_id", 4)
                + rowsOf(pioneerRoot, "SELECT content_id, kind, inUsec FROM cue ORDER BY cue_id", 3)
                + rowsOf(pioneerRoot, "SELECT playlist_id, content_id FROM playlist_content ORDER BY playlist_id", 2);
        };
        const std::string before = everything();
        OneLibraryCueWriter writer(pathToUtf8(pioneerRoot));
        const auto refused = [&](const std::string &what, const auto &write) {
            bool missing = false;
            try {
                write();
            } catch (const OneLibraryRowMissing &) {
                missing = true;
            }
            check(missing, what + " is told OneLibrary has no row");
            check(everything() == before, what + " leaves the listed file's row alone: " + everything());
        };
        check(!writer.hasTrackAtPath(otherFile), "the other file is not listed");
        refused("a cue", [&] { writer.writeCuesForPath(otherFile, sampleCues()); });
        refused("a rating", [&] { writer.writeAnnotationForPath(otherFile, 5, std::nullopt); });
        refused("a comment", [&] { writer.writeAnnotationForPath(otherFile, std::nullopt, "theirs"); });
        refused("an add to a playlist", [&] { writer.addToPlaylist("Empty", otherFile); });
        refused("a removal from a playlist", [&] { writer.removeFromPlaylist("Holding", otherFile); });
        refused("a removal", [&] { writer.removeTrackByPathReplacingWith(otherFile, keptFile); });

        // The listed file's own writes land.
        check(writer.hasTrackAtPath(listedFile), "the listed file is listed");
        writer.writeAnnotationForPath(listedFile, 4, std::nullopt);
        check(rowsOf(pioneerRoot, "SELECT rating FROM content WHERE content_id = 1", 1) == "4\n", "its rating lands");
    }
    if (failures == 0) {
        std::cout << "case #473 (writes for the unlisted one of two files under one path key) OK\n";
    }
    return failures;
}

// Which rows a file is listed by when none is spelled as it is (#473), by
// what the stick holds: the writer's lookup, and the ratings read for a
// save, which must name the same rows. Returns how many cases failed.
int rowsOfAnotherSpelling()
{
    const std::string asked = "Contents/" + CafeComposed + ".mp3";
    const std::string twin = "Contents/" + CafeDecomposed + ".mp3";
    const std::string capitals = "Contents/CAF\xC3\x89.mp3";
    const std::string twinCapitals = "Contents/CAFE\xCC\x81.mp3";
    const std::string inFolder = "Contents/" + CafeComposed + "/x.mp3";
    const std::string inTwinFolder = "Contents/" + CafeDecomposed + "/x.mp3";
    using Ids = std::vector<int64_t>;
    // `rows` are stored paths, ids from 1; `files` are put on the stick,
    // `unlookable` is made a link loop. `twoForms`: only for a disk that
    // keeps the two forms of an accent apart.
    struct Setup
    {
        std::string what;
        std::string file;
        std::vector<std::string> rows;
        std::vector<std::string> files;
        std::string unlookable;
        Ids expected;
        bool twoForms = false;
        bool twoSpellings = false;
        // Whose row it is cannot be told: said, not taken for "not listed".
        bool unsure = false;
    };
    const std::vector<Setup> setups = {
        {"another file's row", asked, {"/" + twin}, {asked, twin}, "", {}, true},
        {"only the asked spelling is there", asked, {"/" + twin}, {asked}, "", {1}},
        {"only the row's spelling is there", asked, {"/" + twin}, {twin}, "", {1}},
        {"the file is missing", asked, {"/" + twin}, {"Contents/else.mp3"}, "", {1}},
        {"no music on the stick at all", asked, {"/" + twin}, {}, "", {1}},
        {"a file where the folder should be", inFolder, {"/" + inTwinFolder}, {"Contents"}, "", {1}},
        {"one file, in a third spelling", asked, {"/" + twin}, {capitals}, "", {1}},
        {"two files, in two others", asked, {"/" + twin}, {capitals, twinCapitals}, "", {}, true, false, true},
        {"the row's file cannot be looked at", asked, {"/" + twin}, {asked}, twin, {}, true, false, true},
        {"the asked file cannot be looked at", asked, {"/" + twin}, {twin}, asked, {}, true, false, true},
        {"the folder cannot be looked at", asked, {"/" + twin}, {}, "Contents", {}, false, false, true},
        {"the exact spelling, which asks nothing", asked, {"/" + twin, "/" + asked}, {}, "Contents", {2}},
        {"a third spelling beside two files", asked, {"/" + capitals}, {asked, twin}, "", {}, true, false, true},
        {"the file's own row beside a third spelling", asked, {"/" + capitals, "/" + asked}, {asked, twin}, "", {2}, true, false, true},
        {"another file's row before the file's own", asked, {"/" + twin, "/./" + asked}, {asked, twin}, "", {2}, true},
        {"the file twice in one other spelling", asked, {"/" + twin, "/" + twin}, {asked}, "", {1, 2}},
        {"two other spellings", asked, {"/" + twin, "/" + capitals}, {}, "", {}, false, true},
        {"a folder in another spelling", inFolder, {"/" + inTwinFolder}, {inFolder}, "", {1}},
        {"another folder, its file gone", inFolder, {"/" + inTwinFolder},
         {inFolder, "Contents/" + CafeDecomposed + "/y.mp3"}, "", {}, true},
    };
    const auto shown = [](const Ids &ids) {
        std::string out = "[";
        for (const int64_t id : ids) {
            out += " " + std::to_string(id);
        }
        return out + " ]";
    };
    int failures = 0;
    for (const Setup &setup : setups) {
        const fs::path scratch = freshScratch();
        const fs::path pioneerRoot = scratch / "PIONEER";
        if (setup.twoForms && !tellsAccentFormsApart(scratch)) {
            std::cout << "SKIPPED on a disk that takes both forms of an accent for one name: " << setup.what << "\n";
            continue;
        }
        createTwinFixture(pioneerRoot);
        for (const std::string &row : setup.rows) {
            execOn(pioneerRoot, "INSERT INTO content (title, path, rating) VALUES ('Row', '" + row + "', 3);");
        }
        for (const std::string &file : setup.files) {
            if (!putFile(scratch / pathFromUtf8(file), "audio of " + file)) {
                std::cerr << "FAIL: " << setup.what << ": " << file << " was not made\n";
                ++failures;
            }
        }
        if (!setup.unlookable.empty() && !seabass::testing::makeUnlookable(scratch / pathFromUtf8(setup.unlookable))) {
            continue;
        }
        const std::string file = pathToUtf8(scratch / pathFromUtf8(setup.file));
        OneLibraryCueWriter writer(pathToUtf8(pioneerRoot));
        Ids found;
        bool inTwoSpellings = false;
        bool notTold = false;
        try {
            found = writer.contentIdsForFile(file);
        } catch (const OneLibraryRowNotTold &) {
            notTold = true;
        } catch (const OneLibraryRowInTwoSpellings &) {
            inTwoSpellings = true;
        } catch (const OneLibraryRowMissing &) {
        }
        // The same rows with the question handed along, which is answered
        // rather than thrown, and answered beside the file's own row too.
        // That one alone looks past an exact spelling, so where the folder
        // cannot be looked at it says so there as well.
        seabass::infrastructure::paths::AskWhoseRow ask;
        Ids askedFor;
        try {
            askedFor = writer.contentIdsForFile(file, ask);
        } catch (const OneLibraryRowInTwoSpellings &) {
        }
        const bool unsure = setup.unsure || setup.unlookable == "Contents";
        OneLibraryRatingsLeftOut leftOut;
        const auto ratings = oneLibraryRatingsOf(pathToUtf8(pioneerRoot), {file}, &leftOut);
        Ids rated;
        if (const auto it = ratings.find(file); it != ratings.end()) {
            for (const OneLibraryRatingAsRead &row : it->second) {
                rated.push_back(row.contentId);
            }
        }
        if (found != setup.expected || writer.hasTrackAtPath(file) == setup.expected.empty() || rated != setup.expected
            || inTwoSpellings != setup.twoSpellings || askedFor != setup.expected || ask.unsure != unsure
            || notTold != (setup.unsure && setup.expected.empty())
            || (leftOut.twoSpellings.count(file) > 0) != (setup.twoSpellings || notTold)) {
            std::cerr << "FAIL: rows of another spelling, " << setup.what << ": found " << shown(found) << ", rated "
                      << shown(rated) << ", asked " << shown(askedFor) << (ask.unsure ? " unsure" : "")
                      << (notTold ? " not told" : "") << ", expected " << shown(setup.expected) << "\n";
            ++failures;
            continue;
        }
        std::cout << "case #473 (" << setup.what << ": " << shown(found) << ") OK\n";
    }
    // The rows' keys are kept between two questions (#479), but not over a
    // row pointed elsewhere or taken out by the same writer.
    {
        const fs::path scratch = freshScratch();
        const fs::path pioneerRoot = scratch / "PIONEER";
        createTwinFixture(pioneerRoot);
        execOn(pioneerRoot, "ALTER TABLE content ADD COLUMN fileName TEXT;");
        execOn(pioneerRoot, "INSERT INTO content (title, path, rating) VALUES ('Row', '/" + twin + "', 3);");
        const std::string first = pathToUtf8(scratch / pathFromUtf8(asked));
        const std::string second = pathToUtf8(scratch / "Contents" / "Moved.mp3");
        OneLibraryCueWriter writer(pathToUtf8(pioneerRoot));
        seabass::infrastructure::paths::AskWhoseRow ask;
        const Ids before = writer.contentIdsForFile(first, ask);
        const Ids none = writer.contentIdsForFile(second, ask);
        writer.setTrackPath(first, second);
        const Ids left = writer.contentIdsForFile(first, ask);
        const Ids moved = writer.contentIdsForFile(second, ask);
        writer.removeTrackByPath(second);
        const Ids removed = writer.contentIdsForFile(second, ask);
        if (before != Ids{1} || !none.empty() || !left.empty() || moved != Ids{1} || !removed.empty()) {
            std::cerr << "FAIL: rows asked for again after a change: " << shown(before) << shown(none) << shown(left)
                      << shown(moved) << shown(removed) << "\n";
            ++failures;
        } else {
            std::cout << "case #479 (rows asked for again after a change) OK\n";
        }
    }
    // Nor over a row whose playlists went to another row.
    {
        const fs::path scratch = freshScratch();
        const fs::path pioneerRoot = scratch / "PIONEER";
        createTwinFixture(pioneerRoot);
        execOn(pioneerRoot, "INSERT INTO content (title, path, rating) VALUES ('Row', '/" + twin + "', 3), "
                            "('Kept', '/Contents/Kept.mp3', 3);");
        const std::string file = pathToUtf8(scratch / pathFromUtf8(asked));
        OneLibraryCueWriter writer(pathToUtf8(pioneerRoot));
        seabass::infrastructure::paths::AskWhoseRow ask;
        const Ids before = writer.contentIdsForFile(file, ask);
        writer.removeTrackByIdReplacingWith(1, 2);
        const Ids after = writer.contentIdsForFile(file, ask);
        if (before != Ids{1} || !after.empty()) {
            std::cerr << "FAIL: a row replaced by another, asked for again: " << shown(before) << shown(after) << "\n";
            ++failures;
        } else {
            std::cout << "case #479 (a row replaced by another, asked for again) OK\n";
        }
    }
    return failures;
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

        SqlCipherLibrary lib;
        SqlCipherDb db(lib, OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneerRoot)), /*readOnly=*/true);
        db.exec(seabass::infrastructure::onelibrary::oneLibraryKeyPragma(OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneerRoot))));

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
            SqlCipherLibrary lib;
            SqlCipherDb db(lib, OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneerRoot)), /*readOnly=*/false);
            db.exec(seabass::infrastructure::onelibrary::oneLibraryKeyPragma(OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneerRoot))));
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

        SqlCipherLibrary lib;
        SqlCipherDb db(lib, OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneerRoot)), /*readOnly=*/true);
        db.exec(seabass::infrastructure::onelibrary::oneLibraryKeyPragma(OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneerRoot))));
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

        SqlCipherLibrary lib;
        SqlCipherDb db(lib, OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneerRoot)), /*readOnly=*/true);
        db.exec(seabass::infrastructure::onelibrary::oneLibraryKeyPragma(OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneerRoot))));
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
            SqlCipherLibrary lib;
            SqlCipherDb db(lib, OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneerRoot)), /*readOnly=*/false);
            db.exec(seabass::infrastructure::onelibrary::oneLibraryKeyPragma(OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneerRoot))));
            db.exec("INSERT INTO content (content_id, title, path) VALUES (2, 'Second Track', '/Contents/Second Track.mp3');");
        }

        OneLibraryCueWriter writer(pathToUtf8(pioneerRoot));
        writer.writeCuesForPath(pathToUtf8(scratch / "Contents" / "Test Track.mp3"), sampleCues());
        // Would previously throw here (stale baseline from before the
        // first write above) if the baseline weren't refreshed.
        writer.writeCuesForPath(pathToUtf8(scratch / "Contents" / "Second Track.mp3"), sampleCues());

        SqlCipherLibrary lib;
        SqlCipherDb db(lib, OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneerRoot)), /*readOnly=*/true);
        db.exec(seabass::infrastructure::onelibrary::oneLibraryKeyPragma(OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneerRoot))));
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
            SqlCipherLibrary lib;
            SqlCipherDb db(lib, OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneerRoot)), /*readOnly=*/false);
            db.exec(seabass::infrastructure::onelibrary::oneLibraryKeyPragma(OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneerRoot))));
            db.exec("INSERT INTO playlist_content (content_id, playlist_id, sequenceNo) VALUES (1, 99, 0);");
        }

        {
            OneLibraryCueWriter writer(pathToUtf8(pioneerRoot));
            writer.removeTrackByPath(filePath);
        }

        SqlCipherLibrary lib;
        SqlCipherDb db(lib, OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneerRoot)), /*readOnly=*/true);
        db.exec(seabass::infrastructure::onelibrary::oneLibraryKeyPragma(OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneerRoot))));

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

        SqlCipherLibrary lib;
        SqlCipherDb db(lib, OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneerRoot)), /*readOnly=*/true);
        db.exec(seabass::infrastructure::onelibrary::oneLibraryKeyPragma(OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneerRoot))));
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
            SqlCipherLibrary lib;
            SqlCipherDb db(lib, OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneerRoot)), /*readOnly=*/false);
            db.exec(seabass::infrastructure::onelibrary::oneLibraryKeyPragma(OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneerRoot))));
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

        SqlCipherLibrary lib;
        SqlCipherDb db(lib, OneLibraryCueWriter::dbPathFor(pathToUtf8(relocated)), /*readOnly=*/true);
        db.exec(seabass::infrastructure::onelibrary::oneLibraryKeyPragma(OneLibraryCueWriter::dbPathFor(pathToUtf8(relocated))));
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
            SqlCipherLibrary lib;
            SqlCipherDb db(lib, OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneerRoot)), /*readOnly=*/false);
            db.exec(seabass::infrastructure::onelibrary::oneLibraryKeyPragma(OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneerRoot))));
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

        SqlCipherLibrary lib;
        SqlCipherDb db(lib, OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneerRoot)), /*readOnly=*/true);
        db.exec(seabass::infrastructure::onelibrary::oneLibraryKeyPragma(OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneerRoot))));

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
            SqlCipherLibrary lib;
            SqlCipherDb db(lib, OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneerRoot)), /*readOnly=*/false);
            db.exec(seabass::infrastructure::onelibrary::oneLibraryKeyPragma(OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneerRoot))));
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

        SqlCipherLibrary lib;
        SqlCipherDb db(lib, OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneerRoot)), /*readOnly=*/true);
        db.exec(seabass::infrastructure::onelibrary::oneLibraryKeyPragma(OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneerRoot))));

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
            SqlCipherLibrary lib;
            SqlCipherDb db(lib, OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneerRoot)), /*readOnly=*/false);
            db.exec(seabass::infrastructure::onelibrary::oneLibraryKeyPragma(OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneerRoot))));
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

        SqlCipherLibrary lib;
        SqlCipherDb db(lib, OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneerRoot)), /*readOnly=*/true);
        db.exec(seabass::infrastructure::onelibrary::oneLibraryKeyPragma(OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneerRoot))));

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
            SqlCipherLibrary lib;
            SqlCipherDb db(lib, OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneerRoot)), /*readOnly=*/false);
            db.exec(seabass::infrastructure::onelibrary::oneLibraryKeyPragma(OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneerRoot))));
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

        SqlCipherLibrary lib;
        SqlCipherDb db(lib, OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneerRoot)), /*readOnly=*/true);
        db.exec(seabass::infrastructure::onelibrary::oneLibraryKeyPragma(OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneerRoot))));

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

        const auto originalMtime = seabass::infrastructure::lastWriteTime(dbPath);
        const auto originalSize = fs::file_size(dbPath);
        const std::string originalBytes = readWholeFile(dbPath);

        // "Test Track" -> "Xest Track": same length, so the row and its
        // page keep their size and the file's length cannot change.
        {
            SqlCipherLibrary lib;
            SqlCipherDb db(lib, pathToUtf8(dbPath), /*readOnly=*/false);
            db.exec(seabass::infrastructure::onelibrary::oneLibraryKeyPragma(pathToUtf8(dbPath)));
            db.exec("UPDATE content SET title = 'Xest Track' WHERE content_id = 1;");
        }
        seabass::infrastructure::setLastWriteTime(dbPath, originalMtime);

        const std::string tamperedBytes = readWholeFile(dbPath);
        assert(fs::file_size(dbPath) == originalSize);            // size blind
        assert(seabass::infrastructure::lastWriteTime(dbPath) == originalMtime);     // mtime blind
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
            SqlCipherLibrary lib;
            SqlCipherDb db(lib, OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneerRoot)), /*readOnly=*/false);
            db.exec(seabass::infrastructure::onelibrary::oneLibraryKeyPragma(OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneerRoot))));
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
            SqlCipherLibrary lib;
            SqlCipherDb db(lib, OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneerRoot)), /*readOnly=*/true);
            db.exec(seabass::infrastructure::onelibrary::oneLibraryKeyPragma(OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneerRoot))));
            SqlCipherStatement check(db, "SELECT colorTableIndex FROM cue WHERE kind = 2");
            assert(check.step() && check.columnInt64(0) == 5);
        }
        std::cout << "case: loops round-trip and a kept cue keeps its colour index OK\n";
    }

    // Case: cues moved a few ms (as Align Cue Points moves them onto the
    // beat) keep their colour indexes: the hot cue by its slot, the memory
    // cues by order of position. A memory cue added beside two that stay
    // where they are gets 0, and those two keep theirs.
    {
        fs::path scratch = freshScratch();
        fs::path pioneerRoot = scratch / "PIONEER";
        createFixture(pioneerRoot);
        const std::string dbPath = OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneerRoot));
        std::string filePath = pathToUtf8(scratch / "Contents" / "Test Track.mp3");
        const CuePoint hot{CuePoint::Kind::Hot, 3, 1000.0, "", ""};
        const CuePoint early{CuePoint::Kind::Memory, 0, 5000.0, "", ""};
        const CuePoint late{CuePoint::Kind::Memory, 0, 9000.0, "", ""};
        {
            OneLibraryCueWriter writer(pathToUtf8(pioneerRoot));
            writer.writeCuesForPath(filePath, {hot, early, late});
        }
        const auto colour = [&dbPath](const std::string &where) {
            SqlCipherLibrary lib;
            SqlCipherDb db(lib, dbPath, /*readOnly=*/false);
            db.exec(seabass::infrastructure::onelibrary::oneLibraryKeyPragma(dbPath));
            SqlCipherStatement check(db, "SELECT colorTableIndex FROM cue WHERE " + where);
            const bool found = check.step();
            assert(found && "the cue is in the table");
            const int64_t index = check.columnInt64(0);
            assert(!check.step() && "and only once");
            return index;
        };
        {
            SqlCipherLibrary lib;
            SqlCipherDb db(lib, dbPath, /*readOnly=*/false);
            db.exec(seabass::infrastructure::onelibrary::oneLibraryKeyPragma(dbPath));
            db.exec("UPDATE cue SET colorTableIndex = 4 WHERE kind = 3;");
            db.exec("UPDATE cue SET colorTableIndex = 6 WHERE kind = 0 AND inUsec = 5000000;");
            db.exec("UPDATE cue SET colorTableIndex = 7 WHERE kind = 0 AND inUsec = 9000000;");
        }
        CuePoint hotMoved = hot;
        hotMoved.positionMs += 3.0;
        CuePoint earlyMoved = early;
        earlyMoved.positionMs += 4.0;
        CuePoint lateMoved = late;
        lateMoved.positionMs -= 2.0;
        {
            OneLibraryCueWriter writer(pathToUtf8(pioneerRoot));
            writer.writeCuesForPath(filePath, {hotMoved, lateMoved, earlyMoved});
        }
        const int64_t hotColour = colour("kind = 3 AND inUsec = 1003000");
        const int64_t earlyColour = colour("kind = 0 AND inUsec = 5004000");
        const int64_t lateColour = colour("kind = 0 AND inUsec = 8998000");
        if (hotColour != 4 || earlyColour != 6 || lateColour != 7) {
            std::cerr << "moved cues' colour indexes: hot " << hotColour << " (4), memory " << earlyColour
                      << " (6) and " << lateColour << " (7)\n";
        }
        assert(hotColour == 4 && earlyColour == 6 && lateColour == 7 && "moved cues keep their colour indexes");

        const CuePoint added{CuePoint::Kind::Memory, 0, 7000.0, "", ""};
        {
            OneLibraryCueWriter writer(pathToUtf8(pioneerRoot));
            writer.writeCuesForPath(filePath, {hotMoved, earlyMoved, added, lateMoved});
        }
        assert(colour("kind = 3 AND inUsec = 1003000") == 4);
        assert(colour("kind = 0 AND inUsec = 5004000") == 6 && colour("kind = 0 AND inUsec = 8998000") == 7
               && "the memory cues that stay where they are keep their colours");
        assert(colour("kind = 0 AND inUsec = 7000000") == 0 && "the added memory cue has no colour to carry");
        std::cout << "case: moved cues keep their colour indexes, an added one gets 0 OK\n";
    }

    // Case: the rows sharing a row's analysis file. Without an
    // analysisDataFilePath column no row names an analysis file, so the
    // row alone is the answer. A lookup that fails (a content table the
    // query cannot read: here, one without a path column) is no answer
    // and throws OneLibraryRowsUnknown, so a caller does not write the
    // row alone as though it knew.
    {
        fs::path scratch = freshScratch();
        fs::path pioneerRoot = scratch / "PIONEER";
        createFixture(pioneerRoot);
        {
            OneLibraryCueWriter writer(pathToUtf8(pioneerRoot));
            std::vector<int64_t> namingOther{99};
            const std::vector<int64_t> rows = writer.contentIdsWithAnalysisOf(1, &namingOther);
            assert(rows == std::vector<int64_t>{1} && namingOther.empty()
                   && "no analysis column: the row alone, and certain");
        }

        fs::path brokenRoot = scratch / "broken" / "PIONEER";
        fs::create_directories(brokenRoot / "rekordbox");
        const std::string dbPath = OneLibraryCueWriter::dbPathFor(pathToUtf8(brokenRoot));
        {
            SqlCipherLibrary lib;
            SqlCipherDb db(lib, dbPath, /*readOnly=*/false);
            db.exec(seabass::infrastructure::onelibrary::oneLibraryKeyPragma(dbPath));
            db.exec("CREATE TABLE content(content_id integer primary key, title varchar, analysisDataFilePath varchar);");
            db.exec(
                "CREATE TABLE cue(cue_id integer primary key, content_id integer, kind integer, "
                "colorTableIndex integer, cueComment varchar, isActiveLoop integer, inUsec integer, "
                "outUsec integer);");
            db.exec("INSERT INTO content (content_id, title, analysisDataFilePath) "
                    "VALUES (1, 'Test Track', '/PIONEER/USBANLZ/P000/00000001/ANLZ0000.DAT');");
        }
        OneLibraryCueWriter writer(pathToUtf8(brokenRoot));
        bool unknown = false;
        try {
            writer.contentIdsWithAnalysisOf(1);
        } catch (const OneLibraryRowsUnknown &) {
            unknown = true;
        }
        assert(unknown && "a lookup that fails is not the row alone");
        std::cout << "case: a failed lookup of the rows sharing an analysis file throws OneLibraryRowsUnknown OK\n";
    }

    // Case (#176): contentIdsNamingAnalysisSet() finds the rows naming an
    // analysis file's set by its keys: in other letters, by its .2EX or
    // .EXT, stored as a BLOB, with a drive letter or no leading slash
    // before the PIONEER folder, and in a folder whose name holds the LIKE
    // wildcards % and _; not a row of a sibling folder that the wildcards
    // would match unescaped, nor one of another folder.
    {
        fs::path scratch = freshScratch();
        fs::path pioneerRoot = scratch / "PIONEER";
        fs::create_directories(pioneerRoot / "rekordbox");
        const std::string dbPath = OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneerRoot));
        {
            SqlCipherLibrary lib;
            SqlCipherDb db(lib, dbPath, /*readOnly=*/false);
            db.exec(seabass::infrastructure::onelibrary::oneLibraryKeyPragma(dbPath));
            db.exec("CREATE TABLE content(content_id integer primary key, title varchar, path varchar, "
                    "analysisDataFilePath varchar);");
            const auto row = [&](int id, const std::string &analysis) {
                db.exec("INSERT INTO content (content_id, title, path, analysisDataFilePath) VALUES ("
                        + std::to_string(id) + ", 'Track " + std::to_string(id) + "', '/Contents/" + std::to_string(id)
                        + ".mp3', " + analysis + ");");
            };
            row(1, "'/PIONEER/USBANLZ/P0A%/0000_B1/ANLZ0000.DAT'");
            row(2, "'/pioneer/usbanlz/p0a%/0000_b1/anlz0000.2ex'");
            row(3, "CAST('/PIONEER/USBANLZ/P0A%/0000_B1/ANLZ0000.EXT' AS BLOB)");
            row(4, "'D:/PIONEER/USBANLZ/P0A%/0000_B1/ANLZ0000.DAT'");
            row(5, "'PIONEER/USBANLZ/P0A%/0000_B1/ANLZ0000.DAT'");
            row(6, "'/PIONEER/USBANLZ/P0A%/0000xB1/ANLZ0000.DAT'");
            row(7, "'/PIONEER/USBANLZ/P0A%/0000_B2/ANLZ0000.DAT'");
            row(8, "''");
            row(9, "NULL");
        }
        OneLibraryCueWriter writer(pathToUtf8(pioneerRoot));
        const std::vector<int64_t> expected{1, 2, 3, 4, 5};
        for (const std::string &asked : {std::string("/PIONEER/USBANLZ/P0A%/0000_B1/ANLZ0000.DAT"),
                                         std::string("/PIONEER/USBANLZ/P0A%/0000_B1/ANLZ0000.2EX"),
                                         std::string("/pioneer/usbanlz/p0a%/0000_b1/anlz0000.ext")}) {
            const std::vector<int64_t> found = writer.contentIdsNamingAnalysisSet(asked);
            if (found != expected) {
                std::cerr << "asked " << asked << ", found";
                for (const int64_t id : found) {
                    std::cerr << " " << id;
                }
                std::cerr << "\n";
            }
            assert(found == expected && "the set's rows, and only those");
        }
        assert(writer.contentIdsNamingAnalysisSet("/PIONEER/USBANLZ/P0A%/0000_B2/ANLZ0000.DAT") == std::vector<int64_t>{7});
        assert(writer.contentIdsNamingAnalysisSet("").empty());
        std::cout << "case: the rows naming an analysis file's set, in any letters, file of the set, prefix or "
                     "storage, and no other OK\n";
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
            db.exec(seabass::infrastructure::onelibrary::oneLibraryKeyPragma(OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneerRoot))));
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
        db.exec(seabass::infrastructure::onelibrary::oneLibraryKeyPragma(OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneerRoot))));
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
            db.exec(seabass::infrastructure::onelibrary::oneLibraryKeyPragma(OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneerRoot))));
            db.exec("DELETE FROM content; DELETE FROM playlist_content;");
            db.exec("INSERT INTO content (content_id, title, path) VALUES "
                    "(1, 'Doomed', '/Contents/Test Track.mp3'), (3, 'Doomed', '/Contents/Test Track.mp3'), "
                    "(2, 'Survivor', '/Contents/Survivor Track.mp3'), (4, 'Survivor', '/Contents/Survivor Track.mp3');");
            db.exec("INSERT INTO playlist_content (content_id, playlist_id, sequenceNo) VALUES (3, 99, 0);");
        };
        auto remaining = [&]() {
            SqlCipherLibrary lib;
            SqlCipherDb db(lib, OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneerRoot)), /*readOnly=*/true);
            db.exec(seabass::infrastructure::onelibrary::oneLibraryKeyPragma(OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneerRoot))));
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
            db.exec(seabass::infrastructure::onelibrary::oneLibraryKeyPragma(dbPath));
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
            db.exec(seabass::infrastructure::onelibrary::oneLibraryKeyPragma(dbPath));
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

    // A database without the rating and djComment columns (the fixture's
    // schema, and some older exports). annotations() reads it as no stars
    // and no comment, the reader's rule, instead of failing the SELECT and
    // with it the save that asked (#424).
    {
        fs::path scratch = freshScratch();
        fs::path pioneerRoot = scratch / "PIONEER";
        createFixture(pioneerRoot);
        OneLibraryCueWriter writer(pathToUtf8(pioneerRoot));
        std::map<int64_t, seabass::domain::TrackAnnotation> read;
        bool threw = false;
        try {
            read = writer.annotations();
        } catch (const std::exception &) {
            threw = true;
        }
        assert(!threw);
        assert(!read.empty());
        for (const auto &[id, annotation] : read) {
            assert(!annotation.rating);
            assert(annotation.comment.empty());
        }
        std::cout << "case: annotations() of a database without rating or djComment OK\n";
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
            db.exec(seabass::infrastructure::onelibrary::oneLibraryKeyPragma(dbPath));
            db.exec("INSERT INTO content (content_id, title, path) VALUES "
                    "(17, 'Midnight', '/Contents/Akki (De)/Midnight/AKKI (DE) - Midnight.mp3'), "
                    "(20, 'Same', '/Contents/Same.mp3'), (21, 'Same', '/Contents/SAME.mp3'), "
                    "(30, 'Twice', '/Contents/Twice.mp3'), (31, 'Twice', '/Contents/TWICE.mp3'), "
                    "(40, 'Olmuhle', '/Contents/\xC3\x89mile/\xC3\x96lm\xC3\xBChle.mp3');");
        }
        auto value = [&](const std::string &sql) {
            SqlCipherLibrary lib;
            SqlCipherDb db(lib, dbPath, /*readOnly=*/true);
            db.exec(seabass::infrastructure::onelibrary::oneLibraryKeyPragma(dbPath));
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
        // Clean Up's removal of that copy is told it is two spellings, not
        // that there is no row: the type and the words both say so, and
        // nothing is removed.
        std::string twoSpellings;
        try {
            writer.removeTrackByPathReplacingWith(twice, akki);
        } catch (const OneLibraryRowInTwoSpellings &e) {
            twoSpellings = e.what();
        }
        std::cerr << "two spellings: " << twoSpellings << "\n";
        assert(twoSpellings.find("in two spellings") != std::string::npos);
        assert(value("SELECT count(*) FROM content WHERE content_id IN (30, 31)") == 2);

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
        db.exec(seabass::infrastructure::onelibrary::oneLibraryKeyPragma(OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneerRoot))));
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

    // Issue #161: a read-back that cannot be MADE after the write
    // committed is not a failed write. Here the read-back's verify
    // connection is forced to fail with SQLITE_BUSY through the read-back
    // hook -- the same result a lock held past the read's wait gives --
    // so the write commits while the check cannot be made. (A database
    // that does not read as one at all is NOT "could not be made": that
    // is the damaged-database case below.) The writer must record
    // "written, could not be checked" and return normally -- not throw,
    // which would cut a change mid-apply short -- must move its staleness
    // baseline with the committed write so a second write on the same
    // writer still goes through, and must not put the analysis file back
    // beside a committed table write.
    {
        fs::path scratch = freshScratch();
        fs::path pioneerRoot = scratch / "PIONEER";
        fs::create_directories(pioneerRoot / "rekordbox");
        const std::string dbPath = OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneerRoot));
        {
            SqlCipherLibrary lib;
            SqlCipherDb db(lib, dbPath, /*readOnly=*/false);
            db.exec(seabass::infrastructure::onelibrary::oneLibraryKeyPragma(dbPath));
            db.exec("PRAGMA journal_mode=WAL;");
            db.exec(
                "CREATE TABLE content(content_id integer primary key, title varchar, path varchar, "
                "analysisDataFilePath varchar, rating integer, djComment varchar);");
            db.exec(
                "CREATE TABLE cue(cue_id integer primary key, content_id integer, kind integer, "
                "colorTableIndex integer, cueComment varchar, isActiveLoop integer, inUsec integer, "
                "outUsec integer);");
            db.exec("CREATE TABLE hotCueBankList_cue(hotCueBankList_id integer, cue_id integer, sequenceNo integer);");
            db.exec("INSERT INTO content (content_id, title, path, analysisDataFilePath) VALUES (1, 'Test Track', "
                    "'/Contents/Test Track.mp3', '/PIONEER/USBANLZ/P001/00000001/ANLZ0000.DAT');");
        }
        // A real analysis file holding other cues than the ones written
        // below, so the write changes it and the hook runs.
        const fs::path extPath = pioneerRoot / "USBANLZ" / "P001" / "00000001" / "ANLZ0000.EXT";
        fs::create_directories(extPath.parent_path());
        fs::copy_file(pathFromUtf8(SEABASS_SOURCE_DIR) / "tests" / "fixtures" / "anonymized_library" / "rekordbox"
                          / "USBANLZ" / "P009" / "00029C89" / "ANLZ0000.EXT",
                      extPath);
        const std::string extBefore = readWholeFile(extPath);

        const std::string filePath = pathToUtf8(scratch / "Contents" / "Test Track.mp3");
        OneLibraryCueWriter writer(pathToUtf8(pioneerRoot));
        writer.setReadBackHook([] {
            // As a lock held past the read's wait leaves it: the check
            // could not be made.
            throw SqlCipherError("onelibrary: database is locked", SQLITE_BUSY);
        });
        bool threw = false;
        std::string what;
        try {
            writer.writeCuesForPath(filePath, sampleCues());
        } catch (const std::exception &e) {
            threw = true;
            what = e.what();
        }
        if (threw || writer.unmadeReadBacks().size() != 1) {
            std::cerr << "FAIL: #161: a read-back that could not be made "
                      << (threw ? std::string("threw (\"") + what + "\")" : "was not recorded")
                      << ", not recorded as written-but-unchecked\n";
            return 1;
        }
        // A second write on the same writer must still go through: the
        // staleness baseline moved with the committed first write, and did
        // not leave the next write refusing itself over an outside change.
        try {
            writer.writeAnnotationForPath(filePath, 5, "checked");
        } catch (const std::exception &e) {
            std::cerr << "FAIL: #161: a second write after an unmade read-back threw: " << e.what() << "\n";
            return 1;
        }
        if (writer.unmadeReadBacks().size() != 2) {
            std::cerr << "FAIL: #161: the second write's unmade read-back was not recorded\n";
            return 1;
        }
        // The writes had landed: read the committed rows through an
        // independent connection.
        {
            SqlCipherLibrary lib;
            SqlCipherDb db(lib, dbPath, /*readOnly=*/true);
            db.exec(seabass::infrastructure::onelibrary::oneLibraryKeyPragma(dbPath));
            SqlCipherStatement count(db, "SELECT count(*) FROM cue WHERE content_id = 1");
            assert(count.step());
            if (count.columnInt64(0) != 3) {
                std::cerr << "FAIL: #161: the committed write did not land, cue rows: " << count.columnInt64(0)
                          << "\n";
                return 1;
            }
            SqlCipherStatement rating(db, "SELECT rating, djComment FROM content WHERE content_id = 1");
            assert(rating.step());
            if (rating.columnInt64(0) != 5 || rating.columnText(1) != "checked") {
                std::cerr << "FAIL: #161: the second committed write did not land\n";
                return 1;
            }
        }
        // And the analysis file was not put back: the table write had
        // committed, so undoing the file beside it would leave the two
        // disagreeing.
        if (readWholeFile(extPath) == extBefore) {
            std::cerr << "FAIL: #161: the analysis file was put back although the table write had committed\n";
            return 1;
        }
        std::cout << "case #161 (a read-back that cannot be made is recorded, the write lands, and the next write "
                     "still goes through) OK\n";
    }

    // Issue #161, the other half of the split: a database damaged right
    // after our own write is a FAILED check, not a read-back that could
    // not be made. The database at the path is swapped for unreadable
    // bytes from the before-cue-file-write hook -- after the staleness
    // check and the write connection's open, before the transaction -- so
    // the write commits while the verify connection gets SQLITE_NOTADB
    // when it keys the path. The write method must throw that error (so
    // the save loop rolls the save back from its backup and reports the
    // failure, as before #161) with the result code carried on it, and
    // must NOT record an unmade read-back. Red without the code split:
    // every SQLite error during the check was treated as "could not be
    // made", so this threw nothing and recorded the write as unchecked.
    {
        fs::path scratch = freshScratch();
        fs::path pioneerRoot = scratch / "PIONEER";
        fs::create_directories(pioneerRoot / "rekordbox");
        const std::string dbPath = OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneerRoot));
        {
            SqlCipherLibrary lib;
            SqlCipherDb db(lib, dbPath, /*readOnly=*/false);
            db.exec(seabass::infrastructure::onelibrary::oneLibraryKeyPragma(dbPath));
            db.exec("PRAGMA journal_mode=WAL;");
            db.exec(
                "CREATE TABLE content(content_id integer primary key, title varchar, path varchar, "
                "analysisDataFilePath varchar, rating integer, djComment varchar);");
            db.exec(
                "CREATE TABLE cue(cue_id integer primary key, content_id integer, kind integer, "
                "colorTableIndex integer, cueComment varchar, isActiveLoop integer, inUsec integer, "
                "outUsec integer);");
            db.exec("CREATE TABLE hotCueBankList_cue(hotCueBankList_id integer, cue_id integer, sequenceNo integer);");
            db.exec("INSERT INTO content (content_id, title, path, analysisDataFilePath) VALUES (1, 'Test Track', "
                    "'/Contents/Test Track.mp3', '/PIONEER/USBANLZ/P001/00000001/ANLZ0000.DAT');");
        }
        const fs::path extPath = pioneerRoot / "USBANLZ" / "P001" / "00000001" / "ANLZ0000.EXT";
        fs::create_directories(extPath.parent_path());
        fs::copy_file(pathFromUtf8(SEABASS_SOURCE_DIR) / "tests" / "fixtures" / "anonymized_library" / "rekordbox"
                          / "USBANLZ" / "P009" / "00029C89" / "ANLZ0000.EXT",
                      extPath);

        const std::string filePath = pathToUtf8(scratch / "Contents" / "Test Track.mp3");
        OneLibraryCueWriter writer(pathToUtf8(pioneerRoot));
#if defined(_WIN32)
        // Windows renames no file the writer holds open, so the database is
        // damaged in place instead, from the read-back hook: after the write
        // committed, before the verify connection keys the path. Its first
        // bytes (SQLCipher's salt) overwritten, it reads as NOTADB, as a
        // swapped file does; SQLite opens it sharing reads and writes, so
        // this needs no rename. The bytes are put back below (#161).
        std::string headerBefore;
        writer.setReadBackHook([&dbPath, &headerBefore] {
            if (!headerBefore.empty()) {
                return;
            }
            std::fstream file(pathFromUtf8(dbPath), std::ios::in | std::ios::out | std::ios::binary);
            headerBefore.assign(100, 'x');
            file.read(headerBefore.data(), 100);
            assert(file.gcount() == 100 && "the database's first bytes are read");
            file.seekp(0);
            const std::string damage(100, 'x');
            file.write(damage.data(), 100);
            assert(file.good() && "the database is damaged in place");
        });
#else
        writer.setBeforeCueFileWrite([&dbPath](const std::string &) {
            // The path no longer names this database: what opens it now
            // reads it as NOTADB, not as a lock.
            fs::rename(pathFromUtf8(dbPath), pathFromUtf8(dbPath + ".kept"));
            std::ofstream out(pathFromUtf8(dbPath), std::ios::binary | std::ios::trunc);
            out << "not the database this writer opened";
        });
#endif
        bool threwNotadb = false;
        std::string what;
        try {
            writer.writeCuesForPath(filePath, sampleCues());
        } catch (const OneLibraryReadBackNotMade &e) {
            what = std::string("recorded as unmade instead of thrown: ") + e.what();
        } catch (const SqlCipherError &e) {
            threwNotadb = (e.code() & 0xff) == SQLITE_NOTADB;
            what = e.what();
        } catch (const std::exception &e) {
            what = e.what();
        }
        if (!threwNotadb || !writer.unmadeReadBacks().empty()) {
            std::cerr << "FAIL: #161 damaged database: a database that does not read as one right after the write "
                      << (writer.unmadeReadBacks().empty() ? "threw without the NOTADB code (" + what + ")"
                                                          : "was recorded as an unmade read-back")
                      << ", not thrown as a failed check\n";
            return 1;
        }
        // The write had committed before the check failed -- the rollback
        // is the save loop's to make from its backup, not the writer's to
        // assume nothing landed.
#if defined(_WIN32)
        assert(headerBefore.size() == 100 && "the database was damaged before the read-back");
        {
            std::fstream file(pathFromUtf8(dbPath), std::ios::in | std::ios::out | std::ios::binary);
            file.write(headerBefore.data(), 100);
            assert(file.good() && "the database's first bytes are put back");
        }
#else
        fs::remove(pathFromUtf8(dbPath));
        fs::rename(pathFromUtf8(dbPath + ".kept"), pathFromUtf8(dbPath));
#endif
        {
            SqlCipherLibrary lib;
            SqlCipherDb db(lib, dbPath, /*readOnly=*/true);
            db.exec(seabass::infrastructure::onelibrary::oneLibraryKeyPragma(dbPath));
            SqlCipherStatement count(db, "SELECT count(*) FROM cue WHERE content_id = 1");
            assert(count.step());
            if (count.columnInt64(0) != 3) {
                std::cerr << "FAIL: #161 damaged database: the committed write did not land, cue rows: "
                          << count.columnInt64(0) << "\n";
                return 1;
            }
        }
        std::cout << "case #161 (a database damaged right after the write throws as a failed check with the NOTADB "
                     "code, recorded nowhere as unchecked) OK\n";
    }

    // #296: the staleness checksum is taken over the whole database or
    // not at all. A database that reads only in part is refused at once,
    // not fingerprinted by the part that came.
    {
        fs::path scratch = freshScratch();
        fs::path pioneerRoot = scratch / "PIONEER";
        createFixture(pioneerRoot);
        const fs::path db = pathFromUtf8(OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneerRoot)));
        std::string thrown;
        {
            const seabass::testing::ReadStops stops(db, 10);
            try {
                OneLibraryCueWriter writer(pathToUtf8(pioneerRoot));
            } catch (const std::exception &error) {
                thrown = error.what();
            }
        }
        if (thrown.find("could not be read whole to checksum it") == std::string::npos) {
            std::cerr << "FAIL: a database read only in part was not refused: '" << thrown << "'\n";
            return 1;
        }
        OneLibraryCueWriter whole(pathToUtf8(pioneerRoot));
        std::cout << "case #296 (a database read only in part is not checksummed) OK\n";
    }

    // Case (#444): keptRowFor() and keptRowForId() answer, before a save
    // writes anything, what removeTrackByPathReplacingWith() and
    // removeTrackByIdReplacingWithFile() would do with the kept copy's row.
    // The other spellings differ in letter case. The setups with two
    // spellings on disk need a disk that tells letter case apart and are
    // skipped elsewhere; the rest, case b among them (no file on disk at
    // all), run on every disk.
    // The two halves cover each other: Linux runs these, and Mac and
    // Windows run clean_up_then_delete_test's "a third spelling on disk",
    // which needs a disk that ignores letter case. All three platforms run
    // before a push; either half skipped on every platform would be a fault.
    {
        const fs::path probe = freshScratch();
        std::ofstream(probe / "case.txt") << "x";
        const bool ignoresCase = fs::exists(probe / "CASE.txt");
        using Kept = OneLibraryCueWriter::KeptRowInPlus;
        const auto name = [](Kept kept) {
            switch (kept) {
            case Kept::NoWork:
                return "NoWork";
            case Kept::Fine:
                return "Fine";
            case Kept::NotListed:
                return "NotListed";
            case Kept::RowOfAnotherFile:
                return "RowOfAnotherFile";
            case Kept::CannotTell:
                return "CannotTell";
            }
            return "?";
        };
        // The removed copy is row 1 at /Contents/copy.mp3; `keptRow` is the
        // kept copy's row as stored (none when empty); `files` are put on
        // the stick, `unlookable` made a link loop.
        struct Setup
        {
            std::string what;
            std::string removedRow = "/Contents/copy.mp3";
            std::string keptRow;
            std::vector<std::string> files;
            std::string unlookable;
            Kept expected = Kept::Fine;
            bool removalThrows = false;
            bool twoSpellingsOnDisk = false;
        };
        const std::vector<Setup> setups = {
            {"the removed copy is not listed", "", "/Contents/kept.mp3", {"copy.mp3", "kept.mp3"}, "", Kept::NoWork},
            {"the removed copy is listed only as another file's row", "/Contents/Copy.mp3", "/Contents/kept.mp3",
             {"copy.mp3", "Copy.mp3", "kept.mp3"}, "", Kept::NoWork, false, true},
            {"the kept copy's row names its file", "/Contents/copy.mp3", "/Contents/kept.mp3",
             {"copy.mp3", "kept.mp3"}, "", Kept::Fine},
            {"the kept copy has no row", "/Contents/copy.mp3", "", {"copy.mp3", "kept.mp3"}, "", Kept::NotListed,
             true},
            {"the kept copy's row names another file", "/Contents/copy.mp3", "/Contents/Kept.mp3",
             {"copy.mp3", "kept.mp3", "Kept.mp3"}, "", Kept::RowOfAnotherFile, true, true},
            {"the kept copy's row names nothing, its file is there", "/Contents/copy.mp3", "/Contents/Kept.mp3",
             {"copy.mp3", "kept.mp3"}, "", Kept::RowOfAnotherFile, true, true},
            {"the kept copy's row names a file, the kept file is gone", "/Contents/copy.mp3", "/Contents/Kept.mp3",
             {"copy.mp3", "Kept.mp3"}, "", Kept::RowOfAnotherFile, true, true},
            {"the kept copy's row cannot be looked at", "/Contents/copy.mp3", "/Contents/Kept.mp3",
             {"copy.mp3", "kept.mp3"}, "Kept.mp3", Kept::CannotTell, true, true},
            {"the kept file cannot be looked at", "/Contents/copy.mp3", "/Contents/Kept.mp3", {"copy.mp3", "Kept.mp3"},
             "kept.mp3", Kept::CannotTell, true, true},
            {"every file is gone and the kept row is the kept path spelled otherwise", "/Contents/copy.mp3",
             "/Contents/Kept.mp3", {}, "", Kept::Fine},
            {"the kept file is gone, the removed one is not, the row spelled otherwise", "/Contents/copy.mp3",
             "/Contents/Kept.mp3", {"copy.mp3"}, "", Kept::RowOfAnotherFile, true},
        };
        int failures = 0;
        for (const Setup &setup : setups) {
            if (setup.twoSpellingsOnDisk && ignoresCase) {
                std::cout << "SKIPPED on a disk that ignores letter case: case #444 (" << setup.what << ")\n";
                continue;
            }
            for (const bool byId : {false, true}) {
                if (byId && setup.removedRow != "/Contents/copy.mp3") {
                    continue;  // by id the row is the one chosen, whatever its path
                }
                const fs::path scratch = freshScratch();
                const fs::path pioneerRoot = scratch / "PIONEER";
                createFixture(pioneerRoot);
                fs::create_directories(scratch / "Contents");
                int fileNumber = 0;
                for (const std::string &file : setup.files) {
                    std::ofstream(pathFromUtf8(pathToUtf8(scratch / "Contents") + "/" + file), std::ios::binary)
                        << "audio " << ++fileNumber;
                }
                if (!setup.unlookable.empty()
                    && !seabass::testing::makeUnlookable(pathFromUtf8(pathToUtf8(scratch / "Contents") + "/" + setup.unlookable))) {
                    continue;
                }
                {
                    SqlCipherLibrary lib;
                    const std::string dbPath = OneLibraryCueWriter::dbPathFor(pathToUtf8(pioneerRoot));
                    SqlCipherDb db(lib, dbPath, /*readOnly=*/false);
                    db.exec(oneLibraryKeyPragma(dbPath));
                    db.exec("DELETE FROM content;");
                    if (!setup.removedRow.empty()) {
                        SqlCipherStatement add(db, "INSERT INTO content (content_id, title, path) VALUES (1, 'Copy', ?)");
                        add.bindText(1, setup.removedRow);
                        add.step();
                    }
                    if (!setup.keptRow.empty()) {
                        SqlCipherStatement add(db, "INSERT INTO content (content_id, title, path) VALUES (2, 'Kept', ?)");
                        add.bindText(1, setup.keptRow);
                        add.step();
                    }
                    db.exec("INSERT INTO playlist_content (content_id, playlist_id, sequenceNo) VALUES (1, 99, 0);");
                }
                const std::string removed = pathToUtf8(scratch / "Contents" / "copy.mp3");
                const std::string kept = pathToUtf8(scratch / "Contents" / "kept.mp3");
                const std::string how = setup.what + (byId ? " (by id)" : " (by path)");
                OneLibraryCueWriter writer(pathToUtf8(pioneerRoot));
                const Kept answer = byId ? writer.keptRowForId(1, kept)
                                         : writer.keptRowFor(removed, kept);
                if (answer != setup.expected) {
                    std::cerr << "FAIL: " << how << ": " << name(answer) << ", expected " << name(setup.expected)
                              << "\n";
                    ++failures;
                    continue;
                }
                // The removal itself refuses exactly where the answer is not
                // Fine, and writes nothing then.
                if (setup.expected != Kept::NoWork) {
                    std::string thrown;
                    try {
                        if (byId) {
                            writer.removeTrackByIdReplacingWithFile(1, kept);
                        } else {
                            writer.removeTrackByPathReplacingWith(removed, kept);
                        }
                    } catch (const OneLibrarySurvivorMissing &error) {
                        thrown = error.what();
                    }
                    if (thrown.empty() == setup.removalThrows) {
                        std::cerr << "FAIL: " << how << ": the removal "
                                  << (thrown.empty() ? "went ahead" : "refused: " + thrown) << "\n";
                        ++failures;
                        continue;
                    }
                }
                std::cout << "case #444 (" << how << ": " << name(answer) << ") OK\n";
            }
        }
        // Nothing to remove: a row id that is not there, and a kept copy
        // whose path leads to the removed copy's own row.
        {
            const fs::path scratch = freshScratch();
            const fs::path pioneerRoot = scratch / "PIONEER";
            createFixture(pioneerRoot);  // row 1 at /Contents/Test Track.mp3
            OneLibraryCueWriter writer(pathToUtf8(pioneerRoot));
            const std::string listed = pathToUtf8(scratch / "Contents" / "Test Track.mp3");
            const std::string otherCase = pathToUtf8(scratch / "Contents" / "test track.mp3");
            const Kept noRow = writer.keptRowForId(7, listed);
            const Kept sameRow = writer.keptRowFor(listed, otherCase);
            const Kept sameRowById = writer.keptRowForId(1, otherCase);
            if (noRow != Kept::NoWork || sameRow != Kept::NoWork || sameRowById != Kept::NoWork) {
                std::cerr << "FAIL: nothing to remove read as " << name(noRow) << ", " << name(sameRow) << ", "
                          << name(sameRowById) << "\n";
                ++failures;
            } else {
                std::cout << "case #444 (no such row, and both copies on one row: NoWork) OK\n";
            }
        }
        if (failures != 0) {
            return 1;
        }
    }

    if (writesForTheUnlistedTwin() + rowsOfAnotherSpelling() != 0) {
        return 1;
    }

    std::cout << "All onelibrary_cue_writer_test cases passed.\n";
    return 0;
}
