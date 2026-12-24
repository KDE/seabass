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
// save: Align Cue Points through the real save loop on a copy of the
// anonymized fixture, whose row 392 holds pads B and E in its table that
// its analysis file does not. With bank links planted on pads A, B and C,
// aligning 392 (pad A moved 3 ms) keeps the cue_ids of A, C, D and the
// memory cue and the links of A and C; B and E go, with B's link, and the
// summary says pad B left a hot cue bank and says nothing of E.
//
//   onelibrary_cue_bank_links_test writer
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
#include "gui/edit/save_context.hpp"
#include "gui/edit/save_loop.hpp"
#include "gui/qt_path.hpp"
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "infrastructure/onelibrary/onelibrary_key.hpp"
#include "infrastructure/onelibrary/onelibrary_reader.hpp"
#include "infrastructure/onelibrary/sqlcipher_dyn.hpp"
#include "infrastructure/paths/utf8_path.hpp"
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

int writerCase()
{
    const fs::path scratch = testing::scratchRoot() / "seabass_onelibrary_cue_bank_links_writer";
    fs::remove_all(scratch);
    const fs::path pioneerRoot = scratch / "PIONEER";
    fs::create_directories(pioneerRoot / "rekordbox");
    const std::string pioneer = pathToUtf8(pioneerRoot);
    {
        Db d(pioneer, /*readOnly=*/false);
        d.db.exec("CREATE TABLE content(content_id integer primary key, title varchar, path varchar, "
                  "bpmx100 integer, key_id integer, image_id integer);");
        d.db.exec("CREATE TABLE cue(cue_id integer primary key, content_id integer, kind integer, "
                  "colorTableIndex integer, cueComment varchar, isActiveLoop integer, inUsec integer, "
                  "outUsec integer);");
        d.db.exec("CREATE TABLE hotCueBankList_cue(hotCueBankList_id integer, cue_id integer, sequenceNo integer);");
        d.db.exec("CREATE TABLE playlist_content(content_id integer, playlist_id integer, sequenceNo integer);");
        d.db.exec("INSERT INTO content (content_id, title, path) VALUES (1, 'Test Track', '/Contents/Test Track.mp3');");
    }
    const std::string filePath = pathToUtf8(scratch / "Contents" / "Test Track.mp3");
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
        check(dropped.size() == 1 && dropped[0].find("pad B at 0:05.500") != std::string::npos
                  && dropped[0].find("1 hot cue bank link") != std::string::npos,
              "it names pad B and its one link: " + joined(dropped));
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
    SaveContext ctx(token, application::NullProgressReporter::instance(), nullptr, pioneerQ, QString());
    auto change = std::make_shared<AlignCuesChange>(pioneerQ, row392, aligned, 0.0, 1);
    const SaveLoopResult result = runSaveLoop({change}, ctx);
    check(result.error.isEmpty() && result.appliedIds.size() == 1, "the alignment saves: " + result.error.toStdString());
    check(!ctx.backupIdOf(ol::OneLibraryCueWriter::dbPathFor(pioneer)).empty(), "exportLibrary.db is backed up first");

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
    } else if (which == "save" && argc > 2) {
        rc = saveCase(argv[2]);
    } else {
        std::cerr << "usage: onelibrary_cue_bank_links_test writer | save <anonymized_library fixture dir>\n";
        return 2;
    }
    if (rc != 0 || failures > 0) {
        std::cerr << failures << " check(s) failed\n";
        return 1;
    }
    std::cout << "onelibrary_cue_bank_links_test " << which << ": OK\n";
    return 0;
}
