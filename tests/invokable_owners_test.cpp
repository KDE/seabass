// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// Every Q_INVOKABLE that returns a pointer to an object says who owns it.
//
// An object without a parent that such a method returns belongs to JavaScript
// from then on, unless QJSEngine::setObjectOwnership() said otherwise: the
// collector deletes it at some later time, also when it is a member of a class
// here. Returning a path, or yes or no, is best. Where it has to be the object,
// a comment right above, "js-owner: ", says why that is right.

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

bool returnsObject(const std::string &line)
{
    static const std::regex method(R"(^\s*Q_INVOKABLE\s+[^(]*\*\s*\w*\s*(\(|$))");
    return std::regex_search(line, method);
}

// The lines of a header that return an object and do not say whose it is.
std::vector<int> unsaid(std::istream &in, int &said)
{
    std::vector<int> lines;
    bool owner = false;
    int number = 0;
    for (std::string line; std::getline(in, line);) {
        ++number;
        const std::size_t text = line.find_first_not_of(" \t");
        if (text != std::string::npos && line.compare(text, 2, "//") == 0) {
            owner = owner || line.find("js-owner: ") != std::string::npos;
            continue;
        }
        if (returnsObject(line)) {
            if (owner) {
                ++said;
            } else {
                lines.push_back(number);
            }
        }
        owner = false;
    }
    return lines;
}

}  // namespace

int main()
{
    // The check itself, on what it must and must not catch.
    int bad = 0;
    for (const char *line : {"    Q_INVOKABLE QObject *list() const;", "Q_INVOKABLE a::B* made(int n);",
                             "    Q_INVOKABLE const QAbstractItemModel *list() const { return &m_list; }"}) {
        if (!returnsObject(line)) {
            std::cerr << "FAIL: does not see the object in: " << line << "\n";
            ++bad;
        }
    }
    for (const char *line : {"    Q_INVOKABLE void take(QObject *list);", "    QObject *list() const;",
                             "    Q_INVOKABLE int twice(int n) const { return n * 2; }"}) {
        if (returnsObject(line)) {
            std::cerr << "FAIL: sees an object in: " << line << "\n";
            ++bad;
        }
    }

    const fs::path root = seabass::pathFromUtf8(SEABASS_SOURCE_DIR);
    int read = 0;
    int said = 0;
    for (const auto &entry : fs::recursive_directory_iterator(root / "src")) {
        if (!entry.is_regular_file() || entry.path().extension() != ".hpp") {
            continue;
        }
        ++read;
        std::ifstream in(entry.path(), std::ios::binary);
        for (const int number : unsaid(in, said)) {
            std::cerr << "FAIL: " << seabass::pathToGenericUtf8(fs::relative(entry.path(), root)) << ":" << number
                      << " returns an object to QML and does not say who owns it: JavaScript deletes one without a "
                         "parent. Return a path or yes and no instead, or say why it is right in a comment above, "
                         "\"js-owner: ...\".\n";
            ++bad;
        }
    }
    std::cout << read << " headers read, " << said << " methods say whose their object is\n";
    if (read < 50 || said == 0) {
        std::cerr << "FAIL: too little found for this to mean anything\n";
        ++bad;
    }
    return bad ? 1 : 0;
}
