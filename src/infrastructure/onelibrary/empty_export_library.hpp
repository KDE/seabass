// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <string>

namespace seabass::infrastructure::onelibrary
{

// Makes an exportLibrary.db with nothing in it at `dbPath`, for a stick
// that has no library yet (#367): rekordbox 7.2.18's tables and indexes,
// and the rows it puts into every export whatever is in it (colours, the
// menu's names and their order, the export's one property row). No My
// Tags: their ids and property.myTagMasterDBID belong to one person's
// rekordbox. Held against rekordbox's own in empty_export_library_test.
//
// Meant for a folder on this computer; the caller copies the finished file
// to the stick. `day` is the export's date, YYYY-MM-DD.
//
// Throws std::invalid_argument for another date or when something is at
// `dbPath` already, and std::runtime_error when it cannot be written;
// what it had made is removed again then.
void createEmptyExportLibrary(const std::string &dbPath, const std::string &day);

}  // namespace seabass::infrastructure::onelibrary
