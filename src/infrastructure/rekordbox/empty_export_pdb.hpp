// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <string>

namespace seabass::infrastructure::rekordbox
{

// The bytes of an export.pdb with nothing in it, for a stick that has no
// library yet (#367): the twenty tables, and the rows rekordbox puts into
// every export whatever is in it (colours, the menu's names and their
// order, the export's own line in the history table). A table without rows
// is one rekordbox never used: its index page, and a page kept for it.
//
// Held against rekordbox 7.2.18's own exports page by page in
// empty_export_pdb_test. Nothing of anybody's rekordbox is in it.
//
// `day` is the export's date, YYYY-MM-DD; anything else throws
// std::invalid_argument.
std::string emptyExportPdb(const std::string &day);

}  // namespace seabass::infrastructure::rekordbox
