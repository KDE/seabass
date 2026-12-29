// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

// A stick-shaped copy of tests/fixtures/anonymized_library's rekordbox
// tree, for a test that writes to it.
//
// USBANLZ is hard-linked rather than copied, because on Windows the copy
// was most of the test suite's time. It holds ~6,000 small analysis
// files, and Defender scans every newly created file the first time it
// is read: measured on the Windows shakedown laptop, a fresh copy of the
// tree took 13-15 s to make and 107-117 s to read once, a second read
// 3.2 s, and a tree of hard links to the already-scanned files 3.2 s.
// mirror_failure_fails_the_change_test makes sixteen copies and ran into
// ctest's 900 s cap; seabass_qml_tests pays the same per stick copy.
//
// A link is safe here because nothing writes an analysis file in place:
// every writer (anlz_file.cpp, the save loop's rollback through
// copyFileDurablyAtomic) goes through writeFileDurablyAtomic, a temp file
// renamed over the target, which replaces the link and leaves the
// committed fixture alone. A test that changes or re-times one of these
// files itself gives it a copy of its own first (ownAnalysisFile below):
// in place, through the link, it would change the committed fixture, and
// where the tests run as another user than the sources' owner (KDE's
// nightly) setting its time is refused outright. Everything else -- the rekordbox databases,
// which SQLite writes in place and which the mirror tests make
// read-only, and the settings files -- is really copied.
//
// Where a link cannot be made (the scratch folder on another volume than
// the source tree), it falls back to a copy, which is only slower.

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <system_error>

namespace seabass::testing
{

inline void copyPioneerFixture(const std::filesystem::path &from, const std::filesystem::path &to,
                               std::error_code &ec)
{
    namespace fs = std::filesystem;
    ec.clear();
    fs::create_directories(to, ec);
    if (ec) {
        return;
    }
    for (const fs::directory_entry &entry : fs::directory_iterator(from, ec)) {
        const fs::path target = to / entry.path().filename();
        if (entry.path().filename() == "USBANLZ") {
            std::error_code linkEc;
            fs::copy(entry.path(), target, fs::copy_options::recursive | fs::copy_options::create_hard_links,
                     linkEc);
            if (!linkEc) {
                continue;
            }
            fs::remove_all(target, linkEc);
        }
        fs::copy(entry.path(), target, fs::copy_options::recursive, ec);
        if (ec) {
            return;
        }
    }
}

// The file's own copy, its link to the fixture broken (copied beside it,
// then renamed over it), so it can be changed or re-timed alone. Its time
// is the one it had.
inline void ownAnalysisFile(const std::filesystem::path &file)
{
    namespace fs = std::filesystem;
    const fs::file_time_type time = fs::last_write_time(file);
    fs::path own = file;
    own += ".own";
    fs::copy_file(file, own, fs::copy_options::overwrite_existing);
    fs::remove(file);
    fs::rename(own, file);
    fs::last_write_time(file, time);
}

// The library copied to `root` as one written almost two days ago: what a test
// writes later is later by more than any change of time zone makes it, however
// long the test takes, and so is a backup dated 15 hours after the library.
inline void dateLibraryBack(const std::filesystem::path &root)
{
    namespace fs = std::filesystem;
    const auto then = fs::file_time_type::clock::now() - std::chrono::hours(40);
    for (const fs::path &folder : {root / "PIONEER" / "rekordbox", root / "Engine Library" / "Database2"}) {
        std::error_code ec;
        for (const fs::directory_entry &entry : fs::directory_iterator(folder, ec)) {
            if (entry.is_regular_file()) {
                fs::last_write_time(entry.path(), then);
            }
        }
    }
}
inline constexpr std::int64_t BackedUpLaterSeconds = 15 * 3600;

}  // namespace seabass::testing
