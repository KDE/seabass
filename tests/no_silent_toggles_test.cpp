// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Every Switch and RadioButton in the QML, and SeabassCheckBox, answers a
// screen reader as a click does.
//
// Before Qt 6.12 a screen reader's toggle set a control's state with no
// toggled() and no clicked(), so a page that listens to those never heard
// of it: the box showed a tick and the Sync page counted 0 selected
// (common/SeabassCheckBox.qml has the story). Each of these controls takes
// `Accessible.onToggleAction: click()` and `Accessible.onPressAction:
// click()`. A new one without them would be silent to screen readers on
// exactly the systems an author is least likely to test with, so it fails
// here instead. The handlers have to come within the control's first few
// lines, where they are put, so a nested control's handlers cannot count
// for the one around it.

#include <filesystem>
#include <fstream>
#include <iostream>
#include <regex>
#include <string>
#include <vector>

#include "../src/infrastructure/paths/utf8_path.hpp"

namespace fs = std::filesystem;

namespace {

// How far below the opening line both handlers must appear.
constexpr std::size_t HandlerWindow = 6;

bool handlersWithin(const std::vector<std::string> &lines, std::size_t from)
{
    bool toggle = false;
    bool press = false;
    for (std::size_t i = from; i < lines.size() && i <= from + HandlerWindow; ++i) {
        toggle = toggle || lines[i].find("Accessible.onToggleAction:") != std::string::npos;
        press = press || lines[i].find("Accessible.onPressAction:") != std::string::npos;
    }
    return toggle && press;
}

} // namespace

int main()
{
    const fs::path sourceDir = seabass::pathFromUtf8(SEABASS_SOURCE_DIR);
    const fs::path qmlRoot = sourceDir / "src" / "gui" / "qml";
    if (!fs::is_directory(qmlRoot)) {
        std::cerr << "FAIL: " << qmlRoot << " is not a directory; this test cannot check anything.\n";
        return 1;
    }

    // A Switch or RadioButton opening a block, at the start of a line or
    // after a property name (`delegate: RadioButton {`). The character
    // before has to be a colon or space, so other names ending in these
    // words do not match.
    const std::regex control(R"((^|[:\s])(Switch|RadioButton)\s*\{)");
    // The base of every check box.
    const std::regex checkBoxBase(R"(^CheckBox\s*\{)");

    std::vector<std::string> silent;
    std::size_t filesScanned = 0;
    std::size_t controls = 0;
    bool checkBoxChecked = false;
    for (const auto &entry : fs::recursive_directory_iterator(qmlRoot)) {
        if (!entry.is_regular_file() || entry.path().extension() != ".qml") {
            continue;
        }
        std::ifstream in(entry.path());
        if (!in) {
            continue;
        }
        ++filesScanned;
        std::vector<std::string> lines;
        for (std::string line; std::getline(in, line);) {
            lines.push_back(line);
        }
        const bool isCheckBox = entry.path().filename() == "SeabassCheckBox.qml";
        for (std::size_t i = 0; i < lines.size(); ++i) {
            const bool opens = std::regex_search(lines[i], control) ||
                               (isCheckBox && std::regex_search(lines[i], checkBoxBase));
            if (!opens) {
                continue;
            }
            if (isCheckBox) {
                checkBoxChecked = true;
            } else {
                ++controls;
            }
            // The base CheckBox explains itself at length before its
            // handlers; give it room for that comment.
            const std::size_t from = i + 1;
            const bool ok = isCheckBox ? [&] {
                for (std::size_t j = from; j < lines.size() && j <= from + 20; ++j) {
                    if (handlersWithin(lines, j)) {
                        return true;
                    }
                }
                return false;
            }()
                                       : handlersWithin(lines, from);
            if (!ok) {
                silent.push_back(seabass::pathToGenericUtf8(fs::relative(entry.path(), sourceDir)) + ":" +
                                 std::to_string(i + 1));
            }
        }
    }

    // It has to be able to fail: no files, no control, or no SeabassCheckBox
    // found means the scan looked in the wrong place.
    if (filesScanned == 0 || controls == 0 || !checkBoxChecked) {
        std::cerr << "FAIL: scanned " << filesScanned << " QML file(s), found " << controls
                  << " Switch/RadioButton and " << (checkBoxChecked ? "" : "no ")
                  << "SeabassCheckBox; this test proved nothing.\n";
        return 1;
    }
    if (!silent.empty()) {
        std::cerr << "FAIL: " << silent.size()
                  << " control(s) without Accessible.onToggleAction: click() and Accessible.onPressAction: click()"
                     " right after the opening line:\n";
        for (const auto &hit : silent) {
            std::cerr << "  " << hit << "\n";
        }
        return 1;
    }
    std::cout << controls << " Switch/RadioButton and SeabassCheckBox in " << filesScanned
              << " QML file(s) answer a screen reader as a click does\n";
    return 0;
}
