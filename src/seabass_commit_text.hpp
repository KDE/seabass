// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

namespace seabass::version
{

// git describe of the tree the executable was built from (dev builds: of
// the tree at build time), the tag for a release, or "" where there was no
// git. Defined in seabass_commit.cpp, which only the executables link:
// library code is handed the string by main() instead of asking for it.
const char *buildCommit();

}  // namespace seabass::version
