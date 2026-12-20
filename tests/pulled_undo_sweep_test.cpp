// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// #308, slice 4: Undo Last Save with the stick pulled at every durable write step of the undo.
//
// A save has been made (several files backed up in two records, then changed). The undo is run once to
// count its durable steps under the stick, then again with the stick pulled at every step from 0 on: from
// the Nth step every write or flush fails with EIO, or (second style) the stick's folder is renamed away
// at the Nth step. Whatever the pull catches:
//   - the undo returns, saying so unless it finished;
//   - every file is whole, either as the save left it or as it was before the save, never torn or empty;
//   - after the replug the undo, asked again with the same records, finishes and every file is as it was
//     before the save (the records survive a pull; Undo can be repeated until it is done).

#include <QString>

#include <algorithm>
#include <cassert>
#include <cerrno>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "application/ports/cancellation_token.hpp"
#include "application/ports/progress_reporter.hpp"
#include "gui/edit/changes/restore_backups_change.hpp"
#include "gui/edit/save_context.hpp"
#include "gui/edit/save_loop.hpp"
#include "gui/qt_path.hpp"
#include "infrastructure/backup/filesystem_backup_store.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/paths/utf8_path.hpp"

#include "nothing_else_running.hpp"
#include "scratch_path.hpp"

using namespace seabass::gui;
using seabass::pathToUtf8;
using seabass::application::CancellationToken;
using seabass::infrastructure::backup::FilesystemBackupStore;
namespace fs = std::filesystem;

namespace
{
// The hook is given the path as the code under test spelled it, which on Windows can mix "/" and a backslash.
bool underPrefix(std::string path, std::string prefix)
{
    std::replace(path.begin(), path.end(), '\\', '/');
    std::replace(prefix.begin(), prefix.end(), '\\', '/');
    return path.rfind(prefix, 0) == 0;
}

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

struct SavedStick
{
    fs::path pioneer;
    std::map<fs::path, std::string> before;
    std::map<fs::path, std::string> after;
    std::vector<UndoableBackup> backups;

    explicit SavedStick(const fs::path &stick) : pioneer(stick / "PIONEER")
    {
        fs::remove_all(stick);
        const std::vector<fs::path> files = {
            pioneer / "rekordbox" / "export.pdb",
            pioneer / "USBANLZ" / "P001" / "00000001" / "ANLZ0000.DAT",
            pioneer / "USBANLZ" / "P001" / "00000001" / "ANLZ0000.EXT",
            pioneer / "Engine Library" / "Database2" / "m.db",
        };
        for (const fs::path &file : files) {
            before[file] = "BEFORE the save: " + pathToUtf8(file.filename());
            after[file] = "AFTER the save: " + pathToUtf8(file.filename()) + std::string(5000, '+');
            write(file, before[file]);
        }
        const fs::path backupDir = stick / "Seabass" / "backups";
        FilesystemBackupStore store(pathToUtf8(backupDir));
        const std::string first = store.backup({pathToUtf8(files[0]), pathToUtf8(files[3])}, "library-write").id;
        const std::string second = store.backup({pathToUtf8(files[1]), pathToUtf8(files[2])}, "analysis-write").id;
        backups = {{pathToQString(backupDir), QString::fromStdString(first)},
                   {pathToQString(backupDir), QString::fromStdString(second)}};
        for (const fs::path &file : files) {
            write(file, after[file]);
        }
    }
};

SaveLoopResult runUndo(const SavedStick &saved)
{
    CancellationToken token;
    auto &noProgress = seabass::application::NullProgressReporter::instance();
    SaveContext ctx(token, noProgress, {}, pathToQString(saved.pioneer), {});
    std::vector<std::shared_ptr<PendingChange>> changes = {std::make_shared<RestoreBackupsChange>(saved.backups)};
    return runSaveLoop(changes, ctx);
}
}  // namespace

