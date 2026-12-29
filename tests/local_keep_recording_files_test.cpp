// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// LocalKeepRecordingFiles on a real folder:
//
//   - sweepLeftovers() removes the encoder's leftover temporary files
//     older than a day, with or without their FLAC beside them, and says
//     each; it leaves a younger one, one whose FLAC a job has in hand, one
//     whose name only looks like one (no 16 hex digits, an audio extension
//     after the suffix), a link named like one (and what it points to), a
//     folder named like one, and one in a folder below;
//   - isWithin(): a folder inside the root, the root itself, a folder
//     still to be made inside it, and one outside it;
//   - withinByDevice(), the device rule, with device numbers given: a root
//     that is a mount point takes what is on its device, unless the root is
//     on the home folder's device; a root that is no mount point takes
//     nothing by device.

#include "infrastructure/local/local_keep_recording_files.hpp"

#include "infrastructure/audio/recording_temp_names.hpp"
#include "infrastructure/long_paths.hpp"
#include "infrastructure/paths/utf8_path.hpp"
#include "read_stops.hpp"
#include "scratch_path.hpp"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

// Last: on Windows it brings in windows.h's macros, which the headers
// above need not meet.
#include "folder_link.hpp"

namespace fs = std::filesystem;
using seabass::infrastructure::LocalKeepRecordingFiles;

