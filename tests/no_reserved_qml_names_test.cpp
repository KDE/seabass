// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// No QML or JavaScript variable has a name that older Qt keeps for itself.
//
// "const long = 1;" loads with a newer Qt. To the QML parser of Qt 6.8, which
// the Mac package is built with, long is a reserved word: the whole file does
// not load there. Only names after const, let and var are looked at.
//
// Nor has a property of ours the name of one an Item has already and newer Qt
// has made final: "readonly property int left" on a Button loads with Qt 6.8
// to 6.11, and with 6.12 it is "Cannot override FINAL property" and no page.
// By the name alone, whatever the object is. Not x and y, which a QtObject of
// ours has.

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

bool declaresReserved(const std::string &line)
{
    static const std::regex declared(R"(\b(const|let|var)\s+(abstract|boolean|byte|char|double|final|float|goto|int|long|)"
                                     R"(native|short|synchronized|throws|transient|volatile)\b)");
    std::smatch match;
    if (!std::regex_search(line, match, declared)) {
        return false;
    }
    return line.substr(0, static_cast<std::size_t>(match.position())).find("//") == std::string::npos;
}

bool overridesFinal(const std::string &line)
{
    // The final ones of QQuickItem in Qt 6.12's plugins.qmltypes.
    static const std::regex declared(R"(^\s*((default|required|readonly|final|virtual|override)\s+)*property\s+[\w.<>]+\s+(parent|z|width|height|)"
                                     R"(opacity|visible|childrenRect|anchors|left|right|horizontalCenter|top|bottom|)"
                                     R"(verticalCenter|baseline|focus|activeFocus|activeFocusOnTab|transform|layer)\b)");
    return std::regex_search(line, declared);
}

int scan(const fs::path &folder, const fs::path &root, int &read)
{
    int hits = 0;
    for (const auto &entry : fs::recursive_directory_iterator(folder)) {
        const fs::path ext = entry.path().extension();
        if (!entry.is_regular_file() || (ext != ".qml" && ext != ".js")) {
            continue;
        }
        ++read;
        std::ifstream in(entry.path(), std::ios::binary);
        int number = 0;
        for (std::string line; std::getline(in, line);) {
            ++number;
            if (declaresReserved(line)) {
                std::cerr << "FAIL: " << seabass::pathToGenericUtf8(fs::relative(entry.path(), root)) << ":" << number
                          << " names a variable with a word Qt 6.8 reserves, so the file does not load there. "
                             "Name it something else.\n";
                ++hits;
            }
            if (overridesFinal(line)) {
                std::cerr << "FAIL: " << seabass::pathToGenericUtf8(fs::relative(entry.path(), root)) << ":" << number
                          << " gives a property a name an Item has already, which Qt 6.12 refuses, so the file does not "
                             "load there. Name it something else.\n";
                ++hits;
            }
        }
    }
    return hits;
}

}  // namespace

int main()
{
    // The check itself, on what it must and must not catch.
    int bad = 0;
    for (const char *line : {"const long = 1;", "    let short = 2;", "for (const int of list) {", "var  double=3;"}) {
        if (!declaresReserved(line)) {
            std::cerr << "FAIL: does not see the name in: " << line << "\n";
            ++bad;
        }
    }
    for (const char *line : {"const longRow = 1;", "property int count: 0", "// const long = 1;", "let belong = 2;",
                             "readonly property double part: 0.5"}) {
        if (declaresReserved(line)) {
            std::cerr << "FAIL: sees a name in: " << line << "\n";
            ++bad;
        }
    }

    for (const char *line : {"readonly property int left: 1", "    property alias visible: box.visible",
                             "required property var parent", "property list<Item> layer", "  property real baseline"}) {
        if (!overridesFinal(line)) {
            std::cerr << "FAIL: does not see the property in: " << line << "\n";
            ++bad;
        }
    }
    for (const char *line : {"property int leftOut: 1", "// property int left: 1", "property int count: left", "left: parent.left",
                             "property string visibleText", "property var item; visible: true"}) {
        if (overridesFinal(line)) {
            std::cerr << "FAIL: sees a property in: " << line << "\n";
            ++bad;
        }
    }

    const fs::path root = seabass::pathFromUtf8(SEABASS_SOURCE_DIR);
    int pages = 0;
    int tests = 0;
    bad += scan(root / "src", root, pages);
    bad += scan(root / "tests", root, tests);
    std::cout << pages << " files of src read, " << tests << " of tests\n";
    if (pages < 50 || tests < 50) {
        std::cerr << "FAIL: too few files read for this to mean anything\n";
        ++bad;
    }
    return bad ? 1 : 0;
}
