// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// No plain ProgressBar in the QML: every one is a ProgressTrack.
//
// Under org.kde.breeze, the style Seabass has on a Plasma desktop, the
// style's own ProgressBar throws a TypeError for every piece of its moving
// stripe, also when the bar is not indeterminate (#303), and it looks like
// none of the app's other bars. ProgressTrack draws its own. Nothing on
// another platform shows a new plain one, so it fails here instead.

#include <filesystem>
#include <fstream>
#include <iostream>
#include <regex>
#include <string>
#include <vector>

#include "../src/infrastructure/paths/utf8_path.hpp"

namespace fs = std::filesystem;

int main()
{
    const fs::path sourceDir = seabass::pathFromUtf8(SEABASS_SOURCE_DIR);
    const fs::path qmlRoot = sourceDir / "src" / "gui" / "qml";
    if (!fs::is_directory(qmlRoot)) {
        std::cerr << "FAIL: " << qmlRoot << " is not a directory; this test cannot check anything.\n";
        return 1;
    }

    // A ProgressBar opening a block, at the start of a line or after a
    // property name, as in `contentItem: ProgressBar {`.
    const std::regex plain(R"((^|[:\s])ProgressBar\s*\{)");
    const std::regex ours(R"((^|[:\s])ProgressTrack\s*\{)");

    std::vector<std::string> hits;
    std::size_t filesScanned = 0;
    std::size_t progressTracks = 0;
    for (const auto &entry : fs::recursive_directory_iterator(qmlRoot)) {
        if (!entry.is_regular_file() || entry.path().extension() != ".qml") {
            continue;
        }
        // The base of ours, and the save dialog's, which draws its own
        // background and content too.
        if (entry.path().filename() == "ProgressTrack.qml" || entry.path().filename() == "WriteProgressDialog.qml") {
            continue;
        }
        std::ifstream in(entry.path());
        if (!in) {
            continue;
        }
        ++filesScanned;
        std::string line;
        int lineNumber = 0;
        while (std::getline(in, line)) {
            ++lineNumber;
            if (std::regex_search(line, plain)) {
                hits.push_back(seabass::pathToGenericUtf8(fs::relative(entry.path(), sourceDir)) + ":" +
                               std::to_string(lineNumber));
            }
            if (std::regex_search(line, ours)) {
                ++progressTracks;
            }
        }
    }

    // It has to be able to fail. No files, or not one ProgressTrack
    // found, means the scan looked in the wrong place.
    if (filesScanned == 0 || progressTracks == 0) {
        std::cerr << "FAIL: scanned " << filesScanned << " QML file(s) and found " << progressTracks
                  << " ProgressTrack; this test proved nothing.\n";
        return 1;
    }
    if (!hits.empty()) {
        std::cerr << "FAIL: " << hits.size() << " plain ProgressBar(s); use ProgressTrack:\n";
        for (const auto &hit : hits) {
            std::cerr << "  " << hit << "\n";
        }
        return 1;
    }
    std::cout << "no plain ProgressBar in " << filesScanned << " QML file(s); " << progressTracks
              << " ProgressTrack\n";
    return 0;
}
