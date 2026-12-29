// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// The steps of tools/restore-failing-drive.sh (#524): an exact restore onto a
// drive that starts to fail while files are written and closed. The script
// makes the drive, an image file, and switches the fault on when this program
// asks for it. Not a test of the suite: it needs root for the drive.
//
//   prepare <work>                  a stick's files in <work>/source, and their backup
//   target <mount>                  the drive as it was: an older song, and files the backup lacks
//   restore <work> <mount> <when>   the restore; asks for the fault: never, middle, blip or last
//   check <work> <mount>            what is on the drive, once it was mounted anew
//   again <work> <mount>            the restore asked again, the drive plugged in anew
//
// Each prints "key=value" lines. Exit 0: the step ran, whatever it found.
//
// SAFETY: writes in <work> and <mount> only.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#include "application/use_cases/backup_stick.hpp"
#include "application/use_cases/restore_stick_backup.hpp"
#include "infrastructure/durable_file_write.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "stick_fixture.hpp"

using namespace seabass::application;
using namespace seabass::test_fixture;
namespace fs = std::filesystem;

namespace
{

constexpr int Songs = 160;
constexpr std::size_t SongBytes = 1'000'000;
const std::string OlderSong = "Contents/song 001.mp3";

std::string songName(int n)
{
    std::string digits = std::to_string(n);
    digits.insert(0, 3 - digits.size(), '0');
    return "Contents/song " + digits + ".mp3";
}

struct Extra
{
    std::string name;
    std::string bytes;
};

// On the drive and not in the backup: an exact restore removes them, last.
std::vector<Extra> extras()
{
    std::vector<Extra> all;
    for (int n = 0; n < 5; ++n) {
        all.push_back({"My own folder/recording " + std::to_string(n) + ".wav", pseudoRandom(300'000, 900 + n)});
    }
    all.push_back({"Contents/not in the backup.mp3", pseudoRandom(500'000, 950)});
    return all;
}

fs::path archiveIn(const fs::path &work)
{
    return work / "Seabass Backups" / "STICK.zip";
}

void say(const fs::path &file)
{
    std::ofstream(file) << "x";
}

// Until the script has done its part. It polls, and so does this.
bool answered(const fs::path &file)
{
    for (int i = 0; i < 1200; ++i) {
        std::error_code ec;
        if (fs::exists(file, ec)) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    return false;
}

int prepare(const fs::path &work)
{
    const fs::path source = work / "source";
    for (int n = 1; n <= Songs; ++n) {
        writeFile(source / songName(n), pseudoRandom(SongBytes, n), 1'700'000'000 + n * 2);
    }
    writeFile(source / "PIONEER" / "rekordbox" / "export.pdb", pseudoRandom(4096, 500), 1'700'000'000);
    createEngineDb(source / "Engine Library" / "Database2" / "m.db");
    BackupStickOptions options;
    options.stickRoot = source;
    options.archivePath = archiveIn(work);
    options.stickIdentifier = "uuid";
    options.stickLabel = "STICK";
    if (BackupStick::execute(options).status != BackupOutcomeStatus::Complete) {
        std::cerr << "the backup was not made\n";
        return 1;
    }
    std::cout << "songs=" << Songs << "\n";
    return 0;
}

int target(const fs::path &mount)
{
    writeFile(mount / OlderSong, pseudoRandom(50'000, 999), 1'600'000'000);
    for (const Extra &extra : extras()) {
        writeFile(mount / extra.name, extra.bytes, 1'600'000'000);
    }
    std::cout << "extras=" << extras().size() << "\n";
    return 0;
}

// As the page takes it: everything is back. The fixture's Engine library has
// no table of covers, which is warned of; that alone is no problem here.
bool saidWhole(const RestoreSummary &summary)
{
    if (summary.status == RestoreSummary::Status::Restored) {
        return true;
    }
    return summary.status == RestoreSummary::Status::RestoredWithProblems && summary.writeErrors.empty() && summary.rejected.empty()
        && summary.partial.empty() && !summary.flushFailed && !summary.targetWriteFailed
        && std::all_of(summary.warnings.begin(), summary.warnings.end(), [](const std::string &warning) {
               return warning.find("covers still depend on another drive's name") != std::string::npos;
           });
}

void tell(const RestoreSummary &summary)
{
    const char *status = "?";
    switch (summary.status) {
    case RestoreSummary::Status::Restored:
        status = "Restored";
        break;
    case RestoreSummary::Status::RestoredWithProblems:
        status = "RestoredWithProblems";
        break;
    case RestoreSummary::Status::Cancelled:
        status = "Cancelled";
        break;
    case RestoreSummary::Status::Failed:
        status = "Failed";
        break;
    }
    std::cout << "status=" << status << "\nsaid_whole=" << saidWhole(summary) << "\nflush_failed=" << summary.flushFailed << "\nwrite_failed=" << summary.targetWriteFailed
              << "\ndrive_removed=" << summary.driveRemoved << "\nfiles_written=" << summary.filesWritten
              << "\nextras_removed=" << summary.extrasRemoved << "\nwrite_errors=" << summary.writeErrors.size()
              << "\nmessage=" << summary.message << "\n";
    for (std::size_t i = 0; i < std::min<std::size_t>(3, summary.writeErrors.size()); ++i) {
        std::cout << "write_error=" << summary.writeErrors[i] << "\n";
    }
    for (const std::string &warning : summary.warnings) {
        std::cout << "warning=" << warning << "\n";
    }
}

RestoreOptions optionsFor(const fs::path &work, const fs::path &mount)
{
    RestoreOptions options;
    options.archivePath = archiveIn(work);
    options.targetRoot = mount;
    options.targetIsStick = true;
    options.exact = true;
    return options;
}

int restore(const fs::path &work, const fs::path &mount, const std::string &when)
{
    using seabass::infrastructure::deferredClosesPending;
    std::atomic<bool> asked = false;
    std::atomic<bool> heard = true;
    std::size_t waiting = 0;
    RestoreOptions options = optionsFor(work, mount);
    options.onProgress = [&](const RestoreProgress &progress) {
        if (asked || when == "never") {
            return;
        }
        const bool now = when == "last"
            ? progress.phase == RestoreProgress::Phase::Flushing && progress.filesDone >= progress.filesTotal
            : progress.phase == RestoreProgress::Phase::Writing && progress.filesDone >= progress.filesTotal / 3
                && deferredClosesPending() > 0;
        if (!now || asked.exchange(true)) {
            return;
        }
        waiting = deferredClosesPending();
        say(work / "ask");
        heard = answered(work / "failing");
        if (when == "blip" && heard) {
            // What waits is closed, and so sent out, while the drive fails.
            for (int i = 0; i < 600 && deferredClosesPending() > 0; ++i) {
                std::this_thread::sleep_for(std::chrono::milliseconds(50));
            }
            std::cout << "waiting_after=" << deferredClosesPending() << "\n";
            say(work / "ask-back");
            heard = answered(work / "works-again");
        }
    };
    const RestoreSummary summary = RestoreStickBackup::execute(options);
    std::cout << "asked=" << asked << "\nheard=" << heard << "\nwaiting_to_be_closed=" << waiting << "\n";
    tell(summary);
    return 0;
}

int check(const fs::path &work, const fs::path &mount)
{
    std::size_t whole = 0;
    std::size_t missing = 0;
    std::size_t other = 0;
    std::size_t files = 0;
    for (const auto &entry : fs::recursive_directory_iterator(work / "source")) {
        if (!entry.is_regular_file()) {
            continue;
        }
        ++files;
        const fs::path there = mount / fs::relative(entry.path(), work / "source");
        std::error_code ec;
        if (!fs::exists(there, ec)) {
            ++missing;
        } else if (readFile(there) == readFile(entry.path())) {
            ++whole;
        } else {
            ++other;
        }
    }
    std::size_t kept = 0;
    std::size_t gone = 0;
    std::size_t damaged = 0;
    for (const Extra &extra : extras()) {
        std::error_code ec;
        if (!fs::exists(mount / extra.name, ec)) {
            ++gone;
        } else if (readFile(mount / extra.name) == extra.bytes) {
            ++kept;
        } else {
            ++damaged;
        }
    }
    const std::string older = readFile(mount / OlderSong);
    std::cout << "files=" << files << "\nwhole=" << whole << "\nmissing=" << missing << "\nother=" << other
              << "\nextras_kept=" << kept << "\nextras_gone=" << gone << "\nextras_damaged=" << damaged << "\nolder_song="
              << (older == pseudoRandom(50'000, 999) ? "older" : older == pseudoRandom(SongBytes, 1) ? "new" : "neither") << "\n";
    return 0;
}

int again(const fs::path &work, const fs::path &mount)
{
    RestoreOptions options = optionsFor(work, mount);
    options.targetPartlyRestored = true;
    EarlierFailedFlush earlier;
    earlier.unplugged = true;
    options.earlierFailedFlush = earlier;
    tell(RestoreStickBackup::execute(options));
    return 0;
}

}  // namespace

int main(int argc, char **argv)
{
    const std::vector<std::string> args(argv + 1, argv + argc);
    seabass::infrastructure::startDeferredCloses();
    try {
        if (args.size() == 2 && args[0] == "prepare") {
            return prepare(seabass::pathFromUtf8(args[1]));
        }
        if (args.size() == 2 && args[0] == "target") {
            return target(seabass::pathFromUtf8(args[1]));
        }
        if (args.size() == 4 && args[0] == "restore"
            && (args[3] == "never" || args[3] == "middle" || args[3] == "blip" || args[3] == "last")) {
            return restore(seabass::pathFromUtf8(args[1]), seabass::pathFromUtf8(args[2]), args[3]);
        }
        if (args.size() == 3 && args[0] == "check") {
            return check(seabass::pathFromUtf8(args[1]), seabass::pathFromUtf8(args[2]));
        }
        if (args.size() == 3 && args[0] == "again") {
            return again(seabass::pathFromUtf8(args[1]), seabass::pathFromUtf8(args[2]));
        }
    } catch (const std::exception &e) {
        std::cerr << "stopped: " << e.what() << "\n";
        return 1;
    }
    std::cerr << "run by tools/restore-failing-drive.sh, see there\n";
    return 2;
}
