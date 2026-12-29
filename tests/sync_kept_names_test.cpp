// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// #549: one sync writes a track's analysis files and OneLibrary's table,
// which can name one cue differently. Each keeps a name the DJ typed there,
// takes the written one where it has none, and takes it anyway once it was
// decided on. Onto a rekordbox row, whose table is mirrored, and onto a
// OneLibrary row.
//
// The names are written with the app's own writers and read back before the
// sync runs, so what is kept is really in the files.
//
// And cues new to a stick without OneLibrary, where the files are written
// once: a name goes in whole, and a cue without one is written byte for
// byte as a writer that keeps no names writes it.

#include <QString>

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "application/ports/cancellation_token.hpp"
#include "application/ports/progress_reporter.hpp"
#include "domain/sync_planning.hpp"
#include "domain/track.hpp"
#include "gui/edit/changes/sync_plan_change.hpp"
#include "gui/edit/save_context.hpp"
#include "gui/edit/save_loop.hpp"
#include "gui/qt_path.hpp"
#include "infrastructure/onelibrary/onelibrary_cue_writer.hpp"
#include "infrastructure/onelibrary/onelibrary_key.hpp"
#include "infrastructure/onelibrary/onelibrary_reader.hpp"
#include "infrastructure/onelibrary/sqlcipher_dyn.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/rekordbox/kaitai_rekordbox_reader.hpp"
#include "infrastructure/rekordbox/rekordbox_cue_writer.hpp"
#include "scratch_path.hpp"

using namespace seabass;
using namespace seabass::gui;
using seabass::application::CancellationToken;
namespace fs = std::filesystem;

