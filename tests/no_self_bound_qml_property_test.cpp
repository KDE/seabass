// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// No property is handed itself where an object of that name was meant.
//
// "offers: offers" gives an object the one with that id, as long as the id is
// in the same component. In a Component or a delegate it is the object's own,
// still empty property: no error, and the page never gets it (#553).
// Components are told by their usual spelling: "Component {", "component Name:
// Item {", and an object
// given to delegate, header, footer, highlight or sourceComponent.

#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <regex>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include "../src/infrastructure/paths/utf8_path.hpp"

namespace fs = std::filesystem;

namespace
{

struct Use
{
    int line = 0;
    std::string name;
    int component = 0;
};

std::vector<Use> selfBound(const std::string &qml)
{
    static const std::regex aside(R"("(\\.|[^"\\])*"|//.*)");
    static const std::regex token(R"([{}]|\bid:\s*(\w+)|\b(\w+):\s*(\w+)\s*(?=[;}]|$))");
    static const std::regex opensComponent(
        R"((\bComponent|\bcomponent\s+\w+\s*:\s*[A-Z][\w.]*|\b(delegate|header|footer|highlight|sourceComponent)\s*:\s*[A-Z][\w.]*)\s*$)");
    std::map<std::string, std::set<int>> idsIn;  // id -> the components that have it
    std::vector<Use> uses;
    std::vector<int> component{0};
    std::vector<bool> opened;
    int components = 0;
    int number = 0;
    std::istringstream in(qml);
    for (std::string raw; std::getline(in, raw);) {
        ++number;
        const std::string line = std::regex_replace(raw, aside, "");
        for (std::sregex_iterator it(line.begin(), line.end(), token), end; it != end; ++it) {
            const std::smatch &found = *it;
            if (found.str() == "{") {
                const bool opens = std::regex_search(line.substr(0, static_cast<std::size_t>(found.position())), opensComponent);
                opened.push_back(opens);
                if (opens) {
                    component.push_back(++components);
                }
            } else if (found.str() == "}") {
                if (!opened.empty()) {
                    if (opened.back()) {
                        component.pop_back();
                    }
                    opened.pop_back();
                }
            } else if (found[1].matched) {
                idsIn[found.str(1)].insert(component.back());
            } else if (found.str(2) == found.str(3)) {
                uses.push_back({number, found.str(2), component.back()});
            }
        }
    }
    // A name that is no id in the file is something else, as a key of a
    // JavaScript object.
    std::vector<Use> bad;
    for (const Use &use : uses) {
        const auto id = idsIn.find(use.name);
        if (id != idsIn.end() && id->second.count(use.component) == 0) {
            bad.push_back(use);
        }
    }
    return bad;
}

}  // namespace

int main()
{
    // The check itself, on what it must and must not catch.
    int bad = 0;
    for (const char *qml : {"Item {\n  Offers { id: offers }\n  Component {\n    Page {\n      offers: offers\n    }\n  }\n}\n",
                            "Item {\n  Offers { id: offers }\n  ListView {\n    delegate: Row {\n      offers: offers\n    }\n  }\n}\n",
                            "Item {\n  Offers { id: offers }\n  component Shown: Page {\n    offers: offers\n  }\n}\n",
                            "Item {\n  Component { Page { offers: offers } }\n  Offers { id: offers }\n}\n"}) {
        if (selfBound(qml).size() != 1) {
            std::cerr << "FAIL: does not see it in:\n" << qml;
            ++bad;
        }
    }
    for (const char *qml : {"Item {\n  Offers { id: offers }\n  Page {\n    offers: offers\n  }\n}\n",
                            "Item {\n  Component {\n    Item {\n      Offers { id: offers }\n      Page { offers: offers }\n    }\n  }\n}\n",
                            "Item {\n  Offers { id: offers }\n  Component { Page { offers: other } }\n  // offers: offers\n}\n",
                            "Item {\n  function f(count) {\n    return {\n      count: count\n    };\n  }\n}\n"}) {
        if (!selfBound(qml).empty()) {
            std::cerr << "FAIL: sees one in:\n" << qml;
            ++bad;
        }
    }

    const fs::path root = seabass::pathFromUtf8(SEABASS_SOURCE_DIR);
    int read = 0;
    for (const auto &entry : fs::recursive_directory_iterator(root / "src")) {
        if (!entry.is_regular_file() || entry.path().extension() != ".qml") {
            continue;
        }
        ++read;
        std::ifstream in(entry.path(), std::ios::binary);
        const std::string qml{std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
        for (const Use &use : selfBound(qml)) {
            std::cerr << "FAIL: " << seabass::pathToGenericUtf8(fs::relative(entry.path(), root)) << ":" << use.line << " gives "
                      << use.name << " itself: inside a component the name is the object's own property. "
                      << "Give the id another name.\n";
            ++bad;
        }
    }
    std::cout << read << " files read\n";
    if (read < 50) {
        std::cerr << "FAIL: too few files read for this to mean anything\n";
        ++bad;
    }
    return bad ? 1 : 0;
}
