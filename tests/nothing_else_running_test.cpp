// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Every test program that can reach the DJ-software guard installs the
// "nothing running" scan (tests/nothing_else_running.hpp) first thing in
// main(). The guard refuses every save while rekordbox or Engine DJ is
// open on the machine, and a developer's rekordbox is often open: on
// 2026-12-07 eleven tests of the Mac suite went red that way, in five
// binaries the 2026-11-20 round (0f23ad0f) had not reached, none of them
// about the guard. A reviewer does not see a missing first line; this
// does.
//
// Reaching the guard: a test source under tests/ that names the edit
// session or its registry (every save goes through them), or includes
// one of the controllers that ask the detector themselves. The guard's
// own test, write_guard_test, installs scans of its own and has the seam
// too. The QML harness (tests/qml/*.cpp) is left out on purpose: it keeps
// the real scan, which tst_HarnessProcessScan pins, so that the live lane
// sees the rig's fake rekordbox.
#include <cassert>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <regex>
#include <string>
#include <vector>

#include "../src/infrastructure/paths/utf8_path.hpp"

namespace fs = std::filesystem;

namespace
{

bool reachesTheGuard(const std::string &source)
{
    static const std::regex reaches(
        R"(LibraryEditSession|EditSessionRegistry|gui/edit/(library_edit_session|edit_session_registry)\.hpp)"
        R"(|gui/(stick_backup|clone_stick|format_usb|cleanup|restore_stick_backup|stick_performance|dj_software_guard)_controller\.hpp)"
        R"(|gui/write_guard\.hpp)");
    return std::regex_search(source, reaches);
}

bool installsTheSeam(const std::string &source)
{
    return source.find("assumeNothingElseRunning(") != std::string::npos;
}

}  // namespace

int main()
{
    const fs::path tests = fs::path(SEABASS_SOURCE_DIR) / "tests";
    std::vector<std::string> missing;
    int reaching = 0;
    for (const fs::directory_entry &entry : fs::directory_iterator(tests)) {
        if (!entry.is_regular_file() || entry.path().extension() != ".cpp") {
            continue;
        }
        std::ifstream in(entry.path(), std::ios::binary);
        const std::string source((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        if (!reachesTheGuard(source)) {
            continue;
        }
        ++reaching;
        if (!installsTheSeam(source)) {
            missing.push_back(seabass::pathToUtf8(entry.path().filename()));
        }
    }
    // The rule must bite: the suite has many such programs.
    assert(reaching >= 20);
    for (const std::string &file : missing) {
        std::cerr << "tests/" << file
                  << " reaches the DJ-software guard but never calls seabass::tests::assumeNothingElseRunning(): "
                     "add it as the first line of main() (see tests/nothing_else_running.hpp)\n";
    }
    assert(missing.empty());
    std::cout << "nothing_else_running_test: " << reaching << " test programs reach the guard, every one installs the seam\n";
    return 0;
}
