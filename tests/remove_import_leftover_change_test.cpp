// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Library Health's Remove of what an interrupted import left, through the
// real save loop: the file goes, the save's record holds it, Undo puts it
// back; a file that is no longer provably Seabass's at the time of the
// save is left as it is, and one already gone is skipped.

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
#include "gui/edit/changes/remove_import_leftover_change.hpp"
#include "gui/edit/changes/restore_backups_change.hpp"
#include "gui/edit/pending_change.hpp"
#include "gui/edit/save_context.hpp"
#include "gui/edit/save_loop.hpp"
#include "gui/qt_path.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "infrastructure/track_import/verified_file_copy.hpp"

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

}  // namespace

int main()
{
    using infrastructure::track_import::ImportTempSuffix;
    using infrastructure::track_import::ImportVerifiedSuffix;
    const fs::path stick = seabass::testing::scratchRoot() / "seabass_remove_import_leftover";
    fs::remove_all(stick);
    const fs::path pioneer = stick / "PIONEER";
    write(pioneer / "rekordbox" / "export.pdb", "pdb");
    fs::path waiting = stick / "Contents" / "Artist" / "Album" / "Track.mp3";
    waiting += ImportVerifiedSuffix;
    fs::path temp = stick / "Contents" / "Artist" / "Other.flac";
    temp += ImportTempSuffix;
    write(waiting, "whole copy");
    write(temp, "half");

    // 1. Remove: the file goes, the record holds it, Undo puts it back.
    {
        auto change = std::make_shared<RemoveImportLeftoverChange>(pathToQString(stick),
                                                                   pathToQString(waiting));
        assert(change->owner() == "library-health");
        assert(change->formatsTouched().isEmpty() && !change->writesRows());
        assert(change->id() == removeImportLeftoverChangeId(pathToUtf8(waiting)));
        const auto result = save({change}, pathToQString(pioneer));
        assert(result.error.isEmpty() && result.appliedIds == QStringList{change->id()});
        assert(!fs::exists(waiting));
        assert(read(temp) == "half" && "only the one file");
        assert(result.backups.size() == 1);
        const auto undone = save({std::make_shared<RestoreBackupsChange>(result.backups)},
                                 pathToQString(pioneer));
        assert(undone.error.isEmpty());
        assert(read(waiting) == "whole copy" && "Undo put it back");
        std::cout << "case 1 (Remove takes the leftover away, and Undo puts it back) OK\n";
    }

    // 2. Checked again at the save: a file an import of this run holds
    //    now is left alone, and the save leaves it
    //    and says why in its log.
    {
        assert(infrastructure::track_import::holdImportWaitingFile(waiting));
        auto change = std::make_shared<RemoveImportLeftoverChange>(pathToQString(stick),
                                                                   pathToQString(waiting));
        const auto result = save({change}, pathToQString(pioneer));
        infrastructure::track_import::releaseImportWaitingFile(waiting);
        assert(result.error.isEmpty() && result.skippedIds == QStringList{change->id()});
        assert(result.leftAloneIds == QStringList{change->id()});
        assert(result.backups.empty() && "nothing it leaves is in the record, so no rollback can write it");
        assert(read(waiting) == "whole copy");
        std::cout << "case 2 (a file an import holds now is left alone) OK\n";
    }

    // 3. Not provably Seabass's: a user's own file staged by path is
    //    never removed, whatever the change was given.
    {
        const fs::path own = stick / "Contents" / "Artist" / "Own.mp3";
        write(own, "mine");
        auto change = std::make_shared<RemoveImportLeftoverChange>(pathToQString(stick),
                                                                   pathToQString(own));
        const auto result = save({change}, pathToQString(pioneer));
        assert(result.error.isEmpty() && result.leftAloneIds == QStringList{change->id()});
        assert(result.backups.empty());
        assert(read(own) == "mine");
        std::cout << "case 3 (a file Seabass did not make is never removed) OK\n";
    }

    // 4. Gone already: skipped, nothing fails.
    {
        auto change = std::make_shared<RemoveImportLeftoverChange>(pathToQString(stick),
                                                                   pathToQString(temp));
        std::error_code ec;
        fs::remove(temp, ec);
        const auto result = save({change}, pathToQString(pioneer));
        assert(result.error.isEmpty() && result.skippedIds == QStringList{change->id()});
        std::cout << "case 4 (a leftover already gone is skipped) OK\n";
    }

    fs::remove_all(stick);
    std::cout << "ALL REMOVE IMPORT LEFTOVER CASES PASSED\n";
    return 0;
}
