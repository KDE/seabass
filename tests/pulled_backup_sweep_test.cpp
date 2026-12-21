// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// #308, slice 7: Backup a stick with the stick pulled at every progress report of the backup.
//
// A small stick is backed up once to count the reports of the run, then again with the stick's folder renamed
// away at the Nth report (stickStillThere says it is gone) and put back after, as a pull and a replug do.
// Whatever the pull catches:
//   - the backup returns and does not throw; it says Complete only for a stick it read whole;
//   - nothing is made where the stick was;
//   - the same backup asked again once the stick is back finishes (or finds nothing to do), and the archive
//     it leaves, restored onto an empty target, holds every file of the stick as it is (a partial first run is
//     resumed, not left as the backup of the stick).

#include <cassert>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <string>

#include "application/use_cases/backup_stick.hpp"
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

std::map<std::string, std::string> filesUnder(const fs::path &root)
{
    std::map<std::string, std::string> files;
    std::error_code ec;
    if (!fs::exists(root, ec)) {
        return files;
    }
    for (const auto &entry : fs::recursive_directory_iterator(root, ec)) {
        if (entry.is_regular_file(ec)) {
            files[seabass::pathToGenericUtf8(fs::relative(entry.path(), root))] = readAll(entry.path());
        }
    }
    return files;
}

bool backedUp(const BackupStickOutcome &outcome)
{
    return outcome.status == BackupOutcomeStatus::Complete || outcome.status == BackupOutcomeStatus::NothingToDo;
}
}  // namespace

int main()
{
    const fs::path root = seabass::testing::scratchRoot() / "seabass_pulled_backup_sweep";
    fs::remove_all(root);
    const fs::path stick = root / "stick";
    const fs::path away = root / "stick.gone";
    const fs::path archive = root / "Seabass Backups" / "STICK.zip";
    const fs::path target = root / "restored";

    const auto makeStick = [&]() {
        fs::remove_all(stick);
        writeFile(stick / "Contents" / "a.mp3", pseudoRandom(90'000, 1), 1'700'000'000);
        writeFile(stick / "Contents" / "Sub" / "b.mp3", pseudoRandom(40'000, 2), 1'700'000'001);
        writeFile(stick / "PIONEER" / "rekordbox" / "export.pdb", pseudoRandom(4096, 4), 1'700'000'003);
        writeFile(stick / "notes.txt", "a few words", 1'700'000'004);
        createEngineDb(stick / "Engine Library" / "Database2" / "m.db");
    };
    const auto optionsFor = [&]() {
        BackupStickOptions options;
        options.stickRoot = stick;
        options.archivePath = archive;
        options.stickIdentifier = "uuid";
        options.stickLabel = "STICK";
        options.stickStillThere = [&] { return fs::is_directory(stick); };
        return options;
    };

    makeStick();
    const auto original = filesUnder(stick);
    assert(original.size() == 5);

    std::size_t steps = 0;
    {
        fs::remove_all(root / "Seabass Backups");
        BackupStickOptions options = optionsFor();
        options.onProgress = [&](const BackupProgress &) { ++steps; };
        assert(BackupStick::execute(options).status == BackupOutcomeStatus::Complete);
    }
    std::cout << "the backup reports progress " << steps << " times\n";
    assert(steps >= 5);

    std::size_t pulledMidBackup = 0;
    std::size_t problems = 0;
    for (std::size_t pullAt = 0; pullAt <= steps + 1; ++pullAt) {
        makeStick();
        fs::remove_all(root / "Seabass Backups");
        fs::remove_all(away);
        std::size_t seen = 0;
        bool taken = false;
        BackupStickOptions options = optionsFor();
        options.onProgress = [&](const BackupProgress &) {
            // Windows will not move a folder something inside it is open in, as it will not eject a busy
            // stick: the pull then happens at the first later report where nothing is held.
            if (!taken && seen++ >= pullAt) {
                std::error_code ec;
                fs::rename(stick, away, ec);
                taken = !ec;
            }
        };
        BackupStickOutcome first;
        bool threw = false;
        try {
            first = BackupStick::execute(options);
        } catch (const std::exception &e) {
            threw = true;
            ++problems;
            std::cerr << "pull at report " << pullAt << ": the backup threw: " << e.what() << "\n";
        }
        std::error_code ec;
        if (taken) {
            if (fs::exists(stick, ec)) {
                ++problems;
                std::cerr << "pull at report " << pullAt << ": the backup made " << pathToUtf8(stick) << " where the stick was\n";
                fs::remove_all(stick, ec);
            }
            fs::rename(away, stick, ec);
            assert(!ec);
        }
        if (!threw && !backedUp(first)) {
            ++pulledMidBackup;
        }
        // A first run that says it backed the stick up must hold what the stick held (a pull that cut a read
        // short must not have been reported as done).
        if (!threw && backedUp(first)) {
            fs::remove_all(target);
            fs::create_directories(target);
            RestoreOptions check;
            check.archivePath = archive;
            check.targetRoot = target;
            const RestoreSummary checked = RestoreStickBackup::execute(check);
            if (checked.status != RestoreSummary::Status::Restored || filesUnder(target) != original) {
                ++problems;
                std::cerr << "pull at report " << pullAt << ": the first backup said it was done, and its archive does not hold the stick's files\n";
            }
        }
        // The stick is back: the same backup asked again finishes, and the archive is the stick's.
        BackupStickOutcome again;
        try {
            again = BackupStick::execute(optionsFor());
        } catch (const std::exception &e) {
            ++problems;
            std::cerr << "pull at report " << pullAt << ": the backup asked again threw: " << e.what() << "\n";
            continue;
        }
        if (!backedUp(again)) {
            ++problems;
            std::cerr << "pull at report " << pullAt << ": the backup asked again does not finish (status "
                      << static_cast<int>(again.status) << ")\n";
            continue;
        }
        fs::remove_all(target);
        fs::create_directories(target);
        RestoreOptions restore;
        restore.archivePath = archive;
        restore.targetRoot = target;
        const RestoreSummary summary = RestoreStickBackup::execute(restore);
        if (summary.status != RestoreSummary::Status::Restored || filesUnder(target) != original) {
            ++problems;
            std::cerr << "pull at report " << pullAt << ": the archive after the second backup does not restore to the stick's files\n";
        }
    }
    std::cout << pulledMidBackup << " of " << steps + 2 << " pulls caught the backup before it finished\n";
    assert(pulledMidBackup > 0 && "the sweep pulls the stick mid-backup somewhere");
    assert(problems == 0 && "every pull leaves a backup that can be finished, and nothing where the stick was");
    std::cout << "pulled_backup_sweep: a backup with the stick pulled at every report finishes when the stick is back\n";
    return 0;
}