namespace
{

int failures = 0;

void check(bool ok, const std::string &what)
{
    if (ok) {
        std::cout << "ok: " << what << "\n";
    } else {
        std::cout << "FAILED: " << what << "\n";
        ++failures;
    }
}

void writeFile(const fs::path &path, const std::string &content, std::chrono::hours age)
{
    std::ofstream(path, std::ios::binary) << content;
    fs::last_write_time(path, fs::file_time_type::clock::now() - age);
}

#if defined(_WIN32)
// The last-write time of `path` itself, `age` ago, through the handle
// Windows gives for it: FILE_FLAG_BACKUP_SEMANTICS opens a folder, and
// FILE_FLAG_OPEN_REPARSE_POINT a link rather than what it points at.
void setOwnAge(const fs::path &path, std::chrono::hours age)
{
    const HANDLE handle = ::CreateFileW(path.c_str(), FILE_WRITE_ATTRIBUTES,
                                        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                                        FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (handle == INVALID_HANDLE_VALUE) {
        throw std::runtime_error("opening " + seabass::pathToUtf8(path) + " to set its time failed, Windows error "
                                 + std::to_string(::GetLastError()));
    }
    // FILETIME counts 100 ns since 1601; the system clock, since 1970.
    const auto since1970 = std::chrono::duration_cast<std::chrono::duration<long long, std::ratio<1, 10000000>>>(
        (std::chrono::system_clock::now() - age).time_since_epoch());
    const unsigned long long ticks = static_cast<unsigned long long>(since1970.count()) + 116444736000000000ULL;
    FILETIME when;
    when.dwLowDateTime = static_cast<DWORD>(ticks & 0xFFFFFFFFULL);
    when.dwHighDateTime = static_cast<DWORD>(ticks >> 32);
    const BOOL set = ::SetFileTime(handle, nullptr, nullptr, &when);
    const DWORD code = set ? 0 : ::GetLastError();
    ::CloseHandle(handle);
    if (!set) {
        throw std::runtime_error("setting the time of " + seabass::pathToUtf8(path) + " failed, Windows error "
                                 + std::to_string(code));
    }
}
#endif

// A folder's last-write time, `age` ago. libstdc++ on Windows (a MinGW
// build) cannot set a folder's: it opens the path without
// FILE_FLAG_BACKUP_SEMANTICS, which a folder needs, and Windows answers
// "Permission denied" (#185). On Windows it is set through the folder's
// own handle on every toolchain.
void setFolderAge(const fs::path &folder, std::chrono::hours age)
{
#if defined(_WIN32)
    setOwnAge(folder, age);
#else
    fs::last_write_time(folder, fs::file_time_type::clock::now() - age);
#endif
}

bool noteNames(const std::vector<std::string> &notes, const fs::path &path)
{
    for (const std::string &note : notes) {
        if (note.find(seabass::pathToUtf8(path)) != std::string::npos) {
            return true;
        }
    }
    return false;
}

void sweep(const fs::path &root)
{
    using seabass::infrastructure::audio::RecordingEncodeTempSuffix;
    const fs::path dir = root / "sweep";
    fs::create_directories(dir / "below");
    const std::chrono::hours old(25);
    const std::chrono::hours young(23);

    const fs::path oldEncode = dir / (std::string("Set.flac.0123456789abcdef") + RecordingEncodeTempSuffix);
    const fs::path oldOutsideAscii =
        dir / (std::string("Set \xC3\xA9.flac.fedcba9876543210") + RecordingEncodeTempSuffix);
    const fs::path youngEncode = dir / (std::string("Set.flac.00000000000000aa") + RecordingEncodeTempSuffix);
    const fs::path inHand = dir / (std::string("Busy.flac.00000000000000bb") + RecordingEncodeTempSuffix);
    const fs::path notHex = dir / (std::string("Set.flac.0123456789abcdeX") + RecordingEncodeTempSuffix);
    const fs::path shortToken = dir / (std::string("Set.flac.0123456789abcde") + RecordingEncodeTempSuffix);
    const fs::path audioAfter = dir / (std::string("Set.flac.0123456789abcdef") + RecordingEncodeTempSuffix + ".flac");
    const fs::path music = dir / "Set.flac";
    const fs::path pointedTo = dir / "elsewhere.bin";
    const fs::path link = dir / (std::string("Link.flac.00000000000000cc") + RecordingEncodeTempSuffix);
    const fs::path folderNamed = dir / (std::string("Dir.flac.00000000000000dd") + RecordingEncodeTempSuffix);
    const fs::path below = dir / "below" / (std::string("Set.flac.00000000000000ee") + RecordingEncodeTempSuffix);
    // An encoder's file whose FLAC is not beside it: never placed, so it
    // goes like any other.
    const fs::path encodeNoFlac = dir / (std::string("Never.flac.0000000000000033") + RecordingEncodeTempSuffix);

    for (const fs::path &p : {oldEncode, oldOutsideAscii, inHand, notHex, shortToken, audioAfter, music, pointedTo,
                              below, encodeNoFlac}) {
        writeFile(p, "bytes", old);
    }
    writeFile(youngEncode, "bytes", young);
    const bool noLinks = seabass::testing::diskHoldsNoLinks(dir);
    if (noLinks) {
        std::cout << "a link named like a leftover: NOT CHECKED here, this disk holds no links\n";
    } else {
        const std::string notLinked = seabass::testing::linkFile(pointedTo, link);
        check(notLinked.empty(), "the test made its link (" + notLinked + ")");
#if defined(_WIN32)
        // The link itself as old as the leftovers, so that only its being a
        // link keeps it: a file symlink made now is younger than a day, and a
        // sweep that took it for a file would leave it for its age alone
        // (#185: MinGW's library calls a file symlink a regular file).
        if (notLinked.empty()) {
            setOwnAge(link, old);
        }
#endif
    }
    fs::create_directory(folderNamed);
    setFolderAge(folderNamed, old);
    check(fs::last_write_time(folderNamed) < fs::file_time_type::clock::now() - young,
          "the folder named like a leftover is older than a day");

    LocalKeepRecordingFiles files;
    std::vector<std::string> asked;
    const std::vector<std::string> notes =
        files.sweepLeftovers(seabass::pathToUtf8(dir), [&asked](const std::string &flacName) {
            asked.push_back(flacName);
            return flacName == "Busy.flac";
        });
    check(!fs::exists(oldEncode) && noteNames(notes, oldEncode), "an old encoder leftover: removed and said");
    check(!fs::exists(oldOutsideAscii) && noteNames(notes, oldOutsideAscii),
          "an old leftover with a name outside ASCII: removed and said");
    check(fs::exists(music), "the FLAC beside a leftover is left");
    check(!fs::exists(encodeNoFlac) && noteNames(notes, encodeNoFlac),
          "an old encoder leftover without its FLAC: removed and said (unverified by definition)");
    check(notes.size() == 3, "nothing else is said: " + std::to_string(notes.size()) + " notes");
    check(fs::exists(youngEncode), "a leftover younger than a day: left (another Seabass may be writing it)");
    check(fs::exists(inHand), "a leftover of a FLAC a job has in hand: left");
    bool askedBusy = false;
    for (const std::string &name : asked) {
        askedBusy = askedBusy || name == "Busy.flac";
    }
    check(askedBusy, "the job registry is asked by the FLAC's name");
    check(fs::exists(notHex) && fs::exists(shortToken), "names without 16 hex digits: left");
    check(fs::exists(audioAfter) && fs::exists(music), "a name ending in .flac: left");
    if (!noLinks) {
        std::error_code linkEc;
        check(seabass::infrastructure::isLink(link, linkEc) && !linkEc && fs::exists(pointedTo),
              "a link named like a leftover: neither it nor what it points to");
    }
    check(fs::is_directory(folderNamed), "a folder named like a leftover: left");
    check(fs::exists(below), "a leftover in a folder below: not looked for");
}

void within(const fs::path &root)
{
    const fs::path stick = root / "stick";
    const fs::path inside = stick / "Sessions";
    const fs::path outside = root / "computer" / "Music";
    fs::create_directories(inside);
    fs::create_directories(outside);
    LocalKeepRecordingFiles files;
    const std::string stickText = seabass::pathToUtf8(stick);
    check(files.isWithin(seabass::pathToUtf8(inside), stickText) == std::optional<bool>(true), "a folder on the stick: within");
    check(files.isWithin(stickText, stickText) == std::optional<bool>(true), "the stick's root: within");
    check(files.isWithin(seabass::pathToUtf8(inside / "to" / "be" / "made"), stickText) == std::optional<bool>(true),
          "a folder still to be made on the stick: within");
    check(files.isWithin(seabass::pathToUtf8(outside), stickText) == std::optional<bool>(false),
          "a folder on this computer: not within");
    check(!files.isWithin(seabass::pathToUtf8(outside), seabass::pathToUtf8(root / "no-such-stick")).has_value(),
          "a stick that is not there: cannot tell");
}

void deviceRule()
{
    using seabass::infrastructure::WithinByDevice;
    using seabass::infrastructure::withinByDevice;
    // A stick: its root is a mount point (device 7 under device 1), home on 1.
    WithinByDevice stick;
    stick.root = 7;
    stick.aboveRoot = 1;
    stick.home = 1;
    stick.there = 7;
    check(withinByDevice(stick), "a stick's mount point: a path on its device (a bind mount of it) is within");
    WithinByDevice elsewhere = stick;
    elsewhere.there = 1;
    check(!withinByDevice(elsewhere), "a stick's mount point: a path on the computer's disk is not within by device");
    WithinByDevice homeUnknown = stick;
    homeUnknown.home.reset();
    check(withinByDevice(homeUnknown), "the home folder's device unknown: the rule stays in force");
    // A "stick" whose root is a mount point on the home folder's device (a
    // btrfs subvolume's top, /home): the rule does not apply.
    WithinByDevice onHome;
    onHome.root = 1;
    onHome.aboveRoot = 2;
    onHome.home = 1;
    onHome.there = 1;
    check(!withinByDevice(onHome), "a root that is a mount point on the home device: a folder there is not within by device");
    WithinByDevice topOnHome;
    topOnHome.root = 1;
    topOnHome.aboveRoot = 1;
    topOnHome.rootIsTop = true;
    topOnHome.home = 1;
    topOnHome.there = 1;
    check(!withinByDevice(topOnHome), "\"/\" on the home device as root: not within by device");
    WithinByDevice topElsewhere = topOnHome;
    topElsewhere.home = 3;
    check(withinByDevice(topElsewhere), "\"/\" as root, home on another device: within by device");
    // A root that is no mount point takes nothing by device.
    WithinByDevice plainFolder;
    plainFolder.root = 7;
    plainFolder.aboveRoot = 7;
    plainFolder.home = 1;
    plainFolder.there = 7;
    check(!withinByDevice(plainFolder), "a root that is not a mount point: nothing by device");
}

// A cover picture that is read only in part is not the picture (#296): a stream that stops early
// looks like the end of the file, and the prefix would be embedded as the whole cover.
void coverRead(const fs::path &root)
{
    const fs::path cover = root / "cover.jpg";
    const std::string bytes(4096, 'J');
    writeFile(cover, bytes, std::chrono::hours(0));
    LocalKeepRecordingFiles files;
    const auto whole = files.readFile(seabass::pathToUtf8(cover), 1 << 20);
    check(whole && *whole == bytes, "a cover that reads whole is handed on whole");
    {
        const seabass::testing::ReadStops stops(cover, 1000);
        check(!files.readFile(seabass::pathToUtf8(cover), 1 << 20), "a cover whose read stops after 1000 of 4096 bytes is refused");
    }
    check(!files.readFile(seabass::pathToUtf8(root / "absent.jpg"), 1 << 20), "a cover that is not there is refused");
    check(!files.readFile(seabass::pathToUtf8(cover), 100), "a cover over the limit is refused");
}

}  // namespace

int main()
{
    const fs::path root = seabass::testing::scratchRoot() / "local-keep-recording-files-test";
    fs::remove_all(root);
    fs::create_directories(root);
    sweep(root);
    within(root);
    deviceRule();
    coverRead(root);
    fs::remove_all(root);
    if (failures > 0) {
        std::cout << "local_keep_recording_files_test: " << failures << " FAILED\n";
        return 1;
    }
    std::cout << "local_keep_recording_files_test: all passed\n";
    return 0;
}
