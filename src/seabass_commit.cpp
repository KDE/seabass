// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

// The one source that includes the generated commit header: a dev build
// rewrites that header whenever HEAD moves or "-dirty" flips (#320), and
// this file is all that recompiles then. It is in the static library
// seabass_commit, linked by the seabass and seabass-cli executables, whose
// main() pass buildCommit() on to what logs or shows it.

#include "seabass_commit.hpp"
#include "seabass_commit_text.hpp"

namespace seabass::version
{

const char *buildCommit()
{
    return Commit;
}

}  // namespace seabass::version
