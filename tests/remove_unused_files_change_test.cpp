// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Clean Up's removal of the files no library uses (#385), through the real
// save loop on a copy of the fixture's rekordbox tree: what the user saw is
// removed, each file is in the save's record and Undo puts it back, and what
// is not provably unused at the time of the save stays.

#include <QString>

#include <cassert>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <memory>
#include <string>
#include <system_error>
#include <vector>

#include "application/ports/cancellation_token.hpp"
#include "application/ports/progress_reporter.hpp"
#include "fixture_copy.hpp"
#include "gui/edit/changes/remove_unused_files_change.hpp"
#include "gui/edit/changes/restore_backups_change.hpp"
#include "gui/edit/pending_change.hpp"
#include "gui/edit/save_context.hpp"
#include "gui/edit/save_loop.hpp"
#include "gui/qt_path.hpp"
#include "infrastructure/cleanup/unused_files_scan.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "scratch_path.hpp"

using namespace seabass;
using namespace seabass::gui;
using seabass::application::CancellationToken;
namespace fs = std::filesystem;

namespace
{

std::string read(const fs::path &file)
{
    std::ifstream in(file, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), {});
}

void write(const fs::path &file, const std::string &bytes)
{
    fs::create_directories(file.parent_path());
    std::ofstream(file, std::ios::binary | std::ios::trunc) << bytes;
}

SaveLoopResult save(const std::vector<std::shared_ptr<PendingChange>> &changes, const QString &pioneer)
{
    CancellationToken token;
    SaveContext ctx(token, application::NullProgressReporter::instance(), {}, pioneer, {});
    return runSaveLoop(changes, ctx);
}

std::vector<std::string> allUnused(const fs::path &stick)
{
    std::vector<std::string> paths;
    const auto scan = infrastructure::cleanup::scanUnusedFiles(pathToUtf8(stick), {}, CancellationToken::none(), 0);
    assert(scan.usable);
    for (const auto &file : scan.files) {
        paths.push_back(file.relativePath);
    }
    return paths;
}

}  // namespace

