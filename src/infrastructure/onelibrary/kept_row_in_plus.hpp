// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

namespace seabass::infrastructure::onelibrary
{

// OneLibraryCueWriter::keptRowFor()'s answer (#444), apart from the writer so
// that a header can name it without the writer's SQLCipher declarations,
// which clash with <sqlite3.h>.
enum class KeptRowInPlus { NoWork, Fine, NotListed, RowOfAnotherFile, TwoSpellings, CannotTell };

}  // namespace seabass::infrastructure::onelibrary
