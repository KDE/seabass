// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// #401: the copies a save takes of the files it is about to change are not
// kept in the temporary folder, which is memory on many Linux systems. They
// go to the cache folder on the computer's disk, the room check measures
// that folder, a finished save leaves nothing there, and the sweep of a
// crashed save's leftovers never touches a folder whose program is alive.

#include <QStandardPaths>
#include <QString>

#include <cassert>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>

#include "application/ports/cancellation_token.hpp"
#include "application/ports/progress_reporter.hpp"
#include "gui/edit/save_context.hpp"
#include "gui/qt_path.hpp"
#include "infrastructure/backup/stick_space.hpp"
#include "infrastructure/own_folder.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "scratch_path.hpp"

using namespace seabass::gui;
using seabass::application::CancellationToken;
namespace fs = std::filesystem;
namespace backup = seabass::infrastructure::backup;

namespace
{

constexpr std::uintmax_t FileBytes = 3 * 1024 * 1024;

void writeFile(const fs::path &path, const std::string &content)
{
    std::ofstream(path, std::ios::binary) << content;
}

bool under(const fs::path &path, const fs::path &folder)
{
    const std::string p = seabass::pathToUtf8(fs::weakly_canonical(path));
    const std::string f = seabass::pathToUtf8(fs::weakly_canonical(folder));
    return p.rfind(f, 0) == 0;
}

int checkpointFoldersIn(const fs::path &folder)
{
    int count = 0;
    std::error_code ec;
    for (const auto &entry : fs::directory_iterator(folder, ec)) {
        const std::string name = seabass::pathToUtf8(entry.path().filename());
        // This program's own: another one's (or a crashed one's) are not the test's.
        using seabass::infrastructure::ownNameStart;
        count += name.starts_with(ownNameStart("seabass-save-checkpoint-"))
                     || name.starts_with(ownNameStart("seabass-change-checkpoint-")) ? 1 : 0;
    }
    return count;
}

}  // namespace

int main()
{
    const fs::path root = seabass::testing::scratchRoot() / "seabass_save_checkpoint_folder_test";
    fs::remove_all(root);
    const fs::path stick = root / "stick";
    const fs::path cache = root / "cache";
    fs::create_directories(stick / "Engine Library" / "Database2");
    fs::create_directories(cache);
    const fs::path db = stick / "Engine Library" / "Database2" / "m.db";
    writeFile(db, std::string(FileBytes, 'o'));
    auto &noProgress = seabass::application::NullProgressReporter::instance();
    const fs::path temp = fs::temp_directory_path();

    // The memory-sized temporary folder: 1 MB free there, plenty anywhere else.
    backup::spaceMeterForTesting() = [&](const fs::path &folder, std::error_code &) {
        backup::SpaceFigures figures;
        figures.filesystemBytes = under(folder, temp) && !under(folder, root) ? 1024 * 1024 : std::uint64_t(1) << 40;
        return std::optional<backup::SpaceFigures>(figures);
    };
    SaveContext::setCheckpointFolderForTesting(cache);

    // 1. A file bigger than the temporary folder can hold is protected, in
    //    the cache folder, and what the save took is gone when it is over.
    {
        CancellationToken token;
        {
            SaveContext ctx(token, noProgress, {}, {}, pathToQString(stick / "Engine Library"));
            ctx.beginChange({{seabass::pathToUtf8(db), "test"}});
            assert(checkpointFoldersIn(cache) >= 1 && "the copy is in the cache folder");
            assert(checkpointFoldersIn(temp) == 0 && "and not in the temporary one");
            ctx.endChange();
        }
        assert(checkpointFoldersIn(cache) == 0 && "nothing left behind");
        std::cout << "case 1 (a checkpoint bigger than temp is kept in the cache folder, and cleaned up) OK\n";
    }

    // 2. The room check measures the folder the copies go to: with too
    //    little room THERE the change is refused, before it writes.
    {
        backup::spaceMeterForTesting() = [&](const fs::path &folder, std::error_code &) {
            backup::SpaceFigures figures;
            figures.filesystemBytes = under(folder, cache) ? 1024 * 1024 : std::uint64_t(1) << 40;
            return std::optional<backup::SpaceFigures>(figures);
        };
        CancellationToken token;
        SaveContext ctx(token, noProgress, {}, {}, pathToQString(stick / "Engine Library"));
        bool refused = false;
        try {
            ctx.beginChange({{seabass::pathToUtf8(db), "test"}});
        } catch (const std::runtime_error &e) {
            refused = std::string(e.what()).find("Free some space on it, then save again") != std::string::npos;
        }
        assert(refused && "the folder the copies go to is the one measured");
        std::cout << "case 2 (the room check measures the checkpoint folder) OK\n";
    }

    // 3. The sweep of a crashed save's leftovers: a dead program's folder
    //    goes, a living one's (a second Seabass) stays, and so does a young
    //    one (the cache folder may be shared by programs that cannot see
    //    each other's process ids) or anything that is not a checkpoint folder.
    {
        const auto longAgo = fs::file_time_type::clock::now() - std::chrono::hours(48);
        const fs::path dead = cache / "seabass-save-checkpoint-999999999-1-0";
        const fs::path deadChange = cache / "seabass-change-checkpoint-999999999-1-1";
        for (const fs::path &folder : {dead, deadChange}) {
            fs::create_directories(folder);
            writeFile(folder / "0", "x");
            fs::last_write_time(folder, longAgo);
        }
        const fs::path young = cache / "seabass-save-checkpoint-999999999-1-2";
        fs::create_directories(young);
        const fs::path alive = seabass::infrastructure::makeOwnFolder(cache, "seabass-save-checkpoint-");
        writeFile(alive / "0", "x");
        fs::last_write_time(alive, longAgo);
        const fs::path other = cache / "not-ours";
        fs::create_directories(other);
        const fs::path aFile = cache / "seabass-save-checkpoint-999999999-1-3";
        writeFile(aFile, "x");
        fs::last_write_time(aFile, longAgo);
        SaveContext::removeStaleCheckpointFolders();
        assert(!fs::exists(dead) && !fs::exists(deadChange) && "a folder whose program is gone is removed");
        assert(fs::exists(young) && "a young one stays");
        assert(fs::exists(alive / "0") && "a folder whose program is running stays");
        assert(fs::exists(other) && "so does anything that is not a checkpoint folder");
        assert(fs::exists(aFile) && "and a file with such a name");
        std::cout << "case 3 (the sweep spares a living program's and a young folders) OK\n";
    }

    // 4. Where the folder is when nothing is set: the cache folder, and the
    //    temporary one when that cannot be made.
    {
        SaveContext::setCheckpointFolderForTesting({});
        QStandardPaths::setTestModeEnabled(true);
        const fs::path produced = SaveContext::checkpointFolder();
        assert(produced.filename() == "checkpoints" && produced.parent_path().filename() == "seabass");
        assert(fs::is_directory(produced));
        fs::remove_all(produced.parent_path());
        QStandardPaths::setTestModeEnabled(false);
        const fs::path aFile = root / "a-file";
        writeFile(aFile, "x");
        SaveContext::setCheckpointFolderForTesting(aFile / "below");
        assert(SaveContext::checkpointFolder() == fs::temp_directory_path() && "no folder to be had: temp");
        SaveContext::setCheckpointFolderForTesting(cache);
        std::cout << "case 4 (the cache folder, and temp when it cannot be made) OK\n";
    }

    backup::spaceMeterForTesting() = nullptr;
    SaveContext::setCheckpointFolderForTesting({});
    fs::remove_all(root);
    std::cout << "save_checkpoint_folder_test: all cases passed\n";
}