int main(int argc, char **argv)
{
    assert(argc >= 2);
    const fs::path fixture = pathFromUtf8(argv[1]);
    const fs::path stick = seabass::testing::scratchRoot() / "seabass_remove_unused_files";
    const auto fresh = [&]() {
        fs::remove_all(stick);
        fs::create_directories(stick);
        std::error_code ec;
        seabass::testing::copyPioneerFixture(fixture / "rekordbox", stick / "PIONEER", ec);
        assert(!ec);
        // The fixture is a trimmed stick, full of analyses its rows do not name: only the planted ones are asked for.
    };
    const QString pioneer = pathToQString(stick / "PIONEER");
    const std::vector<std::string> planted = {"PIONEER/USBANLZ/P0ZZ/DEADBEEF/ANLZ0000.DAT",
                                              "PIONEER/USBANLZ/P0ZZ/DEADBEEF/ANLZ0000.EXT",
                                              "PIONEER/Artwork/00099/a99.jpg", "PIONEER/Artwork/00099/a99_m.jpg"};
    const auto plant = [&]() {
        write(stick / planted[0], "dat");
        write(stick / planted[1], "ext");
        write(stick / planted[2], "art");
        write(stick / planted[3], "medium");
    };
    const auto change = [&](std::vector<std::string> asked, RemoveUnusedFilesChange::FailedCatalogs failed = {}) {
        return std::make_shared<RemoveUnusedFilesChange>(pathToQString(stick), std::move(asked), std::move(failed));
    };

    // 1. The listed files go, the record holds each, Undo puts every one back; the rest of the stick is as it was.
    {
        fresh();
        plant();
        // Anything artwork-less would not be listed (no row names artwork), so name one beside.
        write(stick / "PIONEER" / "rekordbox" / "exportExt.pdb", "/PIONEER/Artwork/00001/a1.jpg");
        const std::vector<std::string> before = allUnused(stick);
        const auto removal = change(before);
        assert(removal->owner() == "clean-up" && removal->formatsTouched().isEmpty() && !removal->writesRows());
        const auto result = save({removal}, pioneer);
        assert(result.error.isEmpty() && result.appliedIds == QStringList{removal->id()});
        for (const std::string &relative : before) {
            assert(!fs::exists(stick / relative) && "what was listed is gone");
        }
        assert(allUnused(stick).empty() && "nothing is left that nobody uses");
        assert(!result.backups.empty());
        const auto undone = save({std::make_shared<RestoreBackupsChange>(result.backups)}, pioneer);
        assert(undone.error.isEmpty());
        assert(read(stick / planted[0]) == "dat" && read(stick / planted[1]) == "ext" && read(stick / planted[2]) == "art"
               && read(stick / planted[3]) == "medium");
        for (const std::string &relative : before) {
            assert(fs::exists(stick / relative) && "Undo put every file back");
        }
        std::cout << "case 1 (the listed files go, each is in the record, Undo puts them all back) OK\n";
    }

    // 2. Asked again at the save: a file a library names now stays.
    {
        fresh();
        plant();
        write(stick / "PIONEER" / "rekordbox" / "exportExt.pdb", "/PIONEER/Artwork/00001/a1.jpg");
        const std::vector<std::string> listed = allUnused(stick);
        write(stick / "PIONEER" / "rekordbox" / "exportExt.pdb",
              "/PIONEER/Artwork/00001/a1.jpg /PIONEER/USBANLZ/P0ZZ/DEADBEEF/ANLZ0000.DAT");
        const auto result = save({change(listed)}, pioneer);
        assert(result.error.isEmpty());
        assert(fs::exists(stick / planted[0]) && fs::exists(stick / planted[1]) && "named since: it and its sibling stay");
        assert(!fs::exists(stick / planted[2]) && !fs::exists(stick / planted[3]) && "the rest goes");
        std::cout << "case 2 (a file a library names by the time of the save stays) OK\n";
    }

    // 3. Asked for something that was never listed (a file in use): not removed.
    {
        fresh();
        plant();
        write(stick / "PIONEER" / "rekordbox" / "exportExt.pdb", "/PIONEER/Artwork/00001/a1.jpg");
        write(stick / "PIONEER" / "Artwork" / "00001" / "a1.jpg", "in use");
        const auto result = save({change({"PIONEER/Artwork/00001/a1.jpg", "../outside.txt"})}, pioneer);
        assert(result.error.isEmpty() && result.skippedIds == QStringList{RemoveUnusedFilesChange::changeId()});
        assert(read(stick / "PIONEER" / "Artwork" / "00001" / "a1.jpg") == "in use");
        assert(result.backups.empty());
        std::cout << "case 3 (a file in use, or one outside the stick, is never removed whatever it was asked) OK\n";
    }

    // 4. A library that cannot be read at the save: everything stays.
    {
        fresh();
        plant();
        write(stick / "PIONEER" / "rekordbox" / "exportExt.pdb", "/PIONEER/Artwork/00001/a1.jpg");
        const auto listed = allUnused(stick);
        const auto result = save({change(listed, [] { return std::vector<std::string>{"Engine DJ"}; })}, pioneer);
        assert(result.error.isEmpty() && result.leftAloneIds == QStringList{RemoveUnusedFilesChange::changeId()});
        for (const std::string &relative : listed) {
            assert(fs::exists(stick / relative));
        }
        assert(result.backups.empty());
        std::cout << "case 4 (a library that cannot be read: nothing is removed) OK\n";
    }

    // 5. Already gone: skipped, nothing fails.
    {
        fresh();
        plant();
        write(stick / "PIONEER" / "rekordbox" / "exportExt.pdb", "/PIONEER/Artwork/00001/a1.jpg");
        const auto listed = allUnused(stick);
        for (const std::string &relative : listed) {
            fs::remove(stick / relative);
        }
        const auto result = save({change(listed)}, pioneer);
        assert(result.error.isEmpty() && result.skippedIds == QStringList{RemoveUnusedFilesChange::changeId()});
        std::cout << "case 5 (files already gone are skipped) OK\n";
    }

    // 6. A save that did not apply the change leaves it staged, with what it knew of the stick: the next save asks
    //    the stick again. Here the backup pass ran (as it does before the apply) and then the stick changed, a
    //    library naming a listed file, before the save that applies it.
    {
        fresh();
        plant();
        write(stick / "PIONEER" / "rekordbox" / "exportExt.pdb", "/PIONEER/Artwork/00001/a1.jpg");
        const auto listed = allUnused(stick);
        const auto removal = change(listed);
        {
            CancellationToken token;
            SaveContext ctx(token, application::NullProgressReporter::instance(), {}, pioneer, {});
            assert(!removal->filesToBackup(ctx).empty());  // a save that went no further than its backup
        }
        write(stick / "PIONEER" / "rekordbox" / "exportExt.pdb",
              "/PIONEER/Artwork/00001/a1.jpg /PIONEER/Artwork/00099/a99.jpg");
        const auto result = save({removal}, pioneer);
        assert(result.error.isEmpty());
        assert(fs::exists(stick / planted[2]) && fs::exists(stick / planted[3]) && "named since: it and its sibling stay");
        assert(!fs::exists(stick / planted[0]) && !fs::exists(stick / planted[1]) && "the rest goes");
        assert(removal->unitsWritten() == static_cast<int>(listed.size()) && "the summary counts files");
        assert(removal->unitsSkipped() == 2 && "the two kept ones are counted as not removed");
        std::cout << "case 6 (a change left staged by a save that did not apply it asks the stick again) OK\n";
    }

    fs::remove_all(stick);
    std::cout << "ALL REMOVE UNUSED FILES CASES PASSED\n";
    return 0;
}
