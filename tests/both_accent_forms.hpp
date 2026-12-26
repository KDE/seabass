// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>

#include "infrastructure/paths/utf8_path.hpp"

namespace seabass::testing
{

// Whether the disk `folder` is on keeps two names apart that differ only in
// how an accent is stored, found by making both. A Mac's own disk takes them
// for one: a line says so, and the test leaves out what needs both. On any
// other system it is a failure, so that nothing is left out there unseen.
inline bool holdsBothAccentForms(const std::filesystem::path &folder)
{
    namespace fs = std::filesystem;
    const fs::path probe = folder / "both accent forms";
    fs::remove_all(probe);
    fs::create_directories(probe);
    for (const char *name : {"\xC3\xA9", "e\xCC\x81"}) {
        std::ofstream(probe / pathFromUtf8(name)) << "x";
    }
    const bool both = std::distance(fs::directory_iterator(probe), fs::directory_iterator()) == 2;
    fs::remove_all(probe);
    if (!both) {
        std::cout << "LEFT OUT what needs both forms of an accent: this disk takes them for one name" << std::endl;
#if !defined(__APPLE__)
        std::exit(EXIT_FAILURE);
#endif
    }
    return both;
}

}  // namespace seabass::testing
