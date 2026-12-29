// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// #308, slice 6: Restore a stick backup with the target pulled at every durable write step.
//
// A backup of a small stick is restored onto a target that holds an older version of one file, once to count its progress reports (one per
// file and per stage), then again with the target's folder renamed away at the Nth report and put back after,
// as a pull and a replug do. The restore writes through its own files (PosixArchiveFile), not through the
// durable write layer that the save sweeps pull with, so there is no EIO-from-step-N style here: the pull
// points are the progress reports. Whatever the pull catches:
//   - the restore returns, and says so unless it finished (it never reports Restored for part of the stick);
//   - every file on the target is whole (the backup's bytes) or not there, never torn or empty; the older
//     file is there until the backup's takes its place;
//   - no other program is blamed for it;
//   - nothing is made at the place of the target while it was gone, nor in the empty folder a mount point
//     leaves there (the target is a stick: targetIsStick);
//   - the same restore asked again finishes, and every file is as the backup holds it (#85: Restore resumes).

#include <cassert>
#include <cerrno>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "application/use_cases/backup_stick.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/paths/seabass_paths.hpp"
#include "application/use_cases/restore_stick_backup.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "stick_fixture.hpp"

#include "scratch_path.hpp"

using namespace seabass::application;
using namespace seabass::test_fixture;
using seabass::pathToUtf8;
namespace fs = std::filesystem;

namespace
{
std::string readAll(const fs::path &file)
{
    std::ifstream in(file, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), {});
}

// What makes the fake target a stick to the rule (paths::isStickRoot): a blank stick is a mount of its own,
// which a scratch folder is not. The folder a mount point leaves in its place has no such mark.
const char *const StickMark = ".test-this-is-the-stick";

std::map<std::string, std::string> filesUnder(const fs::path &root)
{
    std::map<std::string, std::string> files;
    std::error_code ec;
    if (!fs::exists(root, ec)) {
        return files;
    }
    for (const auto &entry : fs::recursive_directory_iterator(root, ec)) {
        if (entry.is_regular_file(ec) && entry.path().filename() != StickMark) {
            files[seabass::pathToGenericUtf8(fs::relative(entry.path(), root))] = readAll(entry.path());
        }
    }
    return files;
}
// A restore that put everything back. On a stick the restore also looks at the Engine library's covers, and
// this fixture's database has no cover table, which it warns of: that warning alone is not a problem here.
bool restoredWhole(const RestoreSummary &summary)
{
    if (summary.status == RestoreSummary::Status::Restored) {
        return true;
    }
    if (summary.status != RestoreSummary::Status::RestoredWithProblems || !summary.writeErrors.empty() || !summary.rejected.empty()
        || !summary.partial.empty()) {
        return false;
    }
    for (const std::string &warning : summary.warnings) {
        if (warning.find("covers still depend on another drive's name") == std::string::npos) {
            return false;
        }
    }
    return true;
}
}  // namespace