int main()
{
    seabass::tests::assumeNothingElseRunning();
    const fs::path scratch = seabass::testing::scratchRoot() / "seabass_pulled_undo_sweep";
    const std::string prefix = pathToUtf8(scratch);
    const fs::path away = fs::path(scratch) += ".gone";

    std::size_t steps = 0;
    {
        SavedStick saved(scratch);
        seabass::infrastructure::setDurableStepFailureForTests([&](const std::string &path, seabass::infrastructure::DurableStep) {
            if (underPrefix(path, prefix)) {
                ++steps;
            }
            return 0;
        });
        const SaveLoopResult result = runUndo(saved);
        seabass::infrastructure::setDurableStepFailureForTests({});
        assert(result.error.isEmpty() && "the undo finishes with no pull");
        for (const auto &[file, bytes] : saved.before) {
            assert(read(file) == bytes && "and every file is as it was before the save");
        }
    }
    std::cout << "the undo has " << steps << " durable steps under the stick\n";
    assert(steps >= 4);

    for (const bool folderGone : {false, true}) {
#if defined(_WIN32)
        // Windows will not rename a folder that has a file open in it, and the undo has one open at every step:
        // the folder cannot be taken away mid-write there, so only the EIO pull runs.
        if (folderGone) {
            continue;
        }
#endif
        std::size_t pulledMidUndo = 0;
        std::size_t problems = 0;
        std::size_t halfUndone = 0;  // pull points that leave some files undone and some not
        for (std::size_t pullAt = 0; pullAt <= steps + 1; ++pullAt) {
            SavedStick saved(scratch);
            std::size_t seen = 0;
            bool taken = false;
            seabass::infrastructure::setDurableStepFailureForTests([&](const std::string &path, seabass::infrastructure::DurableStep) {
                if (!underPrefix(path, prefix) || seen++ < pullAt) {
                    return 0;
                }
                if (folderGone && !taken) {
                    taken = true;
                    std::error_code ec;
                    fs::remove_all(away, ec);
                    fs::rename(scratch, away, ec);
                    assert(!ec);
                }
                return EIO;
            });
            const SaveLoopResult result = runUndo(saved);
            seabass::infrastructure::setDurableStepFailureForTests({});
            std::error_code ec;
            if (taken) {
                assert(!fs::exists(scratch, ec) && "an undo does not make folders where the stick was");
                fs::rename(away, scratch, ec);
                assert(!ec);
            }
            if (!result.error.isEmpty()) {
                ++pulledMidUndo;
            }

            // Whole files, whichever side of the undo they are on.
            {
                std::size_t undone = 0;
                for (const auto &[file, bytes] : saved.before) {
                    undone += read(file) == bytes ? 1 : 0;
                }
                halfUndone += undone > 0 && undone < saved.before.size() ? 1 : 0;
            }
            for (const auto &[file, bytes] : saved.before) {
                const std::string now = read(file);
                if (now != bytes && now != saved.after.at(file)) {
                    ++problems;
                    std::cerr << (folderGone ? "folder gone" : "EIO") << " at step " << pullAt << ": " << pathToUtf8(file.filename())
                              << " is neither as it was before the save nor as the save left it (" << now.size() << " bytes)\n";
                }
            }
            // An undo that finished is over (it releases its records, and a second one says so). One the pull
            // stopped can be asked again.
            if (result.error.isEmpty()) {
                for (const auto &[file, bytes] : saved.before) {
                    if (read(file) != bytes) {
                        ++problems;
                        std::cerr << "an undo that finished left " << pathToUtf8(file.filename()) << " as the save made it\n";
                    }
                }
                continue;
            }
            const SaveLoopResult again = runUndo(saved);
            if (!again.error.isEmpty()) {
                ++problems;
                std::cerr << (folderGone ? "folder gone" : "EIO") << " at step " << pullAt << ": the second undo says "
                          << again.error.toStdString() << "\n";
            }
            for (const auto &[file, bytes] : saved.before) {
                if (read(file) != bytes) {
                    ++problems;
                    std::cerr << (folderGone ? "folder gone" : "EIO") << " at step " << pullAt << ": after the second undo "
                              << pathToUtf8(file.filename()) << " is not as it was before the save\n";
                }
            }
        }
        std::cout << (folderGone ? "folder renamed away: " : "EIO: ") << pulledMidUndo << " of " << steps + 2
                  << " pulls caught the undo before it finished\n";
        assert(pulledMidUndo > 0 && "the sweep pulls the stick mid-undo somewhere");
        std::cout << "  " << halfUndone << " of those left the stick half undone, which the second undo then finished\n";
        assert(halfUndone > 0 && "the sweep meets an undo that is part done, or it proves nothing about repeating it; this pins today's behaviour (a pulled stick leaves the undo half done): relax it if Undo becomes atomic");
        assert(problems == 0 && "every pull leaves whole files, and Undo can be repeated until it is done");
    }
    std::cout << "pulled_undo_sweep: an undo pulled at every step leaves whole files and can be repeated\n";
    return 0;
}
