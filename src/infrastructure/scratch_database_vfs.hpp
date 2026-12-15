// SPDX-FileCopyrightText: 2026 Sebastian Kügler <sebas@kde.org>
//
// SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only OR LicenseRef-KDE-Accepted-GPL

#pragma once

#include <filesystem>
#include <string>
#include <vector>

namespace seabass::infrastructure
{

// A folder whose SQLite databases are scratch copies: written on the
// computer, thrown away after a crash, and put onto the stick whole by a
// durable copy of their own (gui::FormatWriteSession::commit()). Nothing in
// them has to survive a power cut, so SQLite never flushes them: no fsync
// at a commit, none for the rollback journal, none for the folder when the
// journal goes. A save that writes one transaction per track paid six
// flushes a track for a copy nobody would ever read back after a crash,
// about 66 of a 100 second Cover Art repair with the temporary folder on a
// disk.
//
// Done under SQLite, by a VFS that passes everything to the default one
// and leaves out the flushes for a file in a registered folder, rather
// than with PRAGMA synchronous on each connection: a scratch copy is
// opened by Seabass's own writers and by libdjinterop's, each with its own
// sqlite3_open_v2(), and a pragma at one of them would be one writer of
// many. The journal is still written in full, so a ROLLBACK (a change
// that fails halfway, a statement that fails) works as before.
//
// Every other database, the stick's own above all, is flushed exactly as
// before: the VFS hands its files to the default VFS untouched.
//
// Made with the folder already there; registered for as long as this
// lives. The first one installs the VFS as SQLite's default, for good.
class ScratchDatabaseFolder
{
public:
    explicit ScratchDatabaseFolder(const std::filesystem::path &folder);
    ~ScratchDatabaseFolder();
    ScratchDatabaseFolder(const ScratchDatabaseFolder &) = delete;
    ScratchDatabaseFolder &operator=(const ScratchDatabaseFolder &) = delete;

private:
    // The folder's keys, as the VFS matches paths against them.
    std::vector<std::string> m_keys;
};

// Installs the VFS without registering a folder, so that every flush it
// passes on is counted (WorkCounters::noteSqliteSync()) from here on.
// For tests; a ScratchDatabaseFolder does it too.
void installScratchDatabaseVfs();

// Whether `file` lies in a registered folder.
bool isInScratchDatabaseFolder(const std::filesystem::path &file);

}  // namespace seabass::infrastructure
