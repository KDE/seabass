// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <functional>
#include <string>

namespace seabass::infrastructure::onelibrary
{

// settleSidecarsInPlace() (database_read_copy.hpp) for the encrypted
// OneLibrary database at `path`: opened with its key, a hot journal
// rolled back and the -wal folded in. Throws when SQLCipher is missing or
// refuses. `waits`: for another program's lock; `mayRead` as there; `busy`
// and `mayHaveWritten` as in SettleTry.
void settleEncryptedSidecars(const std::string &path, bool waits, const std::function<bool()> &mayRead, bool &busy,
                             bool &mayHaveWritten);

}  // namespace seabass::infrastructure::onelibrary
