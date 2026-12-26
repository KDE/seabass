// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// #452: a OneLibrary cue save keeps the cue_id of every cue still there
// after it, so the hot cue bank lists (hotCueBankList_cue, which name a
// cue by its cue_id) keep holding it. A cue that goes while a bank holds
// it takes its link along, and that is said.
//
// writer: the writer alone on a small built database. The same cues
// written again, then moved a few ms (hot cue by its slot, memory cue by
// order), keep every cue_id and every link, and nothing is said; a pad
// removed takes its link, the others keep theirs, and droppedBankLinks()
// names the pad.
//
// memory: a memory cue does not take another's row by order when they
// are far apart (a cue replaced, as many as before); within 60 ms it does,
// and a move the list names keeps its row however far.
// microseconds: a table holding 4.000260 and 7.000431, the list 4.000 and
// 7.000, keeps both rows; 7.000 and 9.000 keeps one, and says the other.
// swapped: pads A and B swap places, and each bank keeps its moment; a
// pad set again at a new moment keeps its row.
// loop-flag: a row with an out after its in is a loop, as the reader
// takes it, flagged or not; a move keeps a memory loop's row apart from a
// memory cue's at the same place.
// colours: a cue's colour index is the row's it keeps, a new cue's 0.
// orphan-link: a new cue's cue_id is above any a bank link names.
// two-rows: rows written as one with different tables; the row dropping
// the highest cue_id does not hand it to the other's new row, and the
// write passes its read-back.
//
// save: Align Cue Points through the real save loop on a copy of the
// anonymized fixture, whose row 392 holds pads B and E in its table that
// its analysis file does not. With bank links planted on pads A, B and C,
// aligning 392 (pad A moved 3 ms) keeps the cue_ids of A, C, D and the
// memory cue and the links of A and C; B and E go, with B's link, and the
// summary says pad B left a hot cue bank and says nothing of E. On the
// real 22-column table: pad A, moved, has its frame, block and beat loop
// columns reset; a row in the same place keeps them. Undo Last Save puts
// B and its bank link back.
//
//   onelibrary_cue_bank_links_test writer | memory | microseconds | swapped | loop-flag | colours | orphan-link | two-rows
//   onelibrary_cue_bank_links_test save <tests/fixtures/anonymized_library>

#include <cstdint>
#include <filesystem>
#include <iostream>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

#include "application/ports/cancellation_token.hpp"
#include "application/ports/progress_reporter.hpp"
#include "domain/onelibrary_cue_table.hpp"
#include "domain/track.hpp"
#include "gui/edit/changes/align_cues_change.hpp"
#include "gui/edit/changes/restore_backups_change.hpp"
#include "gui/edit/save_context.hpp"
#include "gui/edit/save_loop.hpp"
#include "gui/qt_path.hpp"
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "infrastructure/onelibrary/onelibrary_key.hpp"
#include "infrastructure/onelibrary/onelibrary_reader.hpp"
#include "infrastructure/onelibrary/sqlcipher_dyn.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/rekordbox_cue_writer.hpp"
#include "scratch_path.hpp"

using namespace seabass;
using namespace seabass::gui;
using seabass::domain::CuePoint;
namespace fs = std::filesystem;
namespace ol = seabass::infrastructure::onelibrary;