int main()
{
    const fs::path root = seabass::testing::scratchRoot() / "seabass_pulled_restore_sweep";
    fs::remove_all(root);
    const fs::path stick = root / "stick";
    const fs::path archive = root / "Seabass Backups" / "STICK.zip";
    const fs::path target = root / "target";
    const fs::path away = root / "target.gone";

    writeFile(stick / "Contents" / "a.mp3", pseudoRandom(90'000, 1), 1'700'000'000);
    writeFile(stick / "Contents" / "Sub" / "b.mp3", pseudoRandom(40'000, 2), 1'700'000'001);
    writeFile(stick / "PIONEER" / "rekordbox" / "export.pdb", pseudoRandom(4096, 4), 1'700'000'003);
    writeFile(stick / "notes.txt", "a few words", 1'700'000'004);
    createEngineDb(stick / "Engine Library" / "Database2" / "m.db");

    seabass::infrastructure::paths::setStickRootRuleForTesting(
        [](const fs::path &folder) { return fs::exists(folder / StickMark); });

    BackupStickOptions backup;
    backup.stickRoot = stick;
    backup.archivePath = archive;
    backup.stickIdentifier = "uuid";
    backup.stickLabel = "STICK";
    assert(BackupStick::execute(backup).status == BackupOutcomeStatus::Complete);
    const auto original = filesUnder(stick);
    assert(original.size() == 5);

    const auto restoreOnto = [&]() {
        RestoreOptions options;
        options.archivePath = archive;
        options.targetRoot = target;
        return RestoreStickBackup::execute(options);
    };

    // Replaced through a temporary file beside it, unlike a file that is not there yet.
    const std::string replaced = "Contents/a.mp3";
    const std::string older = pseudoRandom(50'000, 9);
    const auto prepareTarget = [&] {
        fs::remove_all(target);
        fs::create_directories(target);
        std::ofstream(target / StickMark) << "x";
        writeFile(target / "Contents" / "a.mp3", older, 1'600'000'000);
    };

    // The progress reports of a restore with no pull.
    std::size_t steps = 0;
    {
        prepareTarget();
        RestoreOptions options;
        options.archivePath = archive;
        options.targetRoot = target;
        options.onProgress = [&](const RestoreProgress &) { ++steps; };
        const RestoreSummary summary = RestoreStickBackup::execute(options);
        assert(restoredWhole(summary) && "the restore finishes with no pull");
        assert(filesUnder(target) == original);
    }
    std::cout << "the restore reports progress " << steps << " times\n";
    assert(steps >= 5);

    // Once with every close still waiting when the stick goes (#524): the files are closed later, by other
    // threads, and on a FAT stick each of those closes takes a tenth of a second.
    for (const auto &[mountPointStays, slowCloses] : {std::pair(false, false), std::pair(true, false), std::pair(false, true),
                                                     std::pair(true, true)}) {
        const std::string style = std::string(mountPointStays ? "an empty folder is left in its place" : "the folder is gone")
            + (slowCloses ? ", the files still being closed" : "");
        seabass::infrastructure::setDeferredCloseDelayForTesting(slowCloses ? 20 : 0);
        std::size_t pulledMidRestore = 0;
        std::size_t halfRestored = 0;
        std::size_t problems = 0;
        std::size_t pulledWhileClosing = 0;
        for (std::size_t pullAt = 0; pullAt <= steps + 1; ++pullAt) {
            fs::remove_all(away);
            prepareTarget();
            std::size_t seen = 0;
            bool taken = false;
            RestoreOptions options;
            options.archivePath = archive;
            options.targetRoot = target;
            options.targetIsStick = true;  // the stick-root rule applies: a mount point that stays is not the stick
            options.onProgress = [&](const RestoreProgress &) {
                if (!taken && seen++ >= pullAt) {
                    // Windows will not rename a folder that has a file open in it, and some reports come with
                    // one open: the pull is retried at the next report until the folder lets go.
                    std::error_code ec;
                    fs::rename(target, away, ec);
                    if (ec) {
                        return;
                    }
                    taken = true;
                    pulledWhileClosing += seabass::infrastructure::deferredClosesPending() > 0 ? 1 : 0;
                    if (mountPointStays) {
                        fs::create_directories(target);  // the empty folder the mount point leaves
                    }
                }
            };
            const RestoreSummary summary = RestoreStickBackup::execute(options);
            std::error_code ec;
            if (taken) {
                if (fs::exists(target, ec) && (!mountPointStays || !fs::is_empty(target, ec))) {
                    ++problems;
                    std::cerr << style << " at report " << pullAt << ": the restore made " << pathToUtf8(target) << " where the target was\n";
                }
                fs::remove_all(target, ec);
                fs::rename(away, target, ec);
                assert(!ec);
            }
            for (const std::string &error : summary.writeErrors) {
                if (error.find("another program") != std::string::npos) {
                    ++problems;
                    std::cerr << style << " at report " << pullAt << ": " << error << "\n";
                }
            }
            const bool finished = restoredWhole(summary);
            if (!finished) {
                ++pulledMidRestore;
            }
            // Whole or not there.
            const auto now = filesUnder(target);
            std::size_t present = 0;
            for (const auto &[name, bytes] : now) {
                if (name.size() > 20 && name.compare(name.size() - 20, 20, ".seabass-restore-tmp") == 0) {
                    continue;  // a half-written file of the pulled restore: the restore asked again clears it
                }
                if (!finished && name == replaced && bytes == older) {
                    continue;  // not replaced yet
                }
                const auto was = original.find(name);
                if (was == original.end() || was->second != bytes) {
                    ++problems;
                    std::cerr << style << " at report " << pullAt << ": " << name << " on the target is not as the backup holds it ("
                              << bytes.size() << " bytes)\n";
                } else {
                    ++present;
                }
            }
            if (!finished && now.count(replaced) == 0) {
                ++problems;
                std::cerr << style << " at report " << pullAt << ": " << replaced << " is gone, neither the older one nor the backup's is there\n";
            }
            if (finished && present != original.size()) {
                ++problems;
                std::cerr << style << " at report " << pullAt << ": reported Restored with " << present << " of " << original.size()
                          << " files there\n";
            }
            halfRestored += (!finished && present > 0 && present < original.size()) ? 1 : 0;
            // And asked again, it finishes (#85).
            if (!finished) {
                RestoreOptions again;
                again.archivePath = archive;
                again.targetRoot = target;
                again.targetIsStick = true;
                const RestoreSummary resumed = RestoreStickBackup::execute(again);
                if (!restoredWhole(resumed)) {
                    ++problems;
                    std::cerr << style << " at report " << pullAt << ": the restore asked again does not finish: " << resumed.message << " status " << static_cast<int>(resumed.status) << " write errors " << resumed.writeErrors.size() << " rejected " << resumed.rejected.size() << " warnings " << resumed.warnings.size() << (resumed.warnings.empty() ? std::string() : " [" + resumed.warnings.front() + "]") << " partial " << resumed.partial.size() << (resumed.writeErrors.empty() ? std::string() : " first: " + resumed.writeErrors.front()) << "\n";
                }
                if (filesUnder(target) != original) {
                    ++problems;
                    std::cerr << style << " at report " << pullAt << ": after the restore asked again the files are not the backup's\n";
                }
            }
        }
        std::cout << style << ": " << pulledMidRestore << " of " << steps + 2 << " pulls caught the restore before it finished, " << halfRestored
                  << " left the target half restored\n";
        assert(pulledMidRestore > 0 && "the sweep pulls the target mid-restore somewhere");
        assert(halfRestored > 0 && "the sweep meets a restore that is part done, or it proves nothing about resuming it");
#if !defined(_WIN32)
        assert((!slowCloses || pulledWhileClosing > 0) && "files were still waiting to be closed at a pull");
#endif
        assert(problems == 0 && "every pull leaves whole files and the restore can be asked again until it is done");
    }
    seabass::infrastructure::setDeferredCloseDelayForTesting(0);
    std::cout << "pulled_restore_sweep: a restore pulled at every step leaves whole files and resumes\n";
    return 0;
}