namespace
{

fs::path freshCopy(const std::string &name)
{
    const fs::path scratch = seabass::testing::scratchRoot() / seabass::pathFromUtf8(name);
    std::error_code ec;
    fs::remove_all(scratch, ec);
    fs::create_directories(scratch);
    const fs::path source = seabass::pathFromUtf8(SEABASS_SOURCE_DIR) / "tests" / "fixtures" / "anonymized_library" / "rekordbox";
    const fs::path pioneerRoot = scratch / "PIONEER";
    fs::copy(source, pioneerRoot, fs::copy_options::recursive);
    return pioneerRoot;
}

const domain::CuePoint *findHotCue(const std::vector<domain::CuePoint> &cues, int pad)
{
    for (const domain::CuePoint &cue : cues) {
        if (cue.kind == domain::CuePoint::Kind::Hot && cue.hotCueNumber == pad) {
            return &cue;
        }
    }
    return nullptr;
}

std::vector<domain::Track> rowsOf(const fs::path &pioneerRoot, const std::string &format)
{
    const std::string root = seabass::pathToUtf8(pioneerRoot);
    if (format == "onelibrary") {
        infrastructure::onelibrary::OneLibraryReader reader(root);
        return reader.readAll();
    }
    infrastructure::rekordbox::KaitaiRekordboxReader reader(root);
    return reader.readAll();
}

// The first file both libraries list once, with a hot cue in rekordbox.
std::optional<std::string> fileInBoth(const fs::path &pioneerRoot)
{
    std::map<std::string, int> inOneLibrary;
    for (const domain::Track &row : rowsOf(pioneerRoot, "onelibrary")) {
        ++inOneLibrary[row.filePath];
    }
    for (const domain::Track &row : rowsOf(pioneerRoot, "rekordbox")) {
        const auto same = inOneLibrary.find(row.filePath);
        if (!row.filePath.empty() && same != inOneLibrary.end() && same->second == 1
            && std::any_of(row.cues.begin(), row.cues.end(),
                           [](const domain::CuePoint &cue) { return cue.kind == domain::CuePoint::Kind::Hot; })) {
            return row.filePath;
        }
    }
    return std::nullopt;
}

std::optional<domain::Track> rowOf(const fs::path &pioneerRoot, const std::string &format, const std::string &filePath)
{
    for (const domain::Track &row : rowsOf(pioneerRoot, format)) {
        if (row.filePath == filePath) {
            return row;
        }
    }
    return std::nullopt;
}

SaveLoopResult syncOnto(const fs::path &pioneerRoot, const domain::Track &target,
                        const std::vector<domain::CuePoint> &cuesToApply)
{
    domain::SyncPlan plan;
    plan.direction = domain::SyncPlan::Direction::ToB;
    plan.match.trackB = target;
    // The source is read for its name in the log line and nothing else.
    plan.match.trackA = target;
    plan.match.trackA.format = "engine";
    plan.cuesToApply = cuesToApply;

    auto change = std::make_shared<SyncPlanChange>(seabass::gui::pathToQString(pioneerRoot), QString(), plan, 1);

    auto &noProgress = application::NullProgressReporter::instance();
    CancellationToken token;
    SaveContext ctx(token, noProgress, {}, seabass::gui::pathToQString(pioneerRoot), {});
    std::vector<std::shared_ptr<PendingChange>> changes = {change};
    return runSaveLoop(changes, ctx);
}

// Every check prints and returns non-zero on failure: an assert() here
// would be a no-op in a RelWithDebInfo build and the test would pass
// without having checked anything.
int checkSyncResult(const SaveLoopResult &result)
{
    if (!result.error.isEmpty()) {
        std::cerr << "the sync failed: " << result.error.toStdString() << "\n";
        return 1;
    }
    if (result.appliedIds.size() != 1) {
        std::cerr << "the sync applied " << result.appliedIds.size() << " change(s), expected 1\n";
        return 1;
    }
    return 0;
}

// The names exportLibrary.db's own table gives a row's hot cues, by pad.
std::map<int, std::string> tableNames(const fs::path &pioneerRoot, std::int64_t contentId)
{
    namespace ol = infrastructure::onelibrary;
    const std::string path = ol::OneLibraryCueWriter::dbPathFor(seabass::pathToUtf8(pioneerRoot));
    ol::SqlCipherLibrary lib;
    ol::SqlCipherDb db(lib, path, /*readOnly=*/true);
    db.exec("PRAGMA key = '" + ol::deriveOneLibraryKey() + "';");
    ol::SqlCipherStatement rows(db, "SELECT kind, cueComment FROM cue WHERE content_id = ? AND kind > 0");
    rows.bindInt64(1, contentId);
    std::map<int, std::string> names;
    while (rows.step()) {
        names[static_cast<int>(rows.columnInt64(0))] = rows.columnText(1);
    }
    return names;
}

int keptNamesCase(const std::string &format)
{
    struct
    {
        std::string inFile;
        std::string inTable;
        std::string written;
        bool decided;
        std::string fileAfter;
        std::string tableAfter;
    } const pads[] = {
        {"InFile", "InTable", "InFile", false, "InFile", "InTable"},
        {"", "InTable", "Theirs", false, "Theirs", "InTable"},
        {"InFile", "", "InFile", false, "InFile", "InFile"},
        {"", "InTable", "", false, "", "InTable"},
        {"InFile", "InTable", "Theirs", true, "Theirs", "Theirs"},
        {"1.1Bars", "Cue 6", "Theirs", false, "Theirs", "Theirs"},
        {"InFile", "InTable", "Theirs", false, "InFile", "InTable"},
    };
    const std::string scratchName = "seabass_sync_kept_names_" + format;
    const fs::path root = freshCopy(scratchName);
    const auto filePath = fileInBoth(root);
    if (!filePath) {
        std::cerr << "the fixture has no file with a hot cue in both libraries\n";
        return 1;
    }
    const auto row = rowOf(root, "onelibrary", *filePath);
    const auto device = rowOf(root, "rekordbox", *filePath);
    const std::int64_t contentId = std::stoll(row->sourceId);

    std::vector<domain::CuePoint> inFile;
    std::vector<domain::CuePoint> inTable;
    std::vector<domain::CuePoint> written;
    int pad = 0;
    for (const auto &p : pads) {
        domain::CuePoint cue{domain::CuePoint::Kind::Hot, ++pad, 10000.0 * pad, "#FF0000", p.inFile};
        inFile.push_back(cue);
        cue.comment = p.inTable;
        inTable.push_back(cue);
        cue.comment = p.written;
        cue.nameDecided = p.decided;
        written.push_back(cue);
    }
    // The last pad's cue goes a millisecond on: still the same cue, though
    // its entry is written anew.
    written.back().positionMs += 1.0;
    // At the first pad's place, whose name is not this one's.
    written.push_back(domain::CuePoint{domain::CuePoint::Kind::Hot, 8, 10000.0, "#0000FF", "New"});

    // The table's names first, which writes the analysis files without any;
    // then theirs, as names decided on.
    {
        infrastructure::onelibrary::OneLibraryCueWriter table(seabass::pathToUtf8(root));
        table.writeCuesForPath(*filePath, inTable);
    }
    {
        for (domain::CuePoint &cue : inFile) {
            cue.nameDecided = true;
        }
        infrastructure::rekordbox::RekordboxCueWriter files(seabass::pathToUtf8(root));
        files.setKeepsTypedNames(true);
        files.writeHotCues(device->sourceId, inFile);
    }
    const auto check = [&](const std::string &when, bool after) {
        int failed = 0;
        const std::vector<domain::CuePoint> file = rowOf(root, "rekordbox", *filePath)->cues;
        const std::map<int, std::string> table = tableNames(root, contentId);
        int number = 0;
        for (const auto &p : pads) {
            const domain::CuePoint *cue = findHotCue(file, ++number);
            const std::string wantFile = after ? p.fileAfter : p.inFile;
            const std::string wantTable = after ? p.tableAfter : p.inTable;
            const auto named = table.find(number);
            if (!cue || cue->comment != wantFile || named == table.end() || named->second != wantTable) {
                ++failed;
                std::cerr << format << " target, " << when << ", pad " << number << ": the file has \""
                          << (cue ? cue->comment : "<gone>") << "\", wanted \"" << wantFile << "\"; the table \""
                          << (named == table.end() ? "<gone>" : named->second) << "\", wanted \"" << wantTable << "\"\n";
            }
        }
        if (after) {
            const auto named = table.find(8);
            const domain::CuePoint *cue = findHotCue(file, 8);
            // Named by the first write of it: a sync onto rekordbox is
            // followed by its OneLibrary half, which then leaves the file.
            const std::string wantFile = "New";
            if (!cue || cue->comment != wantFile || named == table.end() || named->second != "New") {
                ++failed;
                std::cerr << format << " target, the new pad 8: the file has \"" << (cue ? cue->comment : "<gone>")
                          << "\", wanted \"" << wantFile << "\"; the table \"" << (named == table.end() ? "<gone>" : named->second)
                          << "\", wanted \"New\"\n";
            }
        }
        return failed;
    };
    if (check("before the sync", false) != 0) {
        return 1;
    }
    const domain::Track target = *rowOf(root, format, *filePath);
    if (int failed = checkSyncResult(syncOnto(root, target, written))) {
        return failed;
    }
    if (check("after the sync", true) != 0) {
        return 1;
    }
    std::cout << "  " << format << " target: each side keeps the names it has (#549) OK\n";
    std::error_code ec;
    fs::remove_all(root.parent_path(), ec);
    return 0;
}

// Every file under `folder`, by its path there.
std::map<std::string, std::string> bytesUnder(const fs::path &folder)
{
    std::map<std::string, std::string> files;
    for (const fs::directory_entry &entry : fs::recursive_directory_iterator(folder)) {
        if (entry.is_regular_file()) {
            std::ifstream in(entry.path(), std::ios::binary);
            files[seabass::pathToUtf8(entry.path().lexically_relative(folder))] =
                std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
        }
    }
    return files;
}

int newCuesWithoutOneLibraryCase()
{
    const fs::path synced = freshCopy("seabass_sync_new_names");
    const fs::path plain = freshCopy("seabass_sync_new_names_plain");
    const auto filePath = fileInBoth(synced);
    if (!filePath) {
        std::cerr << "the fixture has no file with a hot cue in both libraries\n";
        return 1;
    }
    const std::string trackId = rowOf(synced, "rekordbox", *filePath)->sourceId;
    for (const fs::path &root : {synced, plain}) {
        for (const char *name : {"exportLibrary.db", "exportLibrary.db-shm", "exportLibrary.db-wal"}) {
            fs::remove(root / "rekordbox" / name);
        }
        infrastructure::rekordbox::RekordboxCueWriter(seabass::pathToUtf8(root)).writeHotCues(trackId, {});
    }
    if (!rowOf(synced, "rekordbox", *filePath)->cues.empty()) {
        std::cerr << "the track still has cues before the sync\n";
        return 1;
    }

    // Without a name first: a pad, a loop and a memory cue.
    std::vector<domain::CuePoint> cues = {
        domain::CuePoint{domain::CuePoint::Kind::Hot, 1, 10000.0, "#FF0000", ""},
        domain::CuePoint{domain::CuePoint::Kind::Hot, 2, 20000.0, "", ""},
        domain::CuePoint{domain::CuePoint::Kind::Hot, 3, 30000.0, "#0000FF", ""},
        domain::CuePoint{domain::CuePoint::Kind::Memory, 0, 40000.0, "", ""},
    };
    cues[2].isLoop = true;
    cues[2].loopEndMs = 32000.0;
    const std::map<std::string, std::string> before = bytesUnder(synced / "USBANLZ");
    if (int failed = checkSyncResult(syncOnto(synced, *rowOf(synced, "rekordbox", *filePath), cues))) {
        return failed;
    }
    infrastructure::rekordbox::RekordboxCueWriter(seabass::pathToUtf8(plain)).writeHotCues(trackId, cues);
    const std::map<std::string, std::string> nameless = bytesUnder(synced / "USBANLZ");
    if (nameless == before) {
        std::cerr << "the sync of cues without a name wrote nothing\n";
        return 1;
    }
    if (nameless != bytesUnder(plain / "USBANLZ")) {
        std::cerr << "new cues without a name are not written as they were before names were kept\n";
        return 1;
    }

    // Then none again, and the same cues with names.
    infrastructure::rekordbox::RekordboxCueWriter(seabass::pathToUtf8(synced)).writeHotCues(trackId, {});
    const std::vector<std::string> names = {
        std::string(300, 'x') + " end",
        "K\u00f6ln \u00e9t\u00e9 \u65e5\u672c \U0001F41F",
        "Loop",
        "M\u00e9moire",
    };
    for (std::size_t i = 0; i < cues.size(); ++i) {
        cues[i].comment = names[i];
    }
    if (int failed = checkSyncResult(syncOnto(synced, *rowOf(synced, "rekordbox", *filePath), cues))) {
        return failed;
    }
    const std::vector<domain::CuePoint> read = rowOf(synced, "rekordbox", *filePath)->cues;
    int failed = read.size() == cues.size() ? 0 : 1;
    if (failed != 0) {
        std::cerr << read.size() << " cue(s) after the sync, wanted " << cues.size() << "\n";
    }
    for (const domain::CuePoint &cue : cues) {
        const auto same = std::find_if(read.begin(), read.end(), [&](const domain::CuePoint &other) {
            return other.kind == cue.kind && std::abs(other.positionMs - cue.positionMs) < 1.0;
        });
        if (same == read.end() || same->comment != cue.comment || same->isLoop != cue.isLoop) {
            ++failed;
            std::cerr << "new cue at " << cue.positionMs << " ms: the file has \""
                      << (same == read.end() ? "<gone>" : same->comment) << "\", wanted \"" << cue.comment << "\"\n";
        }
    }
    if (failed == 0) {
        std::cout << "  no OneLibrary: a new cue's name is written with it (#549) OK\n";
        std::error_code ec;
        fs::remove_all(synced.parent_path(), ec);
        fs::remove_all(plain.parent_path(), ec);
    }
    return failed;
}

}  // namespace

int main()
{
    const int failures =
        keptNamesCase("rekordbox") + keptNamesCase("onelibrary") + newCuesWithoutOneLibraryCase();
    if (failures != 0) {
        std::cerr << failures << " case(s) failed\n";
        return 1;
    }
    std::cout << "all cases passed\n";
    return 0;
}