namespace
{

int failures = 0;

void check(bool ok, const std::string &what)
{
    if (!ok) {
        std::cerr << "FAIL: " << what << "\n";
        ++failures;
    }
}

struct Db
{
    ol::SqlCipherLibrary lib;
    ol::SqlCipherDb db;
    Db(const std::string &pioneer, bool readOnly) : db(lib, ol::OneLibraryCueWriter::dbPathFor(pioneer), readOnly)
    {
        db.exec(ol::oneLibraryKeyPragma(ol::OneLibraryCueWriter::dbPathFor(pioneer)));
    }
};

// cue_id by (kind, inUsec) for one content row.
std::map<std::pair<int64_t, int64_t>, int64_t> cueIds(const std::string &pioneer, int64_t contentId)
{
    Db d(pioneer, /*readOnly=*/true);
    ol::SqlCipherStatement select(d.db, "SELECT kind, inUsec, cue_id FROM cue WHERE content_id = ?");
    select.bindInt64(1, contentId);
    std::map<std::pair<int64_t, int64_t>, int64_t> ids;
    while (select.step()) {
        ids[{select.columnInt64(0), select.columnInt64(1)}] = select.columnInt64(2);
    }
    return ids;
}

std::vector<int64_t> idsOf(const std::map<std::pair<int64_t, int64_t>, int64_t> &byPlace)
{
    std::vector<int64_t> ids;
    for (const auto &[place, id] : byPlace) {
        ids.push_back(id);
    }
    return ids;
}

std::multiset<int64_t> bankLinks(const std::string &pioneer)
{
    Db d(pioneer, /*readOnly=*/true);
    ol::SqlCipherStatement select(d.db, "SELECT cue_id FROM hotCueBankList_cue");
    std::multiset<int64_t> ids;
    while (select.step()) {
        ids.insert(select.columnInt64(0));
    }
    return ids;
}

void link(const std::string &pioneer, int64_t bank, int64_t cueId, int64_t sequenceNo)
{
    Db d(pioneer, /*readOnly=*/false);
    d.db.exec("INSERT INTO hotCueBankList_cue (hotCueBankList_id, cue_id, sequenceNo) VALUES (" + std::to_string(bank)
              + ", " + std::to_string(cueId) + ", " + std::to_string(sequenceNo) + ");");
}

std::string joined(const std::vector<std::string> &lines)
{
    std::string all;
    for (const auto &line : lines) {
        all += (all.empty() ? "" : " | ") + line;
    }
    return all;
}

// A scratch stick holding a small exportLibrary.db: content row 1 (and 2,
// of the same audio file, with `secondRow`; no analysis file named), and
// empty cue and bank tables.
struct SmallStick
{
    fs::path scratch;
    std::string pioneer;
    std::string filePath;
};

SmallStick smallStick(const std::string &name, bool secondRow = false)
{
    SmallStick stick;
    stick.scratch = testing::scratchRoot() / ("seabass_onelibrary_cue_bank_links_" + name);
    fs::remove_all(stick.scratch);
    const fs::path pioneerRoot = stick.scratch / "PIONEER";
    fs::create_directories(pioneerRoot / "rekordbox");
    stick.pioneer = pathToUtf8(pioneerRoot);
    Db d(stick.pioneer, /*readOnly=*/false);
    d.db.exec("CREATE TABLE content(content_id integer primary key, title varchar, path varchar, "
              "bpmx100 integer, key_id integer, image_id integer);");
    d.db.exec("CREATE TABLE cue(cue_id integer primary key, content_id integer, kind integer, "
              "colorTableIndex integer, cueComment varchar, isActiveLoop integer, inUsec integer, "
              "outUsec integer);");
    d.db.exec("CREATE TABLE hotCueBankList_cue(hotCueBankList_id integer, cue_id integer, sequenceNo integer);");
    d.db.exec("CREATE TABLE playlist_content(content_id integer, playlist_id integer, sequenceNo integer);");
    d.db.exec("INSERT INTO content (content_id, title, path) VALUES (1, 'Test Track', '/Contents/Test Track.mp3');");
    if (secondRow) {
        d.db.exec("INSERT INTO content (content_id, title, path) VALUES (2, 'Test Track', '/Contents/Test Track.mp3');");
    }
    stick.filePath = pathToUtf8(stick.scratch / "Contents" / "Test Track.mp3");
    return stick;
}

// Writes `cues` to content row 1 alone, with `moved`, and returns what the
// writer said was dropped.
std::vector<std::string> writeRow1(const SmallStick &stick, const std::vector<CuePoint> &cues,
                                   const std::vector<seabass::infrastructure::rekordbox::MovedCue> &moved = {})
{
    ol::OneLibraryCueWriter writer(stick.pioneer);
    writer.writeCuesForContents({1}, cues, moved);
    return writer.droppedBankLinks();
}

void exec(const SmallStick &stick, const std::string &sql)
{
    Db d(stick.pioneer, /*readOnly=*/false);
    d.db.exec(sql);
}

// Memory cues at 4 s and 7 s, the one at 4 s in a bank.
int memoryCase()
{
    const SmallStick stick = smallStick("memory");
    const CuePoint at4{CuePoint::Kind::Memory, 0, 4000.0, "", ""};
    const CuePoint at7{CuePoint::Kind::Memory, 0, 7000.0, "", ""};
    const CuePoint at90{CuePoint::Kind::Memory, 0, 90000.0, "", ""};
    const CuePoint at30{CuePoint::Kind::Memory, 0, 30000.0, "", ""};
    writeRow1(stick, {at4, at7});
    const auto first = cueIds(stick.pioneer, 1);
    const int64_t id4 = first.at({0, 4000000});
    const int64_t id7 = first.at({0, 7000000});
    link(stick.pioneer, 1, id4, 1);

    // 7 s and 90 s, as many as before: 7 s keeps its row, 90 s is a new
    // cue, not the 4 s row moved 86 s, and the bank's 4 s cue is said gone.
    auto dropped = writeRow1(stick, {at7, at90});
    auto ids = cueIds(stick.pioneer, 1);
    check(ids.count({0, 7000000}) && ids.at({0, 7000000}) == id7, "the cue at 7 s keeps its row");
    check(ids.count({0, 90000000}) && ids.at({0, 90000000}) != id4, "the cue at 90 s does not take the 4 s cue's row");
    check(bankLinks(stick.pioneer).empty(), "the bank no longer holds a cue at 90 s it never held");
    check(dropped.size() == 1 && dropped[0] == "memory cue at 0:04.000", "the 4 s cue is said gone: " + joined(dropped));

    // A cue moved within the tolerance keeps its row by order: 7 s to
    // 7.040 s, 90 s stays.
    link(stick.pioneer, 1, id7, 1);
    CuePoint at7040 = at7;
    at7040.positionMs = 7040.0;
    dropped = writeRow1(stick, {at7040, at90});
    ids = cueIds(stick.pioneer, 1);
    check(ids.count({0, 7040000}) && ids.at({0, 7040000}) == id7, "a cue moved 40 ms keeps its row");
    check(dropped.empty() && bankLinks(stick.pioneer).count(id7) == 1, "and its bank link: " + joined(dropped));

    // A move the list names keeps its row however far: 7.040 s to 30 s.
    seabass::infrastructure::rekordbox::MovedCue move;
    move.hot = false;
    move.fromMs = 7040;
    move.toMs = 30000;
    dropped = writeRow1(stick, {at30, at90}, {move});
    ids = cueIds(stick.pioneer, 1);
    check(ids.count({0, 30000000}) && ids.at({0, 30000000}) == id7, "a named move keeps its row, 23 s away");
    check(dropped.empty() && bankLinks(stick.pioneer).count(id7) == 1, "and its link: " + joined(dropped));

    // Without the move named, 30 s back to 7 s is a new cue.
    dropped = writeRow1(stick, {at7, at90});
    ids = cueIds(stick.pioneer, 1);
    check(ids.count({0, 7000000}) && ids.at({0, 7000000}) != id7, "an unnamed move of 23 s is a new cue");
    check(dropped.size() == 1 && bankLinks(stick.pioneer).empty(), "and the link is said gone: " + joined(dropped));
    fs::remove_all(stick.scratch);
    std::cout << "memory case done\n";
    return 0;
}

// A table holding microseconds, the list whole milliseconds.
int microsecondsCase()
{
    const SmallStick stick = smallStick("microseconds");
    exec(stick, "INSERT INTO cue (cue_id, content_id, kind, colorTableIndex, isActiveLoop, inUsec, outUsec) VALUES "
                "(1, 1, 0, 0, 0, 4000260, 4000260), (2, 1, 0, 0, 0, 7000431, 7000431);");
    link(stick.pioneer, 1, 1, 1);
    link(stick.pioneer, 1, 2, 2);
    const CuePoint at4{CuePoint::Kind::Memory, 0, 4000.0, "", ""};
    const CuePoint at7{CuePoint::Kind::Memory, 0, 7000.0, "", ""};
    const CuePoint at9{CuePoint::Kind::Memory, 0, 9000.0, "", ""};
    auto dropped = writeRow1(stick, {at4, at7});
    auto ids = cueIds(stick.pioneer, 1);
    check(ids.count({0, 4000000}) && ids.at({0, 4000000}) == 1 && ids.count({0, 7000000}) && ids.at({0, 7000000}) == 2,
          "4.000260 and 7.000431 written as 4.000 and 7.000 keep their rows");
    check(dropped.empty() && bankLinks(stick.pioneer) == std::multiset<int64_t>{1, 2}, "and their links: " + joined(dropped));

    exec(stick, "UPDATE cue SET inUsec = inUsec + 260, outUsec = outUsec + 260 WHERE cue_id = 1;");
    exec(stick, "UPDATE cue SET inUsec = inUsec + 431, outUsec = outUsec + 431 WHERE cue_id = 2;");
    dropped = writeRow1(stick, {at7, at9});
    ids = cueIds(stick.pioneer, 1);
    check(ids.count({0, 7000000}) && ids.at({0, 7000000}) == 2, "7.000431 written as 7.000 keeps its row");
    check(ids.count({0, 9000000}) && ids.at({0, 9000000}) != 1, "9.000 does not take 4.000260's row");
    check(bankLinks(stick.pioneer) == std::multiset<int64_t>{2}, "the bank keeps the 7 s cue alone");
    check(dropped.size() == 1 && dropped[0] == "memory cue at 0:04.000", "the 4 s cue is said gone: " + joined(dropped));
    fs::remove_all(stick.scratch);
    std::cout << "microseconds case done\n";
    return 0;
}

// Pads A and B swap places: each bank keeps the moment the DJ put in it.
int swappedPadsCase()
{
    const SmallStick stick = smallStick("swapped");
    const CuePoint a1{CuePoint::Kind::Hot, 1, 1000.0, "", ""};
    const CuePoint b5{CuePoint::Kind::Hot, 2, 5000.0, "", ""};
    writeRow1(stick, {a1, b5});
    const auto first = cueIds(stick.pioneer, 1);
    const int64_t idAt1 = first.at({1, 1000000});
    const int64_t idAt5 = first.at({2, 5000000});
    link(stick.pioneer, 1, idAt1, 1);
    link(stick.pioneer, 2, idAt5, 1);
    CuePoint a5 = a1;
    a5.positionMs = 5000.0;
    CuePoint b1 = b5;
    b1.positionMs = 1000.0;
    auto dropped = writeRow1(stick, {a5, b1});
    auto ids = cueIds(stick.pioneer, 1);
    check(ids.count({2, 1000000}) && ids.at({2, 1000000}) == idAt1, "the cue at 1 s keeps its row on pad B");
    check(ids.count({1, 5000000}) && ids.at({1, 5000000}) == idAt5, "the cue at 5 s keeps its row on pad A");
    check(dropped.empty() && bankLinks(stick.pioneer).size() == 2, "both links stay: " + joined(dropped));

    // Pad B set again at 9 s (its moment gone): the pad keeps its row.
    CuePoint b9 = b1;
    b9.positionMs = 9000.0;
    dropped = writeRow1(stick, {a5, b9});
    ids = cueIds(stick.pioneer, 1);
    check(ids.count({2, 9000000}) && ids.at({2, 9000000}) == idAt1, "pad B set again keeps its row");
    check(dropped.empty(), "and nothing is said: " + joined(dropped));
    fs::remove_all(stick.scratch);
    std::cout << "swapped pads case done\n";
    return 0;
}

// Two rows written as one, their tables differing: row 1 holds the
// highest cue_id and loses it, row 2 gains a cue. The new row must not
// take the cue_id going away, and the save must pass its read-back.
int twoRowsCase()
{
    const SmallStick stick = smallStick("two_rows", /*secondRow=*/true);
    exec(stick, "INSERT INTO cue (cue_id, content_id, kind, colorTableIndex, isActiveLoop, inUsec, outUsec) VALUES "
                "(1, 1, 1, 0, 0, 1000000, 1000000), (2, 1, 2, 0, 0, 5000000, 5000000);");
    const CuePoint a1{CuePoint::Kind::Hot, 1, 1000.0, "", ""};
    try {
        ol::OneLibraryCueWriter writer(stick.pioneer);
        writer.writeCuesForContents({1, 2}, {a1});
        const auto row1 = cueIds(stick.pioneer, 1);
        const auto row2 = cueIds(stick.pioneer, 2);
        check(row1.size() == 1 && row1.at({1, 1000000}) == 1, "row 1 keeps pad A's row");
        check(row2.size() == 1 && row2.count({1, 1000000}) && row2.at({1, 1000000}) != 2,
              "row 2's new pad A does not take cue_id 2, going from row 1");
    } catch (const std::exception &e) {
        check(false, std::string("the write passes its read-back: ") + e.what());
    }
    fs::remove_all(stick.scratch);
    std::cout << "two rows case done\n";
    return 0;
}

// A row is a loop as the reader takes one: flagged, or an out after its
// in. A memory loop stored with no flag (4 s to 6 s, beat loop 4), written
// back as a cue at 4 s, keeps its row and loses its beat loop length.
// And a move names a loop or a cue: a memory cue and a memory loop at one
// place, both moved, each keep their own row and bank link.
int loopFlagCase()
{
    {
        const SmallStick stick = smallStick("loop_unflagged");
        exec(stick, "ALTER TABLE cue ADD COLUMN beatLoopNumerator integer;");
        exec(stick, "INSERT INTO cue (cue_id, content_id, kind, colorTableIndex, isActiveLoop, inUsec, outUsec, "
                    "beatLoopNumerator) VALUES (1, 1, 0, 0, 0, 4000000, 6000000, 4);");
        const CuePoint at4{CuePoint::Kind::Memory, 0, 4000.0, "", ""};
        writeRow1(stick, {at4});
        // Closed before the folder goes: Windows removes no open file.
        {
            Db d(stick.pioneer, /*readOnly=*/true);
            ol::SqlCipherStatement select(d.db, "SELECT cue_id, outUsec, beatLoopNumerator IS NULL FROM cue");
            check(select.step() && select.columnInt64(0) == 1 && select.columnInt64(1) == 4000000,
                  "the unflagged loop written back as a cue keeps its row, out at its in");
            check(select.columnInt64(2) == 1, "and its beat loop length is reset, as the loop is gone");
        }
        fs::remove_all(stick.scratch);
    }
    {
        const SmallStick stick = smallStick("loop_moved");
        // The loop's row first, so a rule blind to the flag finds it first.
        exec(stick, "INSERT INTO cue (cue_id, content_id, kind, colorTableIndex, isActiveLoop, inUsec, outUsec) VALUES "
                    "(1, 1, 0, 0, 1, 4000000, 6000000), (2, 1, 0, 0, 0, 4000000, 4000000);");
        link(stick.pioneer, 1, 1, 1);
        link(stick.pioneer, 2, 2, 1);
        CuePoint cue{CuePoint::Kind::Memory, 0, 20000.0, "", ""};
        CuePoint loop{CuePoint::Kind::Memory, 0, 30000.0, "", ""};
        loop.isLoop = true;
        loop.loopEndMs = 32000.0;
        seabass::infrastructure::rekordbox::MovedCue cueMove;
        cueMove.fromMs = 4000;
        cueMove.toMs = 20000;
        seabass::infrastructure::rekordbox::MovedCue loopMove;
        loopMove.isLoop = true;
        loopMove.fromMs = 4000;
        loopMove.fromLoopEndMs = 6000;
        loopMove.toMs = 30000;
        loopMove.toLoopEndMs = 32000;
        const auto dropped = writeRow1(stick, {cue, loop}, {cueMove, loopMove});
        const auto ids = cueIds(stick.pioneer, 1);
        check(ids.count({0, 20000000}) && ids.at({0, 20000000}) == 2, "the moved cue keeps the cue's row");
        check(ids.count({0, 30000000}) && ids.at({0, 30000000}) == 1, "the moved loop keeps the loop's row");
        check(dropped.empty() && bankLinks(stick.pioneer) == std::multiset<int64_t>{1, 2},
              "both links stay on their own cue: " + joined(dropped));
        fs::remove_all(stick.scratch);
    }
    std::cout << "loop flag case done\n";
    return 0;
}

// colorTableIndex by (kind, inUsec) for content row 1.
std::map<std::pair<int64_t, int64_t>, int64_t> colours(const std::string &pioneer)
{
    Db d(pioneer, /*readOnly=*/true);
    ol::SqlCipherStatement select(d.db, "SELECT kind, inUsec, colorTableIndex FROM cue WHERE content_id = 1");
    std::map<std::pair<int64_t, int64_t>, int64_t> byPlace;
    while (select.step()) {
        byPlace[{select.columnInt64(0), select.columnInt64(1)}] = select.columnInt64(2);
    }
    return byPlace;
}

// A cue's colour index is the row's it is written over, and a new cue's
// is 0: a memory cue replaced far away does not take the old one's colour,
// and pads that swap places keep their colours with their moments.
int coloursCase()
{
    {
        const SmallStick stick = smallStick("colours_memory");
        exec(stick, "INSERT INTO cue (cue_id, content_id, kind, colorTableIndex, isActiveLoop, inUsec, outUsec) VALUES "
                    "(1, 1, 0, 6, 0, 4000000, 4000000), (2, 1, 0, 7, 0, 7000000, 7000000);");
        writeRow1(stick, {CuePoint{CuePoint::Kind::Memory, 0, 7000.0, "", ""},
                          CuePoint{CuePoint::Kind::Memory, 0, 90000.0, "", ""}});
        const auto c = colours(stick.pioneer);
        check(c.count({0, 7000000}) && c.at({0, 7000000}) == 7, "the cue at 7 s keeps its colour");
        check(c.count({0, 90000000}) && c.at({0, 90000000}) == 0, "the new cue at 90 s gets 0, not the 4 s cue's colour");
        fs::remove_all(stick.scratch);
    }
    {
        const SmallStick stick = smallStick("colours_swapped");
        exec(stick, "INSERT INTO cue (cue_id, content_id, kind, colorTableIndex, isActiveLoop, inUsec, outUsec) VALUES "
                    "(1, 1, 1, 3, 0, 1000000, 1000000), (2, 1, 2, 4, 0, 5000000, 5000000);");
        writeRow1(stick, {CuePoint{CuePoint::Kind::Hot, 1, 5000.0, "", ""}, CuePoint{CuePoint::Kind::Hot, 2, 1000.0, "", ""}});
        const auto c = colours(stick.pioneer);
        check(c.count({2, 1000000}) && c.at({2, 1000000}) == 3, "the cue at 1 s keeps its colour on pad B");
        check(c.count({1, 5000000}) && c.at({1, 5000000}) == 4, "the cue at 5 s keeps its colour on pad A");
        fs::remove_all(stick.scratch);
    }
    std::cout << "colours case done\n";
    return 0;
}

// A bank link left naming cue_id 3, which no cue has (an orphan): a new
// cue does not get cue_id 3, so it does not appear in that bank.
int orphanLinkCase()
{
    const SmallStick stick = smallStick("orphan_link");
    exec(stick, "INSERT INTO cue (cue_id, content_id, kind, colorTableIndex, isActiveLoop, inUsec, outUsec) VALUES "
                "(1, 1, 1, 0, 0, 1000000, 1000000), (2, 1, 2, 0, 0, 5000000, 5000000);");
    link(stick.pioneer, 1, 3, 1);
    writeRow1(stick, {CuePoint{CuePoint::Kind::Hot, 1, 1000.0, "", ""}, CuePoint{CuePoint::Kind::Hot, 2, 5000.0, "", ""},
                      CuePoint{CuePoint::Kind::Hot, 3, 9000.0, "", ""}});
    const auto ids = cueIds(stick.pioneer, 1);
    check(ids.count({3, 9000000}) && ids.at({3, 9000000}) > 3, "the new pad C gets a cue_id above the orphan link's 3");
    fs::remove_all(stick.scratch);
    std::cout << "orphan link case done\n";
    return 0;
}

int writerCase()
{
    const SmallStick stick = smallStick("writer");
    const std::string &pioneer = stick.pioneer;
    const std::string &filePath = stick.filePath;
    const fs::path &scratch = stick.scratch;
    const CuePoint padA{CuePoint::Kind::Hot, 1, 1000.0, "", "drop"};
    const CuePoint padB{CuePoint::Kind::Hot, 2, 5500.0, "", ""};
    const CuePoint memory{CuePoint::Kind::Memory, 0, 12000.0, "", ""};
    {
        ol::OneLibraryCueWriter writer(pioneer);
        writer.writeCuesForPath(filePath, {padA, padB, memory});
    }
    const auto first = cueIds(pioneer, 1);
    check(first.size() == 3, "three cue rows written");
    if (first.size() != 3) {
        return 1;
    }
    const int64_t idA = first.at({1, 1000000});
    const int64_t idB = first.at({2, 5500000});
    const int64_t idMemory = first.at({0, 12000000});
    // A in two banks, B and the memory cue in one.
    link(pioneer, 1, idA, 1);
    link(pioneer, 2, idA, 1);
    link(pioneer, 1, idB, 2);
    link(pioneer, 1, idMemory, 3);
    const std::multiset<int64_t> linked = bankLinks(pioneer);

    // The same cues again, as an unrelated save writes them.
    {
        ol::OneLibraryCueWriter writer(pioneer);
        writer.writeCuesForPath(filePath, {padA, padB, memory});
        check(writer.droppedBankLinks().empty(), "the same cues again drop nothing: " + joined(writer.droppedBankLinks()));
    }
    check(cueIds(pioneer, 1) == first, "the same cues again keep every cue_id");
    check(bankLinks(pioneer) == linked, "and every bank link");

    // Moved a few ms: the pad by its slot, the memory cue by order.
    CuePoint padAMoved = padA;
    padAMoved.positionMs += 3.0;
    CuePoint memoryMoved = memory;
    memoryMoved.positionMs -= 2.0;
    {
        ol::OneLibraryCueWriter writer(pioneer);
        writer.writeCuesForPath(filePath, {padAMoved, padB, memoryMoved});
        check(writer.droppedBankLinks().empty(), "moved cues drop nothing: " + joined(writer.droppedBankLinks()));
    }
    const auto moved = cueIds(pioneer, 1);
    check(moved.size() == 3 && moved.count({1, 1003000}) && moved.at({1, 1003000}) == idA,
          "pad A moved 3 ms keeps its cue_id");
    check(moved.count({0, 11998000}) && moved.at({0, 11998000}) == idMemory, "the memory cue moved keeps its cue_id");
    check(moved.count({2, 5500000}) && moved.at({2, 5500000}) == idB, "pad B keeps its cue_id");
    check(bankLinks(pioneer) == linked, "every bank link stays through the move");

    // Pad B removed: its link goes, the others stay, and it is said.
    {
        ol::OneLibraryCueWriter writer(pioneer);
        writer.writeCuesForPath(filePath, {padAMoved, memoryMoved});
        const auto &dropped = writer.droppedBankLinks();
        check(dropped.size() == 1, "one cue left a bank: " + joined(dropped));
        check(dropped.size() == 1 && dropped[0] == "pad B at 0:05.500", "it names pad B: " + joined(dropped));
    }
    const auto removed = cueIds(pioneer, 1);
    check(idsOf(removed) == std::vector<int64_t>{idMemory, idA} || idsOf(removed) == std::vector<int64_t>{idA, idMemory},
          "pad A and the memory cue keep their cue_ids");
    std::multiset<int64_t> expected = linked;
    expected.erase(idB);
    check(bankLinks(pioneer) == expected, "pad B's link went and the others stayed");

    // An added pad is a new row; the rest keep theirs.
    const CuePoint padC{CuePoint::Kind::Hot, 3, 20000.0, "", ""};
    {
        ol::OneLibraryCueWriter writer(pioneer);
        writer.writeCuesForPath(filePath, {padAMoved, memoryMoved, padC});
        check(writer.droppedBankLinks().empty(), "an added pad drops nothing");
    }
    const auto added = cueIds(pioneer, 1);
    check(added.size() == 3 && added.at({1, 1003000}) == idA && added.at({0, 11998000}) == idMemory
              && added.count({3, 20000000}) && added.at({3, 20000000}) != idB,
          "the added pad is a new row, the others keep theirs");
    check(bankLinks(pioneer) == expected, "and the links stay");

    fs::remove_all(scratch);
    std::cout << "writer case done\n";
    return 0;
}

int saveCase(const std::string &fixture)
{
    const fs::path stick = testing::scratchRoot() / "seabass_onelibrary_cue_bank_links_save";
    fs::remove_all(stick);
    const fs::path pioneerDir = stick / "PIONEER";
    fs::create_directories(stick);
    // A copy: opening the fixture's database in place would drop its -shm/-wal.
    fs::copy(pathFromUtf8(fixture) / "rekordbox", pioneerDir, fs::copy_options::recursive);
    const std::string pioneer = pathToUtf8(pioneerDir);

    domain::Track row392;
    bool found = false;
    for (const auto &t : ol::OneLibraryReader(pioneer).readAll()) {
        if (t.sourceId == "392") {
            row392 = t;
            found = true;
        }
    }
    check(found, "the fixture has content row 392");
    if (!found) {
        return 1;
    }
    int64_t padA = 0;
    int64_t padB = 0;
    int64_t padC = 0;
    std::set<int64_t> others;  // D and the memory cue: in the file, no link
    std::set<int64_t> padE;
    const ol::OneLibraryCueTables tablesBefore(pioneer);
    for (const auto &e : tablesBefore.of(392)) {
        if (e.kind == 1) {
            padA = e.cueId;
        } else if (e.kind == 2) {
            padB = e.cueId;
        } else if (e.kind == 3) {
            padC = e.cueId;
        } else if (e.kind == 5) {
            padE.insert(e.cueId);
        } else {
            others.insert(e.cueId);
        }
    }
    check(padA != 0 && padB != 0 && padC != 0 && padE.size() == 1 && others.size() == 2,
          "392's table holds pads A to E and a memory cue");
    if (padA == 0 || padB == 0 || padC == 0) {
        return 1;
    }
    link(pioneer, 1, padA, 1);
    link(pioneer, 1, padB, 2);
    link(pioneer, 2, padC, 1);

    // The real table: 22 columns, 14 of them places Seabass does not
    // compute, one spelled with a capital (OutFileOffsetInBlock). Filled on every row of 392, as a writer that computes them
    // would.
    const std::vector<std::string> placeColumns = {
        "in150FramePerSec", "inMpegFrameNumber", "inMpegAbs", "inDecodingStartFramePosition", "inFileOffsetInBlock",
        "inNumberOfSampleInBlock", "out150FramePerSec", "outMpegFrameNumber", "outMpegAbs",
        "outDecodingStartFramePosition", "OutFileOffsetInBlock", "outNumberOfSampleInBlock", "beatLoopNumerator",
        "beatLoopDenominator"};
    {
        Db d(pioneer, /*readOnly=*/false);
        std::set<std::string> columns;
        ol::SqlCipherStatement info(d.db, "PRAGMA table_info(cue)");
        while (info.step()) {
            columns.insert(info.columnText(1));
        }
        check(columns.size() == 22, "the fixture's cue table has 22 columns, got " + std::to_string(columns.size()));
        std::string set;
        for (const std::string &column : placeColumns) {
            check(columns.count(column) == 1, "the fixture's cue table has " + column);
            set += (set.empty() ? "" : ", ") + column + " = 7";
        }
        d.db.exec("UPDATE cue SET " + set + " WHERE content_id = 392;");
    }
    // Each row's place (kind, inUsec, outUsec, isActiveLoop) and whether
    // every place column is 7, or every one NULL.
    struct Placed
    {
        int64_t kind, in, out, loop;
        bool allSeven, allNull;
    };
    const auto placed = [&](int64_t cueId) {
        Db d(pioneer, /*readOnly=*/true);
        std::string sevens;
        std::string nulls;
        for (const std::string &column : placeColumns) {
            sevens += (sevens.empty() ? "" : " AND ") + column + " = 7";
            nulls += (nulls.empty() ? "" : " AND ") + column + " IS NULL";
        }
        ol::SqlCipherStatement select(d.db, "SELECT kind, inUsec, outUsec, ifnull(isActiveLoop, 0), (" + sevens + "), ("
                                                + nulls + ") FROM cue WHERE cue_id = ?");
        select.bindInt64(1, cueId);
        Placed p{-1, -1, -1, -1, false, false};
        if (select.step()) {
            p = {select.columnInt64(0), select.columnInt64(1), select.columnInt64(2), select.columnInt64(3),
                 select.columnInt64(4) == 1, select.columnInt64(5) == 1};
        }
        return p;
    };
    std::map<int64_t, Placed> placedBefore;
    for (int64_t id : others) {
        placedBefore[id] = placed(id);
    }
    placedBefore[padA] = placed(padA);
    placedBefore[padC] = placed(padC);
    const auto rowsBefore = [&]() {
        Db d(pioneer, /*readOnly=*/true);
        ol::SqlCipherStatement select(d.db, "SELECT cue_id, kind, inUsec, outUsec, ifnull(beatLoopNumerator, -1) FROM cue "
                                            "WHERE content_id = 392 ORDER BY cue_id");
        std::vector<std::vector<int64_t>> rows;
        while (select.step()) {
            rows.push_back({select.columnInt64(0), select.columnInt64(1), select.columnInt64(2), select.columnInt64(3),
                            select.columnInt64(4)});
        }
        return rows;
    };
    const auto tableBeforeSave = rowsBefore();
    const std::multiset<int64_t> linksBeforeSave = bankLinks(pioneer);

    std::vector<CuePoint> aligned = row392.cues;
    bool movedA = false;
    for (CuePoint &cue : aligned) {
        if (cue.kind == CuePoint::Kind::Hot && cue.hotCueNumber == 1) {
            cue.positionMs += 3.0;
            movedA = true;
        }
    }
    check(movedA, "392's analysis file has pad A");

    const QString pioneerQ = pathToQString(pioneerDir);
    application::CancellationToken token;
    // Ended before the stick is deleted: it keeps Seabass/seabass.log open,
    // and Windows deletes no open file.
    auto ctx = std::make_unique<SaveContext>(token, application::NullProgressReporter::instance(), nullptr, pioneerQ,
                                             QString());
    auto change = std::make_shared<AlignCuesChange>(pioneerQ, row392, aligned, 0.0, 1);
    const SaveLoopResult result = runSaveLoop({change}, *ctx);
    check(result.error.isEmpty() && result.appliedIds.size() == 1, "the alignment saves: " + result.error.toStdString());
    check(!ctx->backupIdOf(ol::OneLibraryCueWriter::dbPathFor(pioneer)).empty(), "exportLibrary.db is backed up first");

    std::set<int64_t> after;
    const ol::OneLibraryCueTables tablesAfter(pioneer);
    for (const auto &e : tablesAfter.of(392)) {
        after.insert(e.cueId);
    }
    std::set<int64_t> kept = others;
    kept.insert(padA);
    kept.insert(padC);
    check(after == kept, "A, C, D and the memory cue keep their cue_ids, B and E are gone");
    const std::multiset<int64_t> links = bankLinks(pioneer);
    check(links.count(padA) == 1 && links.count(padC) == 1, "pads A and C are still in their banks");
    check(links.count(padB) == 0, "pad B's link went with it");

    const QString notes = result.notes.join(QStringLiteral(" | "));
    check(result.notes.size() == 1, "one summary note: " + notes.toStdString());
    check(notes.contains(QStringLiteral("hot cue bank")) && notes.contains(QStringLiteral("pad B at 1:07.751")),
          "the summary says pad B left a hot cue bank: " + notes.toStdString());
    check(!notes.contains(QStringLiteral("pad E")), "and nothing of pad E, which no bank held: " + notes.toStdString());

    // Pad A moved 3 ms: its place columns are reset, as a new row's are.
    // A row whose place did not change keeps them.
    const Placed a = placed(padA);
    check(a.in != placedBefore[padA].in && a.allNull, "pad A, moved, has every place column NULL");
    int unchanged = 0;
    for (int64_t id : kept) {
        if (id == padA) {
            continue;
        }
        const Placed now = placed(id);
        const Placed was = placedBefore[id];
        if (now.kind == was.kind && now.in == was.in && now.out == was.out && now.loop == was.loop) {
            ++unchanged;
            check(now.allSeven, "cue " + std::to_string(id) + ", in the same place, keeps its place columns");
        } else {
            check(now.allNull, "cue " + std::to_string(id) + ", moved, has every place column NULL");
        }
    }
    check(unchanged > 0, "some row kept its place, to see its columns kept");

    // Undo Last Save puts pad B's row and its bank link back.
    {
        SaveContext undoCtx(token, application::NullProgressReporter::instance(), nullptr, pioneerQ, QString());
        const SaveLoopResult undone = runSaveLoop({std::make_shared<RestoreBackupsChange>(result.backups)}, undoCtx);
        check(undone.error.isEmpty() && undone.appliedIds.size() == 1, "the undo runs: " + undone.error.toStdString());
    }
    check(rowsBefore() == tableBeforeSave, "after Undo, 392's cue rows are as before the save, place columns included");
    check(bankLinks(pioneer) == linksBeforeSave, "after Undo, pad B is back in its bank");

    ctx.reset();
    fs::remove_all(stick);
    std::cout << "save case done\n";
    return 0;
}

}  // namespace

int main(int argc, char **argv)
{
    const std::string which = argc > 1 ? argv[1] : "";
    int rc = 2;
    if (which == "writer") {
        rc = writerCase();
    } else if (which == "memory") {
        rc = memoryCase();
    } else if (which == "microseconds") {
        rc = microsecondsCase();
    } else if (which == "swapped") {
        rc = swappedPadsCase();
    } else if (which == "orphan-link") {
        rc = orphanLinkCase();
    } else if (which == "colours") {
        rc = coloursCase();
    } else if (which == "loop-flag") {
        rc = loopFlagCase();
    } else if (which == "two-rows") {
        rc = twoRowsCase();
    } else if (which == "save" && argc > 2) {
        rc = saveCase(argv[2]);
    } else {
        std::cerr << "usage: onelibrary_cue_bank_links_test writer | memory | microseconds | swapped | loop-flag | colours | orphan-link | two-rows | save <fixture dir>\n";
        return 2;
    }
    if (rc != 0 || failures > 0) {
        std::cerr << failures << " check(s) failed\n";
        return 1;
    }
    std::cout << "onelibrary_cue_bank_links_test " << which << ": OK\n";
    return 0;
}
